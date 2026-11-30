# CPE-3B Attendance System (v2 — Optimized Edge & Web Biometric Platform)

An automated, edge-assisted facial recognition attendance system built around an **ESP32-CAM** hardware node (**16×2 I2C LCD**, **MM-FMD Low-Level Trigger Buzzer**, and **MicroSD offline buffer**) paired with a real-time **Python Flask + OpenCV YuNet/SFace** server and web dashboard.

Version **v2** introduces low-latency camera streaming, landmark-validated face framing guidance synced to both the web UI and the 16×2 LCD, loop-free offline capture and automatic attendance reconciliation, and a streamlined management interface.

---

## Table of Contents

1. [What's New in v2](#1-whats-new-in-v2)
2. [System Architecture & Directory Structure](#2-system-architecture--directory-structure)
3. [Hardware Components (Bill of Materials)](#3-hardware-components-bill-of-materials)
4. [Conflict-Free Wiring Configuration](#4-conflict-free-wiring-configuration)
5. [Core Features](#5-core-features)
6. [Software Setup & Installation](#6-software-setup--installation)
7. [ESP32-CAM Firmware Flashing Guide](#7-esp32-cam-firmware-flashing-guide)
8. [API Reference](#8-api-reference)
9. [LCD & Buzzer Alert Matrix](#9-lcd--buzzer-alert-matrix)
10. [Troubleshooting](#10-troubleshooting)

---

## 1. What's New in v2

- **Zero-Lag Camera & HTTP Keep-Alive Pipeline:** Eliminated double frame-grab discards (`CAMERA_GRAB_LATEST` used directly), enabled persistent TCP reuse (`setReuse(true)`) for `/api/verify_frame`, and added non-blocking MJPEG frame pacing (`~28 FPS`) so live browser previews and standalone scans run smoothly without lag.
- **Landmark-Validated Face Framing Gate:** YuNet 5-point landmark geometry checks (eye/nose bounding validation, aspect ratio, and viewport margins) reject partial heads and edge-clipped faces before running recognition—preventing false `ACCESS DENIED` alerts and displaying real-time alignment guidance (`Move Left`, `Move Right`, `Tilt Chin Up`, `Tilt Chin Down`, `Move Closer`, `Move Back`, `Hold Still...`) on both the web banner and the 16×2 I2C LCD.
- **Improved Recognition Accuracy & Anti-Spoofing:** Added CLAHE luminance equalization for OV2640 indoor lighting consistency, second-best cosine similarity margin checks (`SECOND_BEST_MARGIN = 0.045`), Laplacian sharpness + HSV saturation liveness filtering, and consecutive multi-frame streak confirmation (2 frames for enrolled match, 3 frames for unknown alert).
- **Self-Healing 16×2 LCD Cache Refresh:** Server-side (`1.2s`) and firmware-side (`1.2s`) prompt expiration combined with a 5-second DDRAM hard-sync prevents stale text freezing on the LCD.
- **Loop-Free Offline Capture & Attendance Reconciliation:**
  - Empty-room and occupied-scene baseline tracking captures each student stepping up while offline (`BUF_<YYYY-MM-DD>_<HH-MM-SSAM/PM>.jpg`) and resets cleanly when they step away so consecutive students are recorded without save loops.
  - NVS (`Preferences`) epoch persistence + server RTC sync preserves accurate timestamps across reboots even without internet/NTP.
  - Snapshot-before-delete batch uploading (`flushAndDeleteOfflineBufferToServer`) drains `/offline_buffer/` cleanly upon reconnect, evaluates all detected faces in each offline frame, and logs `PRESENT` or `LATE` attendance for the class scheduled at capture time (overriding auto-marked `ABSENT` if the class already ended while offline).
- **Streamlined Web Dashboard UI:** Added a **Reset** filter button in Attendance Logs and decluttered the **Registered Students** table with compact student identity cells and capped subject chips (`+N` overflow tooltip).

---

## 2. System Architecture & Directory Structure

```text
esp32-attendance-server/
├── app.py                              # Flask REST API, live verification, telemetry & offline sync
├── database.py                         # SQLite schema, schedule validation, auto-absent & CSV sync
├── face_engine.py                      # YuNet face detector, landmark framing gate, SFace matcher & liveness
├── requirements.txt                    # Python dependencies (Flask, OpenCV, NumPy)
├── attendance.db                       # SQLite database (auto-created on first run)
├── models/
│   ├── face_detection_yunet_2023mar.onnx
│   └── face_recognition_sface_2021dec.onnx
├── esp32_cam_firmware/
│   └── esp32_cam_firmware.ino          # Autonomous ESP32-CAM firmware (LCD, Buzzer, SD, MJPEG)
├── templates/
│   └── index.html                      # Single-page responsive Tailwind CSS dashboard
├── static/
│   ├── css/style.css                   # Custom calendar grid & status banner transitions
│   └── js/
│       ├── camera.js                   # Webcam/ESP32 stream controller & live frame scanner
│       └── dashboard.js                # Logs, calendar, student enrollment & schedule CRUD
├── enrolled_faces/                     # 128-D .npy face embeddings & reference .jpg portraits
├── captured_proofs/                    # Attendance proof snapshots (<Date>/<SubjectCode>/*.jpg)
└── attendance_logs/                    # Daily per-subject CSV exports (<Date>/<Subject>/*.csv)
```

---

## 3. Hardware Components (Bill of Materials)

| Component                    | Specification / Model                                            | Role in System                                                                                                       |
| :--------------------------- | :--------------------------------------------------------------- | :------------------------------------------------------------------------------------------------------------------- |
| **Microcontroller & Camera** | **AI-Thinker ESP32-CAM** (OV2640 / OV3660, PSRAM)                | Captures video frames, hosts MJPEG stream (`:81/stream`) & snapshot (`/capture`), runs standalone & offline scanning |
| **Power Supply Module**      | **MB102 Breadboard Power Supply** (5V & 3.3V regulated rails)    | Provides clean, stable 5V power to ESP32-CAM and 5V LCD without brownouts                                            |
| **Logic Level Shifter**      | **4-Channel Bi-Directional I2C Level Shifter** (3.3V LV ↔ 5V HV) | Safely translates 3.3V ESP32 I2C signals (`SDA`/`SCL`) to 5V logic for the PCF8574 LCD                               |
| **Character Display**        | **16×2 I2C LCD Display** (HD44780 + PCF8574 I2C Backpack)        | Displays active class status, real-time clock, face-framing prompts, and attendance alerts                           |
| **Audio Indicator**          | **MM-FMD Low-Level Trigger Active Buzzer Module**                | Provides immediate single/double/triple beep confirmation on GPIO 1 (`U0T`)                                          |
| **Local Edge Storage**       | **MicroSD Card** (FAT32 formatted, ≤ 32 GB recommended)          | Stores offline capture buffer (`/offline_buffer`) and mirrors enrolled portraits, proofs, and CSVs 1:1               |
| **Host Server**              | **Laptop / PC** (Python 3.10+, Flask, OpenCV)                    | Runs YuNet + SFace neural inference, SQLite database, and web dashboard on port `5000`                               |

---

## 4. Conflict-Free Wiring Configuration

Because the AI-Thinker ESP32-CAM shares pins with the camera (`OV2640`), `PSRAM`, `SD_MMC` slot, and onboard Flash LED (`GPIO 4`), peripherals are mapped to **conflict-free GPIOs** with UART0 RX disabled (`Serial.begin(115200, SERIAL_8N1, -1, 1)`) and UART0 TX handed over to the buzzer after boot.

### 4.1 Power Distribution (MB102)

| MB102 Rail       | Connected Pins                                                                          |
| :--------------- | :-------------------------------------------------------------------------------------- |
| **5V Output**    | `ESP32-CAM 5V`, `Level Shifter HV`, `16×2 I2C LCD VCC`                                  |
| **3.3V Output**  | `Level Shifter LV`, `MM-FMD Buzzer VCC`                                                 |
| **GND (Common)** | `ESP32-CAM GND`, `Level Shifter GND (LV & HV)`, `16×2 I2C LCD GND`, `MM-FMD Buzzer GND` |

### 4.2 16×2 I2C LCD via Bi-Directional Logic Level Shifter (50 kHz)

| ESP32-CAM Pin    | Level Shifter (3.3V LV) | Level Shifter (5V HV) | 16×2 I2C LCD Pin | Notes                                                     |
| :--------------- | :---------------------- | :-------------------- | :--------------- | :-------------------------------------------------------- |
| **GPIO 13**      | `LV1`                   | `HV1`                 | `SDA`            | Hardware I2C Data (`LCD_SDA_PIN = 13`)                    |
| **GPIO 3 (U0R)** | `LV2`                   | `HV2`                 | `SCL`            | Hardware I2C Clock (`LCD_SCL_PIN = 3`; UART0 RX disabled) |
| **3.3V**         | `LV`                    | —                     | —                | Low-voltage reference                                     |
| **5V**           | —                       | `HV`                  | `VCC`            | High-voltage reference & LCD backlight                    |
| **GND**          | `GND`                   | `GND`                 | `GND`            | Common ground reference                                   |

> **Note:** Firmware automatically scans I2C addresses (`0x08`–`0x77`, typically `0x27` or `0x3F`) on `(SDA=13, SCL=3)` and falls back to swapped `(SDA=3, SCL=13)` if needed.

### 4.3 MM-FMD Low-Level Trigger Active Buzzer

| ESP32-CAM Pin    | MM-FMD Buzzer Pin | Logic Behavior                                                              |
| :--------------- | :---------------- | :-------------------------------------------------------------------------- |
| **GPIO 1 (U0T)** | `I/O` (Signal)    | `LOW` = Beep (`BUZZER_ACTIVE_LEVEL`), `HIGH` = Silent (`BUZZER_IDLE_LEVEL`) |
| **3.3V**         | `VCC`             | Module power                                                                |
| **GND**          | `GND`             | Common ground                                                               |

> **Flashing Note:** Disconnect the buzzer signal wire from **GPIO 1 (`U0T`)** and bridge **GPIO 0 to GND** while uploading firmware via USB-TTL programmer. Reconnect GPIO 1 and remove the GPIO 0 jumper before pressing **RST**.

### 4.4 Internal Camera & MicroSD Pin Reference (Do Not Reuse)

- **OV2640 Camera:** `PWDN=32`, `XCLK=0`, `SIOD=26`, `SIOC=27`, `Y9=35`, `Y8=34`, `Y7=39`, `Y6=36`, `Y5=21`, `Y4=19`, `Y3=18`, `Y2=5`, `VSYNC=25`, `HREF=23`, `PCLK=22`.
- **MicroSD (`SD_MMC` 1-bit mode):** `CLK=14`, `CMD=15`, `D0=2`.
- **Onboard Flash LED (`GPIO 4`):** Actively driven `LOW` by `keepFlashGroundedOff()` after every SD operation to prevent flash pulses during writes.

---

## 5. Core Features

1. **Dual-Mode Face Recognition (Web Dashboard + Standalone Edge Node):**
   - **Live Dashboard Mode:** Streams MJPEG video (`http://<ESP32_IP>:81/stream`) or local webcam feed with real-time framing feedback and scan history.
   - **Standalone Autonomous Mode:** When no browser tab is viewing the stream, the ESP32-CAM directly posts frames to `/api/verify_frame` every `380ms` and displays results on the 16×2 LCD and buzzer.
2. **Offline MicroSD Buffering & Automatic Reconciliation:**
   - If the server or Wi-Fi goes offline, the ESP32-CAM switches to `Offline Scanner` mode, detects arriving subjects against an adaptive empty-room baseline, and saves timestamped JPEG captures to `/offline_buffer/BUF_<Date>_<Time>.jpg`.
   - Once connectivity is restored, buffered captures are batch-uploaded to `/api/esp32/sync_offline`, matched against all enrolled students, and logged to the scheduled class active at the capture timestamp.
3. **1:1 MicroSD Storage Mirroring:**
   - Enrolled portraits (`/enrolled_faces`), attendance proof snapshots (`/captured_proofs/<Date>/<SubjectCode>/`), and daily CSV reports (`/attendance_logs/<Date>/<Subject>/`) are synchronized between the host server and the ESP32-CAM MicroSD card via `sd_sync_queue` and `/api/esp32/reconcile_manifest`.
4. **Subject-Aware Attendance & Auto-Absent Enforcement:**
   - Supports weekly class schedules (`Monday`–`Sunday`), automatic `PRESENT` (≤ 15 min from start) vs. `LATE` (> 15 min) classification, subject enrollment verification (`NOT_ENROLLED` guard), and automatic `ABSENT` marking once a scheduled class ends.
5. **Interactive Monthly Attendance Calendar & CSV Export:**
   - Filter logs by date (`Today`, `All Dates`, `Custom Date`), subject, or student, inspect daily proof photo galleries directly from calendar cells, and export formatted UTF-8 CSV reports.

---

## 6. Software Setup & Installation

### Prerequisites

- Python **3.10+**
- `pip` package manager

### Installation Steps

```bash
# 1. Clone the repository and switch to the v2 branch (if applicable)
git clone <your-repo-url>
cd esp32-attendance-server

# 2. Create and activate a virtual environment
python -m venv .venv
# Windows:
.venv\Scripts\activate
# Linux / macOS:
source .venv/bin/activate

# 3. Install dependencies
pip install -r requirements.txt

# 4. Verify ONNX models exist in models/
# - models/face_detection_yunet_2023mar.onnx
# - models/face_recognition_sface_2021dec.onnx

# 5. Start the Flask server
python app.py
```

Open **`http://localhost:5000`** in your browser.

---

## 7. ESP32-CAM Firmware Flashing Guide

1. Open `esp32_cam_firmware/esp32_cam_firmware.ino` in **Arduino IDE** (with the `esp32` board package installed).
2. Install required library via Library Manager:
   - **`ArduinoJson`** (v7.x)
3. Update network settings at the top of `esp32_cam_firmware.ino`:
   ```cpp
   const char* WIFI_SSID     = "YourWiFiSSID";
   const char* WIFI_PASSWORD = "YourWiFiPassword";
   const char* SERVER_BASE   = "http://<YOUR_LAPTOP_IPV4>:5000";
   ```
4. Select board settings:
   - **Board:** `AI Thinker ESP32-CAM`
   - **Partition Scheme:** `Huge APP (3MB No OTA/1MB SPIFFS)`
5. Disconnect **GPIO 1** from the buzzer, connect **GPIO 0 → GND**, press **RST**, and click **Upload**.
6. After upload completes, disconnect **GPIO 0** from GND, reconnect **GPIO 1** to the buzzer, and press **RST**.

---

## 8. API Reference

| Method                    | Endpoint                                                    | Description                                                                         |
| :------------------------ | :---------------------------------------------------------- | :---------------------------------------------------------------------------------- |
| `GET`                     | `/`                                                         | Renders the CPE-3B Attendance System web dashboard                                  |
| `GET`                     | `/api/dashboard_data`                                       | Fetches students, schedules, attendance logs, active class, and ESP32 status        |
| `POST`                    | `/api/verify_frame`                                         | Verifies webcam (JSON base64) or ESP32-CAM (raw JPEG) frame and logs attendance     |
| `POST`                    | `/api/reset_scanner`                                        | Resets consecutive-frame verification streaks and clears active LCD prompts         |
| `POST`                    | `/api/enroll`                                               | Enrolls a new student, saves 128-D `.npy` embedding & portrait, and queues SD sync  |
| `PUT` / `DELETE`          | `/api/students/<student_id>`                                | Updates or removes a student profile, biometric embedding, and synced SD files      |
| `POST` / `PUT` / `DELETE` | `/api/schedules`                                            | Creates, edits, or deletes weekly class schedules with overlap validation           |
| `DELETE`                  | `/api/logs/<log_id>`                                        | Deletes a single attendance log, its proof photo, and updates daily CSVs            |
| `GET`                     | `/api/export_csv`                                           | Downloads filtered attendance records as a UTF-8 BOM CSV file                       |
| `POST`                    | `/api/esp32/register`                                       | Heartbeat endpoint returning active class status and server RTC timestamp           |
| `GET`                     | `/api/esp32/telemetry`                                      | Lightweight polling endpoint for live web-scanner LCD prompts and scan verdicts     |
| `POST`                    | `/api/esp32/sync_offline`                                   | Reconciles offline buffered JPEG captures against scheduled classes at capture time |
| `GET` / `POST`            | `/api/esp32/sync_tasks`, `/sync_ack`, `/reconcile_manifest` | 1:1 MicroSD file synchronization and manifest reconciliation                        |

---

## 9. LCD & Buzzer Alert Matrix

| Event / State               | 16×2 LCD Row 1         | 16×2 LCD Row 2                                | Buzzer Pattern           |
| :-------------------------- | :--------------------- | :-------------------------------------------- | :----------------------- |
| **Idle (Class Active)**     | `<CODE>: PRESENT/LATE` | `<Day MonDD H:MMAM>`                          | Silent                   |
| **Face Detected (Framing)** | `Scan Face Here`       | `Move Left` / `Move Closer` / `Hold Still...` | Silent                   |
| **On-Time Attendance**      | `PRESENT - <CODE>`     | `<Student Name>`                              | 1 long beep (`160ms`)    |
| **Late Attendance (>15m)**  | `LATE - <CODE>`        | `<Student Name>`                              | 2 medium beeps (`120ms`) |
| **Already Recorded**        | `ALREADY LOGGED`       | `<Student Name>`                              | 2 short beeps (`75ms`)   |
| **Not Enrolled in Class**   | `NOT ENROLLED`         | `<Student Name>`                              | 3 short beeps (`85ms`)   |
| **No Scheduled Class**      | `NO ACTIVE CLASS`      | `<Student Name>`                              | 2 short beeps (`75ms`)   |
| **Unknown / Spoof Face**    | `ACCESS DENIED`        | `Unknown Face` / `Spoof Blocked`              | 3 alert beeps (`100ms`)  |
| **Offline Capture Saved**   | `OFFLINE SAVED`        | `<HH-MM-SSAM/PM>`                             | 1 beep (`130ms`)         |
| **Offline Batch Synced**    | `SYNCED OFFLINE`       | `<N> Attended`                                | 1 beep (`150ms`)         |

---

## 10. Troubleshooting

- **LCD shows white boxes on Row 1:** Verify the 4-channel logic level shifter is powered on both `LV` (`3.3V`) and `HV` (`5V`) with a shared `GND`, and ensure `GPIO 13` (`SDA`) and `GPIO 3` (`SCL`) are firmly seated.
- **ESP32-CAM fails to upload sketch:** Ensure **GPIO 1 (`U0T`)** is disconnected from the buzzer and **GPIO 0** is tied to **GND** before resetting into bootloader mode.
- **Webcam blocked in browser on LAN IP:** Modern browsers require a secure context (`https://` or `http://localhost:5000`) for `getUserMedia`. Open `http://localhost:5000` on the host machine or select **ESP32-CAM** from the camera dropdown.
