/*
 * ============================================================
 *  ESP32 + MAX30102 + TCS34725 — Continuous Health Monitor
 *  HR → SpO2 → Temp → Color → Send ONE summary JSON → Repeat
 * ============================================================
 *  LIBRARIES:
 *    - SparkFun MAX3010x Pulse and Proximity Sensor Library
 *    - Adafruit TCS34725 Library
 *    - WiFi.h, HTTPClient.h (built into ESP32 Arduino core)
 *
 *  WIRING:
 *    MAX30102: SDA→GPIO21 | SCL→GPIO22 | VCC→3.3V | GND→GND
 *    TCS34725: SDA→GPIO21 | SCL→GPIO22 | VCC→3.3V | GND→GND
 *    (Both share same I2C bus — MAX30102:0x57, TCS34725:0x29)
 * ============================================================
 */

#include <Wire.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include "MAX30105.h"
#include "heartRate.h"
#include "Adafruit_TCS34725.h"

// ─── WiFi & Server ───────────────────────────────────────────
const char* ssid      = "Asif";
const char* password  = "88888888";
const char* serverUrl = "http://192.168.70.158:5001/data";

// ─── Pin Definitions ─────────────────────────────────────────
#define I2C_SDA  21
#define I2C_SCL  22

// ─── Finger Detection ────────────────────────────────────────
#define FINGER_DETECT_THRESHOLD  50000

// ─── HR Config ───────────────────────────────────────────────
#define RATE_SIZE          12
#define HR_REFRACTORY_MS   300
#define HR_WINDOW_MS       25000
#define HR_SETTLE_BEATS    3

// ─── SpO2 Config ─────────────────────────────────────────────
#define SPO2_BUF_SIZE        100
#define SPO2_WINDOW_MS       30000
#define MIN_AC_AMPLITUDE     300
#define PERFUSION_INDEX_MIN  0.15f

// ─── Temperature Config ──────────────────────────────────────
#define TEMP_SAMPLES    15
#define TEMP_OFFSET_C   2.0f

// ─── Color Config ────────────────────────────────────────────
#define COLOR_SAMPLES  10

// ─── YOUR CALIBRATED VALUES ──────────────────────────────────
// Obtained from 4-point calibration dashboard
// Gamma OFF (as measured)
#define CAL_R   1.50f
#define CAL_G   1.26f
#define CAL_B   1.00f
#define USE_GAMMA false   // Gamma correction OFF per calibration

// ─── SpO2 Lookup Table ───────────────────────────────────────
#define SPO2_TABLE_SIZE  43
const uint8_t spo2_table[SPO2_TABLE_SIZE] = {
  100, 100, 100, 100, 100, 100, 100, 100, 100, 100,
   99,  99,  99,  99,  99,  99,  98,  98,  98,  97,
   97,  96,  96,  95,  95,  94,  93,  93,  92,  91,
   90,  89,  88,  87,  86,  85,  84,  83,  82,  81,
   80,  79,  78
};

// ─── Globals ─────────────────────────────────────────────────
MAX30105 particleSensor;

Adafruit_TCS34725 tcs = Adafruit_TCS34725(
  TCS34725_INTEGRATIONTIME_154MS,
  TCS34725_GAIN_1X
);

byte  rates[RATE_SIZE];
byte  rateSpot       = 0;
long  lastBeat       = 0;
float beatsPerMinute = 0;
int   beatAvg        = 0;

long  redBuf[SPO2_BUF_SIZE];
long  irBuf[SPO2_BUF_SIZE];

float   latestHR        = 0;
float   latestSpO2      = 0;
float   latestBodyTemp  = 0;
String  latestColorHex  = "#000000";
uint8_t latestColorR    = 0;
uint8_t latestColorG    = 0;
uint8_t latestColorB    = 0;
int     cycleCount      = 0;
bool    tcsAvailable    = false;

// ─────────────────────────────────────────────────────────────
//  UTILITIES
// ─────────────────────────────────────────────────────────────
void printLine(char c = '-', int len = 55) {
  for (int i = 0; i < len; i++) Serial.print(c);
  Serial.println();
}

bool fingerPresent() {
  return (particleSensor.getIR() > FINGER_DETECT_THRESHOLD);
}

void waitForFinger(const char* phase) {
  Serial.print(F("  [")); Serial.print(phase);
  Serial.println(F("] Place finger on sensor..."));
  while (!fingerPresent()) { delay(100); Serial.print(F(".")); }
  Serial.println(F("\n  Finger detected! Stabilising 2s..."));
  delay(2000);
  Serial.println(F("  GO!\n"));
}

float computeAC(long* buf, int size) {
  long mn = buf[0], mx = buf[0];
  for (int i = 1; i < size; i++) {
    if (buf[i] < mn) mn = buf[i];
    if (buf[i] > mx) mx = buf[i];
  }
  return (float)(mx - mn);
}

float computeDC(long* buf, int size) {
  long sum = 0;
  for (int i = 0; i < size; i++) sum += buf[i];
  return (float)(sum / size);
}

float computeSpO2fromRatio(float R) {
  if (R < 0.0f) R = 0.0f;
  if (R > 2.1f) R = 2.1f;
  int idx = (int)(R / 0.05f);
  if (idx >= SPO2_TABLE_SIZE - 1) idx = SPO2_TABLE_SIZE - 2;
  float frac = (R - idx * 0.05f) / 0.05f;
  return spo2_table[idx] + frac * ((float)spo2_table[idx+1] - (float)spo2_table[idx]);
}

// ─────────────────────────────────────────────────────────────
//  COLOR UTILITIES
//  Applies your calibrated values: R×1.50, G×1.26, B×1.00
//  Gamma OFF
// ─────────────────────────────────────────────────────────────
void rawToRGB8(uint16_t r16, uint16_t g16, uint16_t b16, uint16_t c16,
               uint8_t &r8, uint8_t &g8, uint8_t &b8) {
  if (c16 == 0) { r8 = g8 = b8 = 0; return; }

  // Step 1: Normalise to clear channel
  float rN = (float)r16 / (float)c16;
  float gN = (float)g16 / (float)c16;
  float bN = (float)b16 / (float)c16;

  // Step 2: Apply your calibrated scale factors
  rN *= CAL_R;
  gN *= CAL_G;
  bN *= CAL_B;

  // Step 3: Re-normalise so max channel = 1 (prevents clipping)
  float mx = max(rN, max(gN, bN));
  if (mx > 1.0f) { rN /= mx; gN /= mx; bN /= mx; }

  // Step 4: Gamma correction — OFF per your calibration
  #if USE_GAMMA
    rN = pow(max(0.0f, rN), 1.0f / 2.2f);
    gN = pow(max(0.0f, gN), 1.0f / 2.2f);
    bN = pow(max(0.0f, bN), 1.0f / 2.2f);
  #endif

  // Step 5: Scale to 0-255
  r8 = (uint8_t)min(255.0f, rN * 255.0f);
  g8 = (uint8_t)min(255.0f, gN * 255.0f);
  b8 = (uint8_t)min(255.0f, bN * 255.0f);
}

String toHexColor(uint8_t r, uint8_t g, uint8_t b) {
  char buf[8];
  snprintf(buf, sizeof(buf), "#%02X%02X%02X", r, g, b);
  return String(buf);
}

// ─────────────────────────────────────────────────────────────
//  SEND TO SERVER — ONE call per cycle
//  JSON: { cycle, hr, spo2, temp, color }
// ─────────────────────────────────────────────────────────────
void sendToServer() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println(F("  [WiFi] Not connected — skipping send."));
    return;
  }

  HTTPClient http;
  http.begin(serverUrl);
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(3000);

  String json = "{";
  json += "\"cycle\":"   + String(cycleCount)           + ",";
  json += "\"hr\":"      + String(latestHR,          1) + ",";
  json += "\"spo2\":"    + String(latestSpO2,        1) + ",";
  json += "\"temp\":"    + String(latestBodyTemp,    2) + ",";
  json += "\"color\":\"" + latestColorHex + "\"";
  json += "}";

  int code = http.POST(json);
  Serial.print(F("  [WiFi] Sent → ")); Serial.print(json);
  Serial.print(F("  | HTTP: "));       Serial.println(code);

  http.end();
}

// ─────────────────────────────────────────────────────────────
//  PHASE 1: HEART RATE (~25s)
// ─────────────────────────────────────────────────────────────
void measureHeartRate() {
  printLine('=');
  Serial.println(F("  PHASE 1: HEART RATE  (~25s)"));
  printLine('=');
  Serial.println(F("  Keep finger STILL and press GENTLY.\n"));

  particleSensor.setup(60, 4, 2, 400, 411, 4096);
  waitForFinger("HR");

  for (byte i = 0; i < RATE_SIZE; i++) rates[i] = 0;
  rateSpot = 0; lastBeat = 0; beatAvg = 0;

  int   validBeats = 0;
  float hrSum      = 0;
  int   hrCount    = 0;
  bool  stable     = false;

  unsigned long deadline = millis() + HR_WINDOW_MS;
  Serial.println(F("  Detecting beats..."));

  while (millis() < deadline) {
    if (!fingerPresent()) { lastBeat = 0; delay(100); continue; }

    particleSensor.check();
    if (!particleSensor.available()) { delay(2); continue; }

    long irValue = particleSensor.getIR();
    particleSensor.nextSample();

    if (checkForBeat(irValue)) {
      long now   = millis();
      long delta = now - lastBeat;
      if (lastBeat > 0 && delta < HR_REFRACTORY_MS) continue;

      lastBeat       = now;
      beatsPerMinute = 60000.0f / (float)delta;
      if (beatsPerMinute < 40 || beatsPerMinute > 200) continue;

      rates[rateSpot++] = (byte)beatsPerMinute;
      rateSpot %= RATE_SIZE;

      long total = 0; int count = 0;
      for (byte i = 0; i < RATE_SIZE; i++) {
        if (rates[i] > 0) { total += rates[i]; count++; }
      }
      beatAvg = (count > 0) ? (total / count) : 0;

      validBeats++;
      if (validBeats > HR_SETTLE_BEATS) { hrSum += beatsPerMinute; hrCount++; }

      Serial.print(F("  Beat: "));         Serial.print(beatsPerMinute, 1);
      Serial.print(F(" BPM  |  Avg: "));   Serial.print(beatAvg);
      Serial.print(F(" BPM  |  Count: ")); Serial.println(validBeats);
    }

    if (hrCount >= 10 && !stable) {
      stable = true;
      Serial.println(F("\n  >> STABLE\n"));
    }
  }

  particleSensor.setPulseAmplitudeRed(0);
  particleSensor.setPulseAmplitudeIR(0);

  if (hrCount > 0) {
    latestHR = (hrSum / hrCount) - 1.5f;
    if (latestHR < 30) latestHR = 30;
  }

  printLine();
  Serial.println(F("  HEART RATE RESULT:"));
  Serial.print(F("    Final HR      : ")); Serial.print(latestHR, 1); Serial.println(F(" BPM"));
  Serial.print(F("    Rolling Avg   : ")); Serial.print(beatAvg);     Serial.println(F(" BPM"));
  Serial.print(F("    Valid samples : ")); Serial.println(hrCount);
  if      (latestHR < 60)   Serial.println(F("    Status: BRADYCARDIA"));
  else if (latestHR <= 100) Serial.println(F("    Status: NORMAL"));
  else                      Serial.println(F("    Status: TACHYCARDIA"));
  printLine();
}

// ─────────────────────────────────────────────────────────────
//  PHASE 2: SpO2 (~30s)
// ─────────────────────────────────────────────────────────────
void measureSpO2() {
  printLine('=');
  Serial.println(F("  PHASE 2: SpO2  (~30s)"));
  printLine('=');
  Serial.println(F("  Keep finger STILL — both Red & IR LEDs active.\n"));

  particleSensor.setup(60, 4, 2, 100, 411, 4096);
  waitForFinger("SpO2");

  float spo2Sum   = 0;
  int   spo2Count = 0;
  float emaSpO2   = -1;
  int   rejected  = 0;

  unsigned long deadline = millis() + SPO2_WINDOW_MS;
  Serial.println(F("  Collecting 100-sample windows...\n"));

  while (millis() < deadline) {
    if (!fingerPresent()) { delay(100); continue; }

    bool ok = true;
    for (int i = 0; i < SPO2_BUF_SIZE; i++) {
      if (millis() >= deadline) { ok = false; break; }
      while (!particleSensor.available()) particleSensor.check();
      redBuf[i] = particleSensor.getRed();
      irBuf[i]  = particleSensor.getIR();
      particleSensor.nextSample();
      if (irBuf[i] < FINGER_DETECT_THRESHOLD) { ok = false; break; }
    }
    if (!ok) continue;

    float dcRed = computeDC(redBuf, SPO2_BUF_SIZE);
    float dcIR  = computeDC(irBuf,  SPO2_BUF_SIZE);
    float acRed = computeAC(redBuf, SPO2_BUF_SIZE);
    float acIR  = computeAC(irBuf,  SPO2_BUF_SIZE);

    float piIR  = (dcIR  > 0) ? (acIR  / dcIR)  * 100.0f : 0;
    float piRed = (dcRed > 0) ? (acRed / dcRed) * 100.0f : 0;

    if (piRed < PERFUSION_INDEX_MIN || piIR < PERFUSION_INDEX_MIN ||
        acRed < MIN_AC_AMPLITUDE    || acIR  < MIN_AC_AMPLITUDE) {
      Serial.println(F("  [Rejected — press finger firmly]"));
      rejected++; continue;
    }

    float R    = (acRed / dcRed) / (acIR / dcIR);
    float spo2 = computeSpO2fromRatio(R);
    if (spo2 < 70 || spo2 > 100) {
      Serial.println(F("  [Rejected — out of range]"));
      rejected++; continue;
    }

    emaSpO2 = (emaSpO2 < 0) ? spo2 : (0.7f * emaSpO2 + 0.3f * spo2);
    spo2Sum += emaSpO2;
    spo2Count++;

    Serial.print(F("  [W")); Serial.print(spo2Count); Serial.print(F("] "));
    Serial.print(F("SpO2: ")); Serial.print(spo2, 1);
    Serial.print(F("%  R: ")); Serial.print(R, 3);
    Serial.print(F("  PI: ")); Serial.print(piIR, 2);
    Serial.print(F("%  EMA: ")); Serial.print(emaSpO2, 1);
    Serial.println(F("%"));
  }

  particleSensor.setPulseAmplitudeRed(0);
  particleSensor.setPulseAmplitudeIR(0);

  if (spo2Count > 0) latestSpO2 = spo2Sum / spo2Count;

  printLine();
  Serial.println(F("  SpO2 RESULT:"));
  Serial.print(F("    Final SpO2    : ")); Serial.print(latestSpO2, 1); Serial.println(F(" %"));
  Serial.print(F("    EMA SpO2      : ")); Serial.print(emaSpO2,    1); Serial.println(F(" %"));
  Serial.print(F("    Valid windows : ")); Serial.println(spo2Count);
  Serial.print(F("    Rejected      : ")); Serial.println(rejected);
  if      (latestSpO2 >= 95) Serial.println(F("    Status: NORMAL"));
  else if (latestSpO2 >= 90) Serial.println(F("    Status: MILD HYPOXEMIA"));
  else                       Serial.println(F("    Status: LOW — seek attention"));
  printLine();
}

// ─────────────────────────────────────────────────────────────
//  PHASE 3: TEMPERATURE (~15s)
// ─────────────────────────────────────────────────────────────
void measureTemperature() {
  printLine('=');
  Serial.println(F("  PHASE 3: TEMPERATURE  (~15s)"));
  printLine('=');
  Serial.println(F("  Keep finger still. Collecting 15 samples...\n"));

  particleSensor.setup(0, 1, 1, 50, 69, 2048);
  delay(500);

  float tempSum   = 0;
  int   tempValid = 0;

  for (int i = 0; i < TEMP_SAMPLES; i++) {
    float tempC = particleSensor.readTemperature();
    if (tempC < 10.0f || tempC > 45.0f) {
      Serial.print(F("  Sample ")); Serial.print(i+1);
      Serial.println(F(": Out of range — skipped."));
      delay(1000); continue;
    }

    float bodyTemp  = tempC + TEMP_OFFSET_C;
    float bodyTempF = bodyTemp * 9.0f / 5.0f + 32.0f;

    Serial.print(F("  Sample ")); Serial.print(i+1);
    Serial.print(F(": Die=")); Serial.print(tempC, 2);
    Serial.print(F("°C  Body≈")); Serial.print(bodyTemp, 2);
    Serial.print(F("°C / ")); Serial.print(bodyTempF, 2); Serial.println(F("°F"));

    tempSum += bodyTemp;
    tempValid++;
    delay(1000);
  }

  if (tempValid > 0) latestBodyTemp = tempSum / tempValid;

  float finalF = latestBodyTemp * 9.0f / 5.0f + 32.0f;

  printLine();
  Serial.println(F("  TEMPERATURE RESULT:"));
  Serial.print(F("    Body Temp     : ")); Serial.print(latestBodyTemp, 2);
  Serial.print(F(" °C  /  ")); Serial.print(finalF, 2); Serial.println(F(" °F"));
  Serial.print(F("    Offset applied: +")); Serial.print(TEMP_OFFSET_C, 1); Serial.println(F("°C"));
  Serial.print(F("    Samples used  : ")); Serial.println(tempValid);

  if      (latestBodyTemp < 35.0f)  Serial.println(F("    Status: HYPOTHERMIA"));
  else if (latestBodyTemp < 36.1f)  Serial.println(F("    Status: BELOW NORMAL"));
  else if (latestBodyTemp <= 37.2f) Serial.println(F("    Status: NORMAL"));
  else if (latestBodyTemp <= 38.0f) Serial.println(F("    Status: LOW-GRADE FEVER"));
  else if (latestBodyTemp <= 39.0f) Serial.println(F("    Status: FEVER"));
  else if (latestBodyTemp <= 40.0f) Serial.println(F("    Status: HIGH FEVER"));
  else                              Serial.println(F("    Status: VERY HIGH FEVER"));
  printLine();
}

// ─────────────────────────────────────────────────────────────
//  PHASE 4: COLOR DETECTION
//  Uses calibrated values: R×1.50, G×1.26, B×1.00, Gamma OFF
//  Completely isolated from MAX30102 — zero interference
// ─────────────────────────────────────────────────────────────
void measureColor() {
  printLine('=');
  Serial.println(F("  PHASE 4: COLOR DETECTION"));
  Serial.println(F("  CAL: R×1.50  G×1.26  B×1.00  Gamma:OFF"));
  printLine('=');

  if (!tcsAvailable) {
    Serial.println(F("  !! TCS34725 not found — skipping."));
    latestColorHex = "#000000";
    printLine(); return;
  }

  Serial.println(F("  Place object under TCS34725 sensor..."));
  Serial.print(F("  Collecting ")); Serial.print(COLOR_SAMPLES);
  Serial.println(F(" samples...\n"));

  tcs.setInterrupt(false);  // LED on
  delay(200);               // LED stabilise

  uint32_t sumR = 0, sumG = 0, sumB = 0;
  int      valid = 0;

  for (int i = 0; i < COLOR_SAMPLES; i++) {
    uint16_t r16, g16, b16, c16;
    tcs.getRawData(&r16, &g16, &b16, &c16);

    if (c16 < 10) {
      Serial.print(F("  Sample ")); Serial.print(i+1);
      Serial.println(F(": No object / too dark — skipped"));
      delay(160); continue;
    }

    if (c16 >= 65000) {
      Serial.print(F("  Sample ")); Serial.print(i+1);
      Serial.println(F(": Saturated — move object further away"));
      delay(160); continue;
    }

    uint8_t r8, g8, b8;
    rawToRGB8(r16, g16, b16, c16, r8, g8, b8);
    String hex = toHexColor(r8, g8, b8);

    Serial.print(F("  Sample ")); Serial.print(i+1);
    Serial.print(F(": R=")); Serial.print(r8);
    Serial.print(F("  G=")); Serial.print(g8);
    Serial.print(F("  B=")); Serial.print(b8);
    Serial.print(F("  HEX=")); Serial.print(hex);
    Serial.print(F("  Clear=")); Serial.println(c16);

    sumR += r8; sumG += g8; sumB += b8;
    valid++;
    delay(160);
  }

  tcs.setInterrupt(true);  // LED off

  printLine();
  Serial.println(F("  COLOR RESULT:"));

  if (valid > 0) {
    latestColorR = (uint8_t)(sumR / valid);
    latestColorG = (uint8_t)(sumG / valid);
    latestColorB = (uint8_t)(sumB / valid);
    latestColorHex = toHexColor(latestColorR, latestColorG, latestColorB);

    Serial.print(F("    Averaged RGB  : R=")); Serial.print(latestColorR);
    Serial.print(F("  G="));                   Serial.print(latestColorG);
    Serial.print(F("  B="));                   Serial.println(latestColorB);
    Serial.print(F("    Hex Color     : "));   Serial.println(latestColorHex);
    Serial.print(F("    Valid samples : "));   Serial.println(valid);
  } else {
    Serial.println(F("  !! No valid samples — check object placement."));
    latestColorHex = "#000000";
    latestColorR = latestColorG = latestColorB = 0;
  }
  printLine();
}

// ─────────────────────────────────────────────────────────────
//  SETUP
// ─────────────────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  delay(1000);

  printLine('=');
  Serial.println(F("  ESP32 + MAX30102 + TCS34725 Health Monitor"));
  Serial.println(F("  Color Cal: R×1.50  G×1.26  B×1.00  Gamma:OFF"));
  printLine('=');

  // WiFi
  WiFi.begin(ssid, password);
  Serial.print(F("  Connecting to WiFi"));
  int retries = 0;
  while (WiFi.status() != WL_CONNECTED && retries < 30) {
    delay(500); Serial.print(F(".")); retries++;
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println(F("\n  WiFi connected!"));
    Serial.print(F("  IP: ")); Serial.println(WiFi.localIP());
  } else {
    Serial.println(F("\n  WiFi FAILED — running offline."));
  }

  // I2C — shared bus
  Wire.begin(I2C_SDA, I2C_SCL);
  Wire.setClock(400000);

  // MAX30102
  if (!particleSensor.begin(Wire, I2C_SPEED_FAST)) {
    Serial.println(F("  !! MAX30102 NOT FOUND — check wiring!"));
    while (1) { delay(2000); if (particleSensor.begin(Wire, I2C_SPEED_FAST)) break; }
  }
  Serial.println(F("  MAX30102 found!"));

  // MAX30102 soft reset
  Wire.beginTransmission(0x57);
  Wire.write(0x09); Wire.write(0x40);
  Wire.endTransmission();
  delay(100);

  // TCS34725
  if (tcs.begin()) {
    tcsAvailable = true;
    Serial.println(F("  TCS34725 found!"));
  } else {
    tcsAvailable = false;
    Serial.println(F("  !! TCS34725 NOT FOUND — color phase skipped."));
  }

  Serial.println(F("\n  Mode: HR → SpO2 → Temp → Color → Send 1 JSON → Repeat"));
  Serial.println(F("  Starting in 3 seconds..."));
  delay(3000);
}

// ─────────────────────────────────────────────────────────────
//  LOOP — HR → SpO2 → Temp → Color → ONE send → repeat
// ─────────────────────────────────────────────────────────────
void loop() {
  cycleCount++;

  printLine('=');
  Serial.print(F("  CYCLE #")); Serial.println(cycleCount);
  printLine('=');

  measureHeartRate();
  Serial.println(F("  Next: SpO2 in 3s. Remove finger briefly.\n"));
  delay(3000);

  measureSpO2();
  Serial.println(F("  Next: Temperature in 2s. Keep finger on.\n"));
  delay(2000);

  measureTemperature();
  Serial.println(F("  Next: Color in 2s.\n"));
  delay(2000);

  measureColor();

  // ── ONE summary JSON per cycle ────────────────────────────
  printLine('=');
  Serial.println(F("  CYCLE COMPLETE — Sending to server..."));
  Serial.print(F("    HR    : ")); Serial.print(latestHR,       1); Serial.println(F(" BPM"));
  Serial.print(F("    SpO2  : ")); Serial.print(latestSpO2,     1); Serial.println(F(" %"));
  Serial.print(F("    Temp  : ")); Serial.print(latestBodyTemp, 2); Serial.println(F(" °C"));
  Serial.print(F("    Color : ")); Serial.print(latestColorHex);
  Serial.print(F("  (R=")); Serial.print(latestColorR);
  Serial.print(F(" G="));   Serial.print(latestColorG);
  Serial.print(F(" B="));   Serial.print(latestColorB);
  Serial.println(F(")"));

  sendToServer();  // ← only call in entire program

  Serial.print(F("  Next cycle (#"));
  Serial.print(cycleCount + 1);
  Serial.println(F(") in 5s...\n"));
  printLine('=');

  delay(5000);
}