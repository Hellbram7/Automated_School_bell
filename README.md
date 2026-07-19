# 🔔 Automatic School Bell

![Platform](https://img.shields.io/badge/platform-ESP32-000000?logo=espressif&logoColor=white)
![Firmware](https://img.shields.io/badge/firmware-Arduino%20C%2B%2B-00979D?logo=arduino&logoColor=white)
![UI](https://img.shields.io/badge/UI-HTML%20%C2%B7%20CSS%20%C2%B7%20JS-e34f26?logo=html5&logoColor=white)
![Preview](https://img.shields.io/badge/local%20preview-Python%203-3776AB?logo=python&logoColor=white)

A self-contained, network-connected **automatic school bell** built on the ESP32. It rings scheduled bells by playing MP3 tracks over a PA system at the exact times in your daily timetable — and everything is managed from a polished, mobile-friendly **web dashboard served by the device itself** (no app, no cloud).

The ESP32 keeps accurate time with a battery-backed real-time clock, stores bell sounds and schedules on a MicroSD card, and runs its own Wi-Fi access point for first-time setup.

---

## Table of contents

- [Features](#features)
- [Hardware](#hardware)
- [How it works](#how-it-works)
- [Getting started (flashing the firmware)](#getting-started-flashing-the-firmware)
- [Local preview & development (mock server)](#local-preview--development-mock-server)
- [Testing locally](#testing-locally)
- [Web dashboard](#web-dashboard)
- [HTTP API reference](#http-api-reference)
- [Project structure](#project-structure)
- [Security notes](#security-notes)
- [Contributing](#contributing)
- [License](#license)

---

## Features

- 🕒 **Accurate scheduled bells** — up to 30 events per profile, each mapped to an MP3 and a friendly label (e.g. "Prayer Bell", "Period 1", "Dismissal").
- 🗂️ **Multiple timetables** — switch between **Summer**, **Winter** and **Exam** profiles.
- 📅 **Holiday calendar** — mark days off on a calendar; the bell engine automatically skips them (stored compactly as a 32-bit-per-month bitmask).
- 🎵 **Over-the-air audio** — upload, list, delete and instantly test MP3 tracks from the browser (up to 3 MB each).
- 🌗 **Light & dark dashboard** — theme follows your OS, is remembered across visits, and is fully mobile-friendly.
- 📶 **Wi-Fi indicator & settings** — a header icon shows live connection status and opens a panel to view or change the network.
- 🔇 **Global mute** — a stateful control and a hardware mute line to force silence.
- ⏰ **Self-correcting clock** — a DS3231 RTC keeps time through power loss; when online it re-syncs from NTP every 24 h.
- 💡 **At-a-glance status LED** — an RGB LED signals booting, connecting, AP mode, normal, pre-bell, emergency and holiday states.
- 🧵 **Robust by design** — dual-core FreeRTOS tasks with mutex-guarded SD/RAM access keep audio, timing and the web server responsive.

---

## Hardware

| Component | Notes |
|---|---|
| **ESP32 board** | Default pin map targets the **ESP32-S3**; adjust the `#define`s at the top of the sketch for other variants. |
| **DS3231 RTC** | I²C real-time clock with coin-cell backup. |
| **MicroSD card + module** | FAT32, SPI. Holds MP3 tracks and schedule files. |
| **I²S audio amplifier/DAC** | e.g. **MAX98357A**, feeding the PA system. |
| **RGB LED (common anode)** | Status indicator, PWM-driven. |
| **Mute control + PA switch** | Digital lines to gate the amplifier / PA. |

### Default pin mapping

| Function | Pin | | Function | Pin |
|---|---|---|---|---|
| I²S BCLK | `17` | | SD CS | `10` |
| I²S LRCLK | `18` | | Mute control | `5` |
| I²S DOUT | `21` | | PA switch | `4` |
| I²C SDA | `8` | | LED R / G / B | `38` / `39` / `40` |
| I²C SCL | `9` | | | |

> All pins are `#define`d at the top of [`AutomaticSchoolBell.ino`](AutomaticSchoolBell.ino) — change them to match your wiring.

---

## How it works

- The **web UI is embedded in the firmware** as two HTML pages (`DASHBOARD_HTML` and the Wi-Fi setup `PORTAL_HTML`) and served straight from flash — no filesystem or internet needed for the page itself.
- `GET /` serves the **dashboard** when the device is connected to Wi-Fi, or the **setup portal** when it isn't.
- The browser polls a small set of JSON endpoints (`/time`, `/api/get-schedule`, `/api/bell-status`, `/api/wifi-status`, …) to stay live.
- Bell timing, audio playback and the status LED run on separate FreeRTOS tasks; shared SD/RAM state is protected by mutexes.

---

## Getting started (flashing the firmware)

### 1. Prerequisites

- **[Arduino IDE](https://www.arduino.cc/en/software)** (or `arduino-cli`)
- **ESP32 board support** — install *"esp32" by Espressif Systems* via the Boards Manager (**core v3.x recommended**; the code includes v2/v3 compatibility shims).
- **Libraries** (Library Manager unless noted):
  - `ESP Async WebServer` **+** `AsyncTCP`
  - `RTClib` (Adafruit)
  - `ESP32-audioI2S` (by *schreibfaul1*) — provides `Audio.h`
  - `WiFi`, `SD`, `Wire`, `Preferences`, `ESPmDNS`, `DNSServer` ship with the ESP32 core.

### 2. Prepare the SD card

- Format as **FAT32**.
- Copy your `.mp3` bell tracks to the **root** directory (keep filenames ≤ 31 characters). You can also upload tracks later from the dashboard.

### 3. Configure & flash

1. Open [`AutomaticSchoolBell.ino`](AutomaticSchoolBell.ino) in the Arduino IDE.
2. **Change the defaults** near the top of the file before deploying:
   ```cpp
   #define AP_SSID   "ASBell_Setup"          // setup hotspot name
   #define AP_PASS   "AdminBell2026"         // setup hotspot password
   #define ADMIN_KEY "ChangeMe_SetAStrongKey" // required for all write actions — CHANGE THIS
   ```
   The NTP timezone is set to **IST (UTC+5:30)** in `syncNTPtoRTC()` — adjust the offset for your region.
3. Select your ESP32 board and port, then **Upload**.

### 4. First-time setup

1. On first boot (no Wi-Fi saved) the device starts a hotspot: **`ASBell_Setup`**.
2. Connect to it and open any page — the **setup portal** appears.
3. Enter your Wi-Fi SSID, password, and the admin key, then submit. The device saves the credentials and reboots.
4. Once online, browse to **`http://schoolbell.local`** (mDNS) or the device's IP to reach the full dashboard.

---

## Local preview & development (mock server)

You don't need an ESP32 to work on the UI. [`mock_server.py`](mock_server.py) is a **zero-dependency, standard-library-only** preview harness that:

1. Extracts the **real** embedded HTML directly from `AutomaticSchoolBell.ino` (so the preview never drifts from the firmware), and
2. Stubs every REST endpoint the dashboard calls, using in-memory demo data.

> ℹ️ The mock is a **development aid only** — it is not part of the firmware and never runs on the device. Data is in-memory and resets on restart; no audio is actually played.

### Run it

```bash
# From the repository root (needs Python 3, which ships with macOS/Linux):
python3 mock_server.py
```

Then open **http://localhost:8080**.

```
============================================================
 Automatic School Bell — LOCAL UI PREVIEW (mock backend)
============================================================
  Dashboard : http://localhost:8080
  Admin key : ChangeMe_SetAStrongKey
```

| URL | Shows |
|---|---|
| <http://localhost:8080/> | Main dashboard |
| <http://localhost:8080/portal> | Wi-Fi setup portal (only served by `/` on real hardware when offline) |

---

## Testing locally

With the mock server running, you can exercise the whole UI in a browser:

### Manual checks

- **Theme** — toggle light/dark with the top-bar button; reload to confirm it's remembered.
- **Schedule** — switch Summer/Winter/Exam profiles; add and delete bells; watch the next-bell countdown.
- **Audio library** — the **Upload** flow works (the mock registers the file); "Play" and "Delete" update the list.
- **Mute** — the button flips between **Mute**/**Unmute** with its own icon and colour.
- **Holidays** — open the calendar modal and toggle days.

### Simulate a Wi-Fi disconnect

The dashboard only exists when the device is connected, so the mock starts "connected". To preview the **disconnected** header icon (red, crossed-out), flip the preview-only helper and watch the icon update within ~4 s:

```bash
curl http://localhost:8080/api/_mock/toggle-wifi   # run again to reconnect
```

*(This endpoint exists only in the mock, never in the firmware.)*

### Quick API smoke test

```bash
curl -s http://localhost:8080/time
curl -s http://localhost:8080/api/get-schedule
curl -s http://localhost:8080/api/wifi-status

# Write actions require the admin key (401 without it):
curl -s -o /dev/null -w "%{http_code}\n" -X POST \
  "http://localhost:8080/api/add-bell?hour=9&minute=15&file=chime.mp3&label=Recess&key=ChangeMe_SetAStrongKey"
```

> ⚠️ **Not a substitute for on-device testing.** The mock validates HTML/CSS/JS and endpoint wiring only. The `%`-based `htmlProcessor` template rendering, real audio playback, RTC/NTP behaviour and `WiFi.SSID()`/`WiFi.RSSI()` values must still be verified on physical hardware.

---

## Web dashboard

- **Live status header** — animated bell icon (swings while ringing), a ticking clock/date synced from the RTC, a Wi-Fi status button, and a live countdown to the next bell.
- **Profile & controls** — Summer/Winter/Exam switcher, global mute, holiday calendar, and an output-volume slider.
- **Schedule** — auto-sorted, chronological list of bells; each shows a label, time and target track, with a delete action and an icon inferred from its name. Add new bells with a name + time picker + track selector.
- **Audio library** — every MP3 on the card with per-track **Play** (test over the PA) and **Delete**, plus an SD storage gauge.
- **Upload** — drag-and-drop or browse to add an MP3 (≤ 3 MB), streamed in chunks so large files don't exhaust RAM.
- **Wi-Fi settings** — view connection status (SSID / IP / signal) and change the network.

---

## HTTP API reference

Write endpoints require `?key=<ADMIN_KEY>`.

| Method | Endpoint | Purpose |
|---|---|---|
| `GET` | `/` | Dashboard (connected) or setup portal (offline) |
| `GET` | `/time` | Current RTC time as JSON |
| `GET` | `/get-volume` | Current volume (plain text) |
| `GET` | `/api/set-volume?val=` | Set output volume (0–100) |
| `POST` | `/api/toggle-mute` | Toggle global mute |
| `GET` | `/api/bell-status` | `{ playing, preBell, muted }` |
| `GET` | `/api/wifi-status` | `{ connected, ssid, ip, rssi }` |
| `GET` | `/api/list-files` | MP3 files on the SD card |
| `POST` | `/api/play-file?file=` | Play a track over the PA |
| `POST` | `/api/delete-file?file=` | Delete a track |
| `GET` | `/api/storage-info` | `{ total, used }` bytes |
| `GET` | `/api/get-schedule` | Active profile + events |
| `POST` | `/api/change-profile?name=` | Switch profile (`Summer`/`Winter`/`Exam`) |
| `POST` | `/api/add-bell?hour=&minute=&file=&label=` | Add a bell |
| `POST` | `/api/delete-bell?index=` | Remove a bell |
| `GET` | `/api/get-holidays?month=` | Holiday bitmask for a month |
| `POST` | `/api/save-holidays?mask=&month=&year=` | Save holiday bitmask |
| `POST` | `/upload` | Multipart MP3 upload (≤ 3 MB) |
| `POST` | `/save-wifi` | Save Wi-Fi credentials (body: `ssid`, `pass`) and reboot |

---

## Project structure

```
Automated_School_bell/
├── AutomaticSchoolBell.ino   # ESP32 firmware (logic + embedded web UI)
├── mock_server.py            # Local UI preview harness (dev only, no hardware)
└── README.md
```

---

## Security notes

- All state-changing endpoints are gated behind `ADMIN_KEY` — **change it from the default before deploying.**
- Also change the default AP SSID/password.
- The device is intended for a trusted LAN; it does not implement TLS.

---

## Contributing

Issues and pull requests are welcome. When contributing UI changes, please preview them with the [mock server](#local-preview--development-mock-server) and note whether you were able to verify on physical hardware.

---

## License

No license file is currently included in this repository. If you intend this to be open source, consider adding one (e.g. [MIT](https://choosealicense.com/licenses/mit/)) to make usage rights explicit.
