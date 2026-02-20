# OPTAVITAL NEW - Realtime Health Monitor

This project is a real-time health monitoring system that reads Heart Rate, SpO2, and Temperature from an ESP32 + MAX30105 sensor and displays it on a modern web dashboard.

## Prerequisites

### Hardware
-   **ESP32 Development Board**
-   **MAX30105 / MAX30102** Pulse Oximeter Sensor
-   (Optional) Temperature Sensor (DS18B20) - *Note: The current code simulates temperature if not connected.*

### Software
-   **Python 3.x**
-   **Arduino IDE** (configured for ESP32)

---

## 1. Backend Setup

1.  Navigate to the `backend` directory:
    ```bash
    cd backend
    ```

2.  Install the required Python packages:
    ```bash
    pip install -r requirements.txt
    ```

3.  Run the server:
    ```bash
    python server.py
    ```
    *The server will start on `http://0.0.0.0:5001`.*

---

## 2. Firmware Setup (ESP32)

1.  Open `esp32_firmware/main.ino` in Arduino IDE.
2.  **Install Libraries**:
    -   Go to **Sketch** > **Include Library** > **Manage Libraries...**
    -   Search for and install: **SparkFun MAX3010x Pulse and Proximity Sensor Library**.
3.  **Configure Network**:
    -   Find the configuration section at the top of the file:
        ```cpp
        const char* ssid = "YOUR_WIFI_SSID";
        const char* password = "YOUR_WIFI_PASSWORD";
        const char* serverUrl = "http://YOUR_PC_IP:5001/api/data";
        ```
    -   **CRITICAL**: Replace `YOUR_PC_IP` with your computer's local IP address (e.g., `192.168.1.10`).
        -   *Windows*: Run `ipconfig` in Command Prompt.
        -   *Mac/Linux*: Run `ifconfig`.
4.  **Upload**:
    -   Select your board (ESP32 Dev Module) and Port.
    -   Click **Upload**.

---

## 3. Viewing the Dashboard

1.  Open your web browser (Chrome/Firefox/Edge).
2.  Navigate to:
    [http://localhost:5001](http://localhost:5001)
3.  You should see the "OPTAVITAL Live Monitor".
    -   **Status**: Should show "Connected to Live Server".
    -   **Data**: Once the ESP32 is running and sending data, the cards and chart will update in real-time.

---

## Features
-   **Real-time Visualization**: Live updating charts for Heart Rate, SpO2, and Temp.
-   **Dark/Light Mode**: Toggle between themes using the button in the top right.
-   **Responsive Design**: Works on desktop and mobile.
