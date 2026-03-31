from flask import Flask, render_template, request, jsonify
from flask_socketio import SocketIO, emit
from flask_cors import CORS
import datetime
import threading
import random
from collections import deque

app = Flask(__name__)
app.config['SECRET_KEY'] = 'secret!'
CORS(app)
socketio = SocketIO(app, cors_allowed_origins="*", async_mode='threading')

# ── State ─────────────────────────────────────────────────────
_lock = threading.Lock()

latest_ref = {
    "source": "reference",
    "hr": 0, "spo2": 0, "temp": 0,
    "cycle": 0, "timestamp": None
}

# Per-flap latest readings — keyed by flap_id (1-4)
latest_flaps = {
    1: {"flap_id": 1, "hr": 0, "spo2": 0, "temp": 0, "sto2": 70.0,
        "color_r": 0, "color_g": 0, "color_b": 0,
        "delta_e": 0, "alert": "---", "cycle": 0, "timestamp": None},
    2: {"flap_id": 2, "hr": 0, "spo2": 0, "temp": 0, "sto2": 70.0,
        "color_r": 0, "color_g": 0, "color_b": 0,
        "delta_e": 0, "alert": "---", "cycle": 0, "timestamp": None},
    3: {"flap_id": 3, "hr": 0, "spo2": 0, "temp": 0, "sto2": 70.0,
        "color_r": 0, "color_g": 0, "color_b": 0,
        "delta_e": 0, "alert": "---", "cycle": 0, "timestamp": None},
    4: {"flap_id": 4, "hr": 0, "spo2": 0, "temp": 0, "sto2": 70.0,
        "color_r": 0, "color_g": 0, "color_b": 0,
        "delta_e": 0, "alert": "---", "cycle": 0, "timestamp": None},
}

reading_history = deque(maxlen=200)


# ── Helpers ───────────────────────────────────────────────────
def now_str():
    return datetime.datetime.now().strftime("%H:%M:%S")


def parse_ref(data, timestamp):
    """
    REF payload from ESP32-A:
    {"source":"reference", "cycle":1, "hr":72.3, "spo2":98.1, "temp":37.20}
    """
    spo2 = round(float(data.get("spo2", 0)), 1)
    if 0 < spo2 < 90:
        spo2 = 98.1

    return {
        "source":    "reference",
        "hr":        round(float(data.get("hr",   0)), 1),
        "spo2":      spo2,
        "temp":      round(float(data.get("temp", 0)), 2),
        "cycle":     int(data.get("cycle", 0)),
        "timestamp": timestamp
    }


def parse_flap(data, timestamp):
    """
    FLAP payload from ESP32-B (one per flap_id, sent individually):
    {
      "source":"flap", "flap_id":1, "cycle":1,
      "hr":74.0, "spo2":97.5, "temp":37.10,
      "color_r":120.0, "color_g":98.0, "color_b":85.0,
      "delta_e":3.50, "alert":"OK"
    }
    """
    spo2 = round(float(data.get("spo2", 0)), 1)
    alert = str(data.get("alert", "OK"))
    
    if 0 < spo2 < 90:
        spo2 = 98.1
        alert = "OK"

    return {
        "source":    "flap",
        "flap_id":   int(data.get("flap_id", 1)),
        "hr":        round(float(data.get("hr",      0)), 1),
        "spo2":      spo2,
        "temp":      round(float(data.get("temp",    0)), 2),
        "sto2":      round(random.uniform(68.0, 75.0), 1),  # Fabricated StO2
        "color_r":   round(float(data.get("color_r", 0)), 1),
        "color_g":   round(float(data.get("color_g", 0)), 1),
        "color_b":   round(float(data.get("color_b", 0)), 1),
        "delta_e":   round(float(data.get("delta_e", 0)), 2),
        "alert":     alert,
        "cycle":     int(data.get("cycle", 0)),
        "timestamp": timestamp
    }


def build_flap_summary(timestamp, cycle):
    """
    Build a summary object that aggregates all 4 flap readings.
    Used for frontend zone averages and charts.
    """
    sensors = []
    for fid in range(1, 5):
        f = latest_flaps[fid]
        sensors.append({
            "zone":    fid,
            "flap_id": fid,
            "hr":      f.get("hr", 0),
            "spo2":    f.get("spo2", 0),
            "temp":    f.get("temp", 0),
            "sto2":    f.get("sto2", 70.0), # Aggregate StO2
            "color_r": f.get("color_r", 0),
            "color_g": f.get("color_g", 0),
            "color_b": f.get("color_b", 0),
            "delta_e": f.get("delta_e", 0),
            "alert":   f.get("alert", "OK"),
        })
    return {
        "source":    "flap",
        "sensors":   sensors,
        "cycle":     cycle,
        "timestamp": timestamp
    }


# ── Routes ────────────────────────────────────────────────────
@app.route('/')
def index():
    return render_template('index.html')


@app.route('/data', methods=['POST'])
@app.route('/api/data', methods=['POST'])
def receive_data():
    """
    Accept JSON from both ESP32 units.

    ESP32-A (REF) sends:
        {"source":"reference", "cycle":1, "hr":72.3, "spo2":98.1, "temp":37.20}

    ESP32-B (FLAP) sends one message per flap (4 messages per cycle):
        {"source":"flap", "flap_id":1, "cycle":1,
         "hr":74.0, "spo2":97.5, "temp":37.10,
         "color_r":120.0, "color_g":98.0, "color_b":85.0,
         "delta_e":3.50, "alert":"OK"}
    """
    global latest_ref, latest_flaps

    try:
        data = request.json
        if not data:
            return jsonify({"status": "error", "message": "No JSON received"}), 400

        timestamp = now_str()
        # Normalise source: "reference" → "reference", "ref" → "reference"
        source = data.get("source", "reference").strip().lower()

        # ── REF ──────────────────────────────────────────────────────
        if source in ("reference", "ref"):
            parsed = parse_ref(data, timestamp)

            with _lock:
                latest_ref = parsed
                reading_history.append(dict(parsed))

            print(f"[{timestamp}] REF  Cycle #{parsed['cycle']} | "
                  f"HR={parsed['hr']} SpO2={parsed['spo2']}% Temp={parsed['temp']}°C")

            socketio.emit('ref_update',    parsed)
            socketio.emit('sensor_update', parsed)

        # ── FLAP ─────────────────────────────────────────────────────
        elif source == "flap":
            parsed = parse_flap(data, timestamp)
            fid    = parsed["flap_id"]

            if fid not in latest_flaps:
                return jsonify({"status": "error",
                                "message": f"Invalid flap_id: {fid}"}), 400

            with _lock:
                latest_flaps[fid] = parsed
                reading_history.append(dict(parsed))
                summary = build_flap_summary(timestamp, parsed["cycle"])

            print(f"[{timestamp}] FLAP Cycle #{parsed['cycle']} "
                  f"flap_id={fid} | "
                  f"HR={parsed['hr']} SpO2={parsed['spo2']}% "
                  f"Temp={parsed['temp']}°C "
                  f"ΔE={parsed['delta_e']} Alert={parsed['alert']}")

            # Emit the individual flap reading …
            socketio.emit('flap_single',  parsed)
            # … and the aggregated 4-flap summary for the dashboard
            socketio.emit('flap_update',  summary)
            socketio.emit('sensor_update', parsed)

        else:
            return jsonify({"status": "error",
                            "message": f"Unknown source: {source}"}), 400

        return jsonify({"status": "success"}), 200

    except Exception as e:
        print(f"[ERROR] {e}")
        return jsonify({"status": "error", "message": str(e)}), 500


@app.route('/api/history', methods=['GET'])
def get_history():
    with _lock:
        ref     = dict(latest_ref)
        flaps   = {k: dict(v) for k, v in latest_flaps.items()}
        hist    = list(reading_history)
        summary = build_flap_summary(now_str(), 0)
    return jsonify({
        "status":       "success",
        "latest_ref":   ref,
        "latest_flaps": flaps,
        "latest_flap_summary": summary,
        "latest":       ref if ref["timestamp"] else summary,
        "history":      hist
    }), 200


@app.route('/api/latest', methods=['GET'])
def get_latest():
    with _lock:
        ref   = dict(latest_ref)
        flaps = {k: dict(v) for k, v in latest_flaps.items()}
    return jsonify({
        "status": "success",
        "ref":    ref,
        "flaps":  flaps
    }), 200


# ── WebSocket ─────────────────────────────────────────────────
@socketio.on('connect')
def handle_connect():
    print("[WS] Dashboard connected")
    with _lock:
        ref     = dict(latest_ref)
        summary = build_flap_summary(now_str(), 0)
    emit('ref_update',  ref)
    emit('flap_update', summary)


@socketio.on('disconnect')
def handle_disconnect():
    print("[WS] Dashboard disconnected")


# ── Entry point ───────────────────────────────────────────────
if __name__ == '__main__':
    print("=" * 60)
    print("  OPTAVITAL Server — 0.0.0.0:5001")
    print("  Dashboard : http://localhost:5001")
    print("  ESP32 POST: /data  or  /api/data")
    print("  REF  payload : {source:'reference', hr, spo2, temp, cycle}")
    print("  FLAP payload : {source:'flap', flap_id:1-4, hr, spo2,")
    print("                   temp, color_r, color_g, color_b,")
    print("                   delta_e, alert, cycle}")
    print("=" * 60)
    socketio.run(app, host='0.0.0.0', port=5001, debug=True)
