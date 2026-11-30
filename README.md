# Noise X

Noise X is a local dashboard and ESP32 sound-monitor project. The browser dashboard plots a relative microphone index and optional ESP32 GPS coordinates. It does not measure calibrated dB(A) or assess hearing safety.

## PC dashboard server

Install Node.js, then run these commands from the project directory in PowerShell:

```powershell
$env:NOISEX_BIND = "0.0.0.0"
$env:NOISEX_PORT = "8080"
$env:NOISEX_ALLOWED_CLIENTS = "YOUR_PC_IP,YOUR_ESP32_IP"
node .\server.js
```

Open `http://YOUR_PC_IP:8080/` from a device on the same network. The server creates `.noisex-device-token` on first run. Keep this file private; it is ignored by Git.

## ESP32

Use an ESP32 board with an analog-output microphone module such as MAX4466. Set `WIFI_SSID`, `WIFI_PASSWORD`, `SERVER_URL`, and `DEVICE_TOKEN` in `esp32-noisex.ino` before compiling. Copy the token from the PC server's `.noisex-device-token` file into the firmware, and do not publish the configured sketch or token.

Wiring:

| Module | ESP32 |
| --- | --- |
| Microphone OUT | GPIO 34 |
| Microphone VCC | 3.3V |
| Microphone GND | GND |
| NEO-6M TX | GPIO 16 (UART2 RX) |
| NEO-6M GND | GND |
| OLED SDA | GPIO 21 |
| OLED SCL | GPIO 22 |

Keep the microphone output at or below 3.3V. Install TinyGPSPlus, Adafruit GFX, and Adafruit SSD1306. The optional dashboard file for ESP32 LittleFS hosting is `esp32-noisex/data/index.html`; the PC server can host the dashboard without uploading LittleFS.

## Measurement limits

The 0–100 value is a relative RMS microphone index. It can compare changes with the same sensor and setup, but it is not calibrated sound pressure (dB or dB(A)), and must not be used for hearing-risk or compliance decisions.
