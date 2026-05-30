import eventlet
eventlet.monkey_patch()

import os
import secrets
import json
import socket
import threading
import csv
from datetime import datetime
from flask import Flask, render_template, jsonify
from flask_socketio import SocketIO
import requests

DEFAULT_DATA_DIR = os.environ.get("FLUSHER_DATA_DIR", os.getcwd())
C_DAEMON_HOST = os.environ.get("FLUSHER_DAEMON_HOST", "localhost")
C_DAEMON_PORT = int(os.environ.get("FLUSHER_DAEMON_PORT", "8001"))
CONFIG_FILE = os.environ.get("FLUSHER_CONFIG_FILE", os.path.join(DEFAULT_DATA_DIR, "config.json"))
CSV_LOG_FILE = os.environ.get("FLUSHER_CSV_LOG_FILE", os.path.join(DEFAULT_DATA_DIR, "pir_log.csv"))
GOOGLE_SHEET_WEB_APP_URL = os.environ.get("GOOGLE_SHEET_WEB_APP_URL", "")

# --- Flask App Setup ---
app = Flask(__name__)
app.config['SECRET_KEY'] = os.environ.get("FLASK_SECRET_KEY", secrets.token_hex(32))
socketio = SocketIO(app, async_mode='eventlet', cors_allowed_origins="*")

# --- Global Variables ---
state_lock = threading.Lock()
current_state = { "state": "UNKNOWN", "daemon_connected": False }
c_daemon_socket = None

# --- Logging and Helper Functions ---
def log_to_google_sheet(duration):
    if not GOOGLE_SHEET_WEB_APP_URL:
        return
    try:
        headers = {'Content-Type': 'application/json'}
        payload = {'duration': duration}
        requests.post(GOOGLE_SHEET_WEB_APP_URL, headers=headers, data=json.dumps(payload), timeout=10)
    except Exception as e:
        print(f"Error sending request to Google Sheet: {e}")

def log_event_to_csv(event_type, details):
    timestamp = datetime.now().isoformat()
    try:
        os.makedirs(os.path.dirname(CSV_LOG_FILE), exist_ok=True)
        with open(CSV_LOG_FILE, 'a', newline='') as f:
            writer = csv.writer(f)
            writer.writerow([timestamp, event_type, details])
    except Exception as e:
        print(f"Error logging event to CSV: {e}")

def load_config():
    try:
        with open(CONFIG_FILE, 'r') as f: return json.load(f)
    except (FileNotFoundError, json.JSONDecodeError):
        # --- UPDATE: Added required_high_s to default config ---
        return { 
            "validation_s": 7, "required_high_s": 7, "motion_s": 45, 
            "final_wait_s": 120, "start_pulse": 1000, "stop_pulse": 2000 
        }

def save_config(config_data):
    os.makedirs(os.path.dirname(CONFIG_FILE), exist_ok=True)
    with open(CONFIG_FILE, 'w') as f: json.dump(config_data, f, indent=4)

def update_state(new_state_dict):
    with state_lock:
        current_state.update(new_state_dict)
        socketio.emit('status_update', current_state.copy())

def get_state():
    with state_lock: return current_state.copy()

# --- Background Task ---
def listen_to_c_daemon():
    global c_daemon_socket
    while True:
        try:
            update_state({"daemon_connected": False, "state": "CONNECTING"})
            c_daemon_socket = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            c_daemon_socket.connect((C_DAEMON_HOST, C_DAEMON_PORT))
            update_state({"daemon_connected": True})
            
            f = c_daemon_socket.makefile()
            for line in f:
                try:
                    data = json.loads(line)
                    message_type = data.get("type")
                    
                    if message_type == "status":
                        new_state = data.get('state')
                        update_state({"state": new_state})
                        
                        if new_state == 'ACTION_MOVE_TO_STOP':
                            config = load_config()
                            log_event_to_csv('Servo Action', f"Move to STOP position ({config['stop_pulse']}us)")
                        elif new_state == 'ACTION_MOVE_TO_START':
                            config = load_config()
                            log_event_to_csv('Servo Action', f"Move to START position ({config['start_pulse']}us)")

                    elif message_type == "gpio":
                        level_str = "HIGH" if data.get('level') == 1 else "LOW"
                        details = f"Level: {level_str} (State: {data.get('state')})"
                        socketio.emit('gpio_update', data)
                        log_event_to_csv('PIR', details)

                    elif message_type == "event_log":
                        socketio.start_background_task(log_to_google_sheet, data.get('duration'))
                except (json.JSONDecodeError, KeyError) as e:
                    print(f"Error processing message: {e} | Message: {line.strip()}")
        except Exception as e:
            print(f"An error occurred with C daemon connection: {e}")
        finally:
            c_daemon_socket = None
            update_state({"daemon_connected": False, "state": "UNKNOWN"})
            socketio.sleep(5)

# --- Flask Routes and SocketIO Events ---
@app.route('/')
def index(): return render_template('index.html')

@app.route('/get_logs')
def get_logs():
    logs = []
    try:
        with open(CSV_LOG_FILE, 'r') as f:
            reader = csv.reader(f)
            next(reader, None) 
            for row in reader:
                if len(row) == 3:
                    logs.append({"timestamp": row[0], "event": row[1], "details": row[2]})
    except FileNotFoundError:
        return jsonify({"error": "Log file not found"}), 404
    except Exception as e:
        return jsonify({"error": f"Could not read log file: {e}"}), 500
    return jsonify(logs[::-1])

@app.route('/clear_logs', methods=['POST'])
def clear_logs():
    try:
        with open(CSV_LOG_FILE, 'w', newline='') as f:
            writer = csv.writer(f)
            writer.writerow(['Timestamp', 'Event', 'Details'])
        return jsonify({"status": "success", "message": "Logs cleared."})
    except Exception as e:
        return jsonify({"status": "error", "message": str(e)}), 500

@socketio.on('connect')
def handle_connect():
    socketio.emit('status_update', get_state())
    socketio.emit('config_update', load_config())

@socketio.on('get_config')
def handle_get_config():
    socketio.emit('config_update', load_config())

@socketio.on('set_config')
def handle_set_config(config):
    save_config(config)
    log_event_to_csv('Config', 'Settings saved via web UI')
    if c_daemon_socket:
        try:
            # --- UPDATE: Command now includes required_high_s ---
            command = (f"SET {config['validation_s']} {config['required_high_s']} {config['motion_s']} "
                       f"{config['final_wait_s']} {config['start_pulse']} {config['stop_pulse']}\n")
            c_daemon_socket.sendall(command.encode('utf-8'))
        except Exception as e: print(f"Failed to send command to C daemon: {e}")

@socketio.on('servo_move')
def handle_servo_move(data):
    pulse = data.get('pulse', 1500)
    log_event_to_csv('Servo', f"Live preview move to {pulse}us")
    if c_daemon_socket:
        try:
            command = f"SERVO {pulse}\n"
            c_daemon_socket.sendall(command.encode('utf-8'))
        except Exception as e: print(f"Failed to send servo move command: {e}")

@socketio.on('test_servo_cycle')
def handle_test_servo_cycle():
    log_event_to_csv('Servo', 'Manual test cycle triggered')
    if c_daemon_socket:
        try:
            command = "CYCLE\n"
            c_daemon_socket.sendall(command.encode('utf-8'))
        except Exception as e:
            print(f"Failed to send CYCLE command: {e}")

if __name__ == '__main__':
    try:
        os.makedirs(os.path.dirname(CSV_LOG_FILE), exist_ok=True)
        with open(CSV_LOG_FILE, 'x', newline='') as f:
            writer = csv.writer(f)
            writer.writerow(['Timestamp', 'Event', 'Details'])
    except FileExistsError:
        pass
    
    socketio.start_background_task(
        log_to_google_sheet, 
        "System Started at " + datetime.now().strftime('%Y-%m-%d %H:%M:%S')
    )
    
    socketio.start_background_task(target=listen_to_c_daemon)
    print("Starting web server on http://0.0.0.0:5000")
    socketio.run(app, host='0.0.0.0', port=5000)
