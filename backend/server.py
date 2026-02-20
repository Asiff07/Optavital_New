from flask import Flask, render_template, request, jsonify
from flask_socketio import SocketIO, emit
from flask_cors import CORS
import datetime
from collections import deque

app = Flask(__name__)
app.config['SECRET_KEY'] = 'secret!'
CORS(app)
socketio = SocketIO(app, cors_allowed_origins="*")

# ─── Data Storage ─────────────────────────────────────────────
latest_data = {
    "hr": 0,
    "spo2": 0,
    "temp": 0,
    "color": "#000000",
    "cycle": 0,
    "timestamp": None
}

# Store last 200 cycle readings
reading_history = deque(maxlen=200)

# ─── Routes ───────────────────────────────────────────────────
@app.route('/')
def index():
    return render_template('index.html')

@app.route('/data', methods=['POST'])
@app.route('/api/data', methods=['POST'])
def receive_data():
    """Handle incoming sensor data from ESP32.
    Accepts JSON: {"cycle":1, "hr":79.2, "spo2":98.0, "temp":37.77, "color":"#FF8040"}
    """
    global latest_data
    try:
        data = request.json

        if not data:
            return jsonify({"status": "error", "message": "No data received"}), 400

        timestamp = datetime.datetime.now().strftime("%H:%M:%S")

        latest_data = {
            "hr":        round(float(data.get("hr",   0)), 1),
            "spo2":      round(float(data.get("spo2", 0)), 1),
            "temp":      round(float(data.get("temp", 0)), 2),
            "color":     data.get("color", "#000000"),
            "cycle":     int(data.get("cycle", 0)),
            "timestamp": timestamp
        }

        reading_history.append(dict(latest_data))

        print(f"[{timestamp}] Cycle {latest_data['cycle']} | "
              f"HR: {latest_data['hr']} BPM | "
              f"SpO2: {latest_data['spo2']}% | "
              f"Temp: {latest_data['temp']}°C | "
              f"Color: {latest_data['color']}")

        # Broadcast to all connected dashboard clients
        socketio.emit('sensor_update', latest_data)

        return jsonify({"status": "success"}), 200

    except Exception as e:
        print(f"Error processing data: {e}")
        return jsonify({"status": "error", "message": str(e)}), 500

@app.route('/api/history', methods=['GET'])
def get_history():
    """Return stored reading history for dashboard initial load."""
    return jsonify({
        "status": "success",
        "latest": latest_data,
        "history": list(reading_history)
    }), 200

@app.route('/api/latest', methods=['GET'])
def get_latest():
    """Return only the latest reading."""
    return jsonify({"status": "success", "data": latest_data}), 200

# ─── SocketIO Events ──────────────────────────────────────────
@socketio.on('connect')
def handle_connect():
    print(f"[WS] Dashboard client connected")
    emit('sensor_update', latest_data)

@socketio.on('disconnect')
def handle_disconnect():
    print(f"[WS] Dashboard client disconnected")

# ─── Main ─────────────────────────────────────────────────────
if __name__ == '__main__':
    print("=" * 55)
    print("  OPTAVITAL Server — listening on 0.0.0.0:5001")
    print("  Dashboard: http://localhost:5001")
    print("  ESP32 endpoint: POST /data")
    print("  JSON format: {cycle, hr, spo2, temp, color}")
    print("=" * 55)
    socketio.run(app, host='0.0.0.0', port=5001, debug=True)
