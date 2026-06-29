# Traffic-Decongestion-Using-IoT
AI-powered IoT system using ESP32 and dual SG90 servos to optimize multi-lane crossroads. Uses Python TraffiSense AI (v7.0) with HSV filtering for real-time traffic tracking. Features adaptive green-light timers (10–50s), dynamic FreeRTOS tasks, and an Emergency Vehicle Override (EVO) interrupt



**Real-time Adaptive Traffic Management System with AI Vision & Emergency Pre-emption**

[![Hackathon Project](https://img.shields.io/badge/Hackathon-Project-blueviolet.svg)](https://github.com/yourusername/traffisense-ai)
[![ESP32](https://img.shields.io/badge/ESP32-Compatible-green.svg)](https://www.espressif.com/en/products/socs/esp32)
[![Groq AI](https://img.shields.io/badge/Groq-API-orange.svg)](https://groq.com)

---

## 📋 Table of Contents

- [Overview](#overview)
- [Key Features](#key-features)
- [System Architecture](#system-architecture)
- [Hardware Setup](#hardware-setup)
- [Software Stack](#software-stack)
- [Operational Workflow](#operational-workflow)
- [Network Configuration](#network-configuration)
- [Quick Deploy Checklist](#quick-deploy-checklist)
- [Troubleshooting](#troubleshooting)
- [Tech Stack](#tech-stack)
- [Use Cases](#use-cases)
- [Contributing](#contributing)
- [License](#license)

---

## 🚀 Overview

**Traffic-Decongestion-Using-IoT** is a hardware-software hybrid smart traffic management system that uses computer vision and an AI large language model to count vehicles at a 4-lane cardboard intersection prototype, then dynamically allocates green-light time proportional to traffic load.

### Problem Statement

Fixed-cycle traffic signals waste green time on empty lanes and cause avoidable congestion. Emergency vehicles (ambulances) are further delayed when they must queue behind a fixed schedule. Manual observation and reprogramming of signals is impractical at scale.

**Traffic-Decongestion-Using-IoT solves all three problems simultaneously using only low-cost hardware and a free-tier AI API.**

---

## ✨ Key Features

- **Real-time vehicle detection** via Groq LLaMA-4-Scout vision AI (free tier, 14,400 req/day)
- **HSV colour-space fallback** detection when AI is unavailable
- **Dynamic green-time allocation** based on traffic load formula
  - Load = Cars×4 + Riksha×3 + Bikes×2
  - Green = 10 + (Load/Total) × 40 seconds
- **Dual SG90 servo pointer** showing active lane direction (0°/90°/180°/270°)
- **Emergency pre-emption**: Mode 1 (pre-session, multi-lane) + Mode 2 (mid-session, single lane)
- **16×2 LCD + SSD1306 OLED** real-time countdown and lane status
- **Async web dashboard** (ESP32 serves HTML from Flash; SSE push updates)
- **RAM-safe design**: all HTML/logo in PROGMEM (Flash), saving ~87 KB of heap
- **FreeRTOS dual-core**: traffic cycle on Core 1, web server on Core 0

---

## 🏗️ System Architecture

### Component Map

```
┌─────────────────────────────────────────────────────────────────┐
│                      TraffiSense AI System                      │
├─────────────────────────────────────────────────────────────────┤
│                                                                 │
│  ┌─────────────┐      ┌─────────────┐      ┌─────────────┐   │
│  │  IP Camera  │─────▶│   Vision    │─────▶│    ESP32    │   │
│  │  (Android)  │      │   Server    │      │  Traffic   │   │
│  │             │      │  (Flask)    │      │   Engine   │   │
│  └─────────────┘      └─────────────┘      └─────────────┘   │
│                              │                       │          │
│                              ▼                       ▼          │
│                    ┌─────────────┐      ┌─────────────────┐   │
│                    │  Groq API   │      │  Servo/LED/LCD  │   │
│                    │  LLaMA-4    │      │  OLED/Buzzer    │   │
│                    └─────────────┘      └─────────────────┘   │
│                              │                       │          │
│                              ▼                       ▼          │
│                    ┌─────────────┐      ┌─────────────────┐   │
│                    │  HSV        │      │  Web Dashboard  │   │
│                    │  Fallback   │      │  (SSE Stream)   │   │
│                    └─────────────┘      └─────────────────┘   │
└─────────────────────────────────────────────────────────────────┘
```

### Hardware Components

| Component | Role |
|-----------|------|
| ESP32-WROOM-32 | Traffic cycle, web server, LED/servo control |
| 2× SG90 Servo | Pointer arm indicating active lane |
| 12× LEDs (R/Y/G × 4) | Traffic signal for each lane |
| LCD 16×2 I2C (0x27) | Live countdown and load display |
| SSD1306 OLED 0.96" | Phase/timer large-digit display |
| Active Buzzer | Emergency audio alert |
| Android/IP Camera | Overhead MJPEG stream of intersection |

---

## 🔧 Hardware Setup

### GPIO Pinout

#### LED Assignments

| Lane | Red GPIO | Yellow GPIO | Green GPIO |
|------|----------|-------------|------------|
| 1 | 32 | 33 | 25 |
| 2 | 26 | 27 | 16 |
| 3 | 17 | 18 | 4 |
| 4 | 19 | 23 | 15 |

*Each LED anode connects through a 220Ω resistor to the GPIO pin. Cathode to GND.*

#### Servo Angle Mapping

| Lane | Heading | Servo S1 (GPIO13) | Servo S2 (GPIO2) |
|------|---------|------------------|------------------|
| 1 | 0° | 180° | 180° |
| 2 | 90° | 180° | 90° |
| 3 | 180° | 180° | 0° |
| 4 | 270° | 90° | 0° |

#### I2C Bus

- **SDA** = GPIO21, **SCL** = GPIO22
- LCD 16×2: I2C address 0x27 (try 0x3F if nothing shows)
- OLED SSD1306: I2C address 0x3C
- Pull-up resistors (4.7kΩ) to 3.3V recommended

#### Other Pins

- **Buzzer** (active): + to GPIO12, - to GND
- **ESP32** powered via USB (5V) or VIN pin
- **Servos**: VCC to 5V, GND to common GND
- **OLED VCC**: 3.3V from ESP32
- **LCD VCC**: 5V rail

---

## 💻 Software Stack

| File | Language / Framework | Purpose |
|------|---------------------|---------|
| `smart_traffic_esp32_v6_2.ino` | C++ / Arduino ESP32 | Traffic engine, web routes, FreeRTOS tasks |
| `dashboard.h` | C++ header (PROGMEM) | HTML + logo stored in Flash |
| `traffic_vision.py` | Python 3 / Flask | Vision server: Groq + HSV pipeline |
| `vision_config.json` | JSON | API key, camera URL, HSV tuning, lane polygons |
| `start_traffic.bat / .sh` | Batch / Bash | One-click launcher for Windows / Linux-Mac |
| `requirements.txt` | pip | flask, opencv-python, numpy, requests, Pillow |

---

## 🔄 Operational Workflow

### Full Session Lifecycle

1. **Boot**: ESP32 powers on, attaches servos at Lane 1 home position (S1=180°, S2=180°), connects to WiFi, and starts the AsyncWebServer. LCD shows IP address for 2 seconds.

2. **Capture**: Operator opens the dashboard in a browser at `http://<ESP32-IP>`. Clicks 'Capture & Analyse'. The dashboard POSTs to the Python vision server at `:5000/capture`.

3. **Detection**: The vision server grabs a fresh frame from the IP camera (MJPEG stream). It first attempts analysis via the Groq API (sends base64 JPEG + prompt). On success, a JSON object with per-lane vehicle counts is returned. On failure (network, rate-limit, 403), the HSV colour-space pipeline runs as fallback.

4. **Start cycle**: Operator reviews counts in the dashboard, optionally sets ambulance flags, then clicks 'Start'. A POST to `/start` sends lane data to the ESP32. The ESP32 calculates loads and green times, then spawns the `trafficCycleTask` on Core 1.

5. **Cycle execution**: The task services lanes in priority order (emergency lanes first, then normal). For each lane transition: dual yellow flash + servo move (concurrent), then immediate green. The SSE stream (`/events`) pushes JSON state at 800 ms intervals plus every meaningful event.

6. **Completion**: After all lanes served, servo homes to Lane 1, all LEDs go RED, LCD shows 'Cycle Complete'. Dashboard offers Repeat or Reset.

---

## 🌐 Network Configuration

**⚠️ CRITICAL FOR HACKATHON**

On hackathon WiFi you MUST update credentials in the `.ino` file and re-flash before the demo. IPs are assigned by DHCP — check the LCD on boot for the ESP32's new IP.

### Files and Lines to Change

| File | What to change | Where |
|------|---------------|-------|
| `smart_traffic_esp32_v6_2.ino` | `WIFI_SSID` and `WIFI_PASSWORD` | Lines 84–85 |
| `vision_config.json` | `camera_source` (IP camera URL) | Update phone IP if it changes |
| Dashboard UI | Vision server IP field | Enter at runtime in the browser — no file change needed |

### Address Reference After WiFi Change

| Service | Address | How to find IP |
|---------|---------|----------------|
| ESP32 Dashboard | `http://<ESP32-IP>/` | LCD shows IP on boot; also Serial monitor |
| Vision Server | `http://<LAPTOP-IP>:5000/` | Run `ipconfig` (Win) or `ip a` (Linux) |
| IP Camera (phone) | `http://<PHONE-IP>:8080/video` | DroidCam / IPWebcam shows URL on app screen |

### Startup Order

Always start in this order to avoid connection failures:

1. Connect all devices (ESP32, phone, laptop) to hackathon WiFi
2. Start DroidCam / IPWebcam on phone — note the stream URL
3. Update `vision_config.json` `camera_source` if phone IP changed
4. Run `start_traffic.bat` (Windows) or `bash start_traffic.sh`
5. Power on ESP32 — read its IP from the LCD (2-second display)
6. Open `http://<ESP32-IP>/` in browser on laptop
7. Enter laptop IP in dashboard Vision card and click Connect

---

## ✅ Quick Deploy Checklist

| Task | Details |
|------|---------|
| **WIFI** | Update `WIFI_SSID` + `WIFI_PASSWORD` in `.ino` lines 84–85, then re-flash via Arduino IDE |
| **FLASH** | Board: ESP32 Dev Module. Partition: Huge App (3MB). Upload speed: 115200 |
| **VISION** | Run: `start_traffic.bat` — installs deps and starts Flask server on port 5000 |
| **CAMERA** | Install DroidCam or IP Webcam on Android. Stream URL format: `http://<PHONE-IP>:8080/video` |
| **BROWSER** | Navigate to `http://<ESP32-IP>` (shown on LCD after boot). Do NOT use `localhost:5000` |

---

## 🐛 Troubleshooting

| Problem | Root Cause | Solution |
|---------|------------|----------|
| ESP32 random whitescreen crash | 86.6 KB HTML + 21 KB logo in RAM; heap exhausted | Moved to PROGMEM (Flash). HTML: 55.7 KB, Logo: 28.3 KB. 0 KB RAM consumed. |
| Servo 180° boot sweep | `servo.write(0°)` contradicted home position (180°) | Write SERVO_S1[0] and SERVO_S2[0] (180°, 180°) immediately after attach() |
| Groq API HTTP 403 error 1010 | Cloudflare bot-detection blocking requests | Added User-Agent, Accept, Accept-Language, Origin, Referer headers |
| HSV fallback wrong counts | HSV ranges too narrow | Widened all HSV ranges; added dual-range red, orange-yellow, dark-bike range |
| Task stack overflow | Stack set to 8192 bytes; too small | Increased task stack to 12288 bytes |
| Mid-session ambulance looping | Second mid-session ambulance could re-interrupt | Added `midSessionEmergActive` boolean guard |
| LCD ghost characters | LCD cache not invalidated | `lcdCacheInit()` called in `lcdFull()` to force full re-render |

---

## 🛠️ Tech Stack

### ESP32 Libraries

- **ESP32Servo** v0.13.0 — SG90 PWM control with software-tracked positions
- **ESPAsyncWebServer** v1.2.3 — Non-blocking HTTP server; SSE push via AsyncEventSource
- **ArduinoJson** v6 — StaticJsonDocument for zero-heap-allocation JSON
- **LiquidCrystal_I2C** — I2C LCD with character-diff cache
- **Adafruit SSD1306 + GFX** — OLED render; large-digit timer at TextSize 4
- **WiFi.h** — Station mode connection with 30-attempt retry loop
- **FreeRTOS** (built-in) — xTaskCreatePinnedToCore pins traffic task to Core 1

### Vision Server (Python)

- **Flask** — Micro web framework; threaded=True for concurrent capture requests
- **OpenCV (cv2)** — MJPEG capture, frame normalisation, HSV processing
- **NumPy** — Array operations for mask combination and contour area filtering
- **urllib** (stdlib) — Groq HTTP POST with Cloudflare-compatible headers
- **Threading** — Background camera loop; `_result_lock` for thread-safe last result storage

### Traffic Cycle Algorithm

The `trafficCycleTask` implements a priority queue scheduler:
- Scans for `ambulanceFlag` or `ambulancePreSet` on unserved lanes
- **Multi-emergency**: all flagged lanes go GREEN at once; servo points to highest-load lane
- **Single-lane service**: `doTransition()` handles dual-yellow + concurrent servo movement
- Main queue rebuilt after interruption preserving remaining time for interrupted lane

---

## 📊 Use Cases

### Normal Traffic Cycle
Cameras detect 3 cars in Lane 1, 1 riksha in Lane 2, 2 bikes in Lane 3, empty Lane 4.
- **Loads**: L1=12, L2=3, L3=4, L4=0
- **Total**=19
- **Green times**: L1=35s, L2=16s, L3=18s, L4=10s
- System services L1 first (highest load), servo points north

### Pre-Session Multi-Emergency (Mode 1)
Before pressing Start, operator flags Lane 1 and Lane 3 as ambulance. Both lanes go GREEN simultaneously. Servo points to higher-load lane. Buzzer beeps 2× per second.

### Mid-Session Emergency (Mode 2)
Lane 2 is currently GREEN with 18s remaining. Operator clicks ambulance for Lane 4. Lane 2 flashes yellow and pauses with 17s saved. Lane 4 goes GREEN immediately. After Lane 4 clears, Lane 2 resumes from 17s.

### Groq API Unavailable / Offline
If the hackathon venue has restricted internet, Groq will fail. The system automatically falls back to HSV colour detection. Place coloured cuboids on the cardboard model; the camera captures the frame; HSV counts by colour.

---

## 📦 Arduino Library Versions

| Library | Minimum Version | Install Via |
|---------|----------------|-------------|
| ESP32Servo | 0.13.0 | Arduino Library Manager |
| ESPAsyncWebServer | 1.2.3 | GitHub: me-no-dev |
| AsyncTCP | 1.1.4 | GitHub: me-no-dev |

---

## 🤝 Contributing

Contributions are welcome! Please feel free to submit a Pull Request.

1. Fork the repository
2. Create your feature branch (`git checkout -b feature/AmazingFeature`)
3. Commit your changes (`git commit -m 'Add some AmazingFeature'`)
4. Push to the branch (`git push origin feature/AmazingFeature`)
5. Open a Pull Request

---

## 📄 License

This project is open source and available under the MIT License.

---

## 🙏 Acknowledgments

- Groq for providing free-tier AI API access
- ESP32 community for excellent libraries and documentation
- OpenCV and Flask communities for powerful vision processing tools

---

**Built with ❤️ for smarter cities**
