# My Hero — ESP32 SOS Enclosure Kit

Client handoff package for the wall-mounted SOS / service-access prototype.

The device lets someone trigger a remote SOS alert (lights + siren + cloud webhook), shows Wi‑Fi status on a dedicated LED, and unlocks a service latch via RFID for maintenance access.

## What’s in this folder

| File | Purpose |
|---|---|
| `ESPSOSPROD_route_optimized_pins.ino` | Production Arduino firmware (route-optimized pin map for JST harnesses) |
| `sos_project_bom.csv` | Bill of materials with `present` / `pending` / `planned` / `redundant` status |
| `sos esp schematic_revised.kicad_sch` | KiCad schematic (open in KiCad 8+) |

## Features

- **SOS button** — toggles local alert (NeoPixel strip + I2S siren) and posts to the SOS API
- **Status LED** — boot → pins OK → Wi‑Fi ready (red → amber → green)
- **Wi‑Fi setup portal** — captive portal on first boot / button-hold; credentials stored on device
- **Heartbeat** — periodic status POST while online
- **RFID unlock** — authorized RC522 tag pulses the solenoid for service access
- **Diagnose page** — `http://192.168.4.1:8080/` on the setup AP, or `http://<device-ip>:8080/` / `http://myhero-kiosk-01.local:8080/` on LAN

## Pin map (this firmware)

| Function | GPIO |
|---|---|
| SOS button | 32 |
| SOS NeoPixel data (8 LEDs) | 4 |
| Status NeoPixel data | 14 |
| Solenoid MOSFET gate | 33 |
| MAX98357 BCLK / LRC / DIN | 26 / 25 / 27 |
| RC522 SS / SCK / MOSI / MISO / RST | 5 / 18 / 23 / 19 / 17 |
| RC522 IRQ (optional) | 16 |
| Fuel gauge I2C SDA / SCL (when fitted) | 21 / 22 |

## Hardware notes

- **MAX98357:** 5 V on `VIN`, shared GND with ESP32. Tie **`SD` → VIN** (or 3.3 V) and **`GAIN` → GND**. Speaker only between `SPK+` / `SPK-` (do not ground either side).
- **NeoPixels:** 5 V supply + shared GND. Planned: 330 Ω series on data near first LED, 470–1000 µF bulk cap at the strip.
- **Solenoid:** 5 V via XY-MOS (or similar) low-side switch + Schottky flyback diode. Discrete gate pulldown is **redundant** on the XY-MOS module.
- **Power:** TP4056 charges a **1S** pack only. Battery operation still needs a **5 V boost** (or run from the 5 V wall brick). See BOM notes.

Full part list and sourcing: [`sos_project_bom.csv`](sos_project_bom.csv).

## Firmware setup

### Arduino IDE / libs

Board: **ESP32 Dev Module** (or matching 30-pin DevKit).

Libraries used by the sketch:

- WiFiManager
- Adafruit NeoPixel
- MFRC522
- SparkFun MAX1704x Fuel Gauge
- ESP8266Audio (`AudioFileSourcePROGMEM`, `AudioGeneratorWAV`, `AudioOutputI2S`)

### Flash & first boot

1. Open `ESPSOSPROD_route_optimized_pins.ino` and flash.
2. **First power-on** (no saved Wi‑Fi): join `myhero-kiosk-01`, open `http://192.168.4.1`, enter 2.4 GHz Wi‑Fi + API fields, save.
3. Hold the SOS button for **3 seconds at power-on** to force the portal and clear Wi‑Fi credentials.
4. Status LED turns **green** when the device has a usable IP.

Diagnose / mDNS: `http://myhero-kiosk-01.local:8080/` when on the same LAN.

### Security note before sharing / deploying

The sketch ships with **default webhook URLs, kit ID, and kit secret** baked in as compile-time defaults (overridable in the portal / Preferences).

Before production or a wider share:

1. Rotate the kit secret on the backend.
2. Enter the new values in the captive portal (or change the defaults in the sketch and reflash).
3. Do not commit live Wi‑Fi passwords into git.

## Schematic

Open `sos esp schematic_revised.kicad_sch` in **KiCad**. Treat the BOM `status` column as the build source of truth for what is actually on the current prototype vs planned.

## BOM status legend

| Status | Meaning |
|---|---|
| `present` | On the current build |
| `pending` | Needed soon (e.g. 5 V boost for battery) |
| `planned` | Recommended next (fuel gauge, NeoPixel R/C) |
| `redundant` | Not needed with the chosen module (e.g. MOSFET gate pulldown) |

## Suggested git init

```bash
cd my-hero
git init
git add README.md ESPSOSPROD_route_optimized_pins.ino sos_project_bom.csv "sos esp schematic_revised.kicad_sch"
git commit -m "Initial client handoff: firmware, BOM, and schematic"
```

Optional `.gitignore` starters: `*.fcstd1`, KiCad backups (`*-backups/`, `*.kicad_sch-bak`), OS junk (`.DS_Store`).
