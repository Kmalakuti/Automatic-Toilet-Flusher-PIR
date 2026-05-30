# Automatic Toilet Flusher - PIR

Raspberry Pi PIR-triggered automatic toilet flusher with a small Flask/Socket.IO dashboard and a C control daemon for GPIO and servo control.

## Hardware

- Raspberry Pi with `pigpio`
- PIR sensor on GPIO 17
- Servo on GPIO 12

## Files

- `control_daemon.c` - GPIO state machine and servo control daemon.
- `app.py` - Flask/Socket.IO dashboard and IPC client.
- `templates/index.html` - browser UI for status, tuning, manual servo test, and logs.
- `config.example.json` - sample runtime configuration.

## Install on Raspberry Pi

```sh
sudo apt-get update
sudo apt-get install -y gcc make pigpio libcjson-dev python3-venv
sudo systemctl enable --now pigpiod
python3 -m venv .venv
. .venv/bin/activate
pip install -r requirements.txt
make
cp config.example.json config.json
```

## Run

In one terminal:

```sh
sudo FLUSHER_CONFIG_FILE="$PWD/config.json" ./control_daemon
```

In another terminal:

```sh
. .venv/bin/activate
export FLUSHER_DATA_DIR="$PWD"
export FLASK_SECRET_KEY="change-me"
python app.py
```

Open `http://<raspberry-pi-ip>:5000`.

## Optional Google Sheet Logging

Set `GOOGLE_SHEET_WEB_APP_URL` before starting `app.py` to send completed cycle durations to a Google Apps Script endpoint. Leave it unset to disable external logging.
