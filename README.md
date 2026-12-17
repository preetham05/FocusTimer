# Focus Cube ("Wuerfel")

A Zephyr RTOS-based desktop focus timer cube powered by an ESP32-S3 (with ESP32-C3 overlay support), an MPU-6050 6-axis IMU, and a 1.54" e-paper display, housed in a custom 3D-printable enclosure.

Rotate the cube to start a focus session, or use the physical pushbutton. When idle, the e-paper display shows animated companion eyes and enters a low-power sleep screen after 5 minutes of inactivity.

## Features

- **Gesture-controlled timer** via MPU-6050 gyroscope:
  - 90° rotation → **15-minute** focus timer
  - 180° rotation → **30-minute** focus timer
- **Pushbutton control**: start a 15-minute timer or reset/stop the active timer
- **1.54" E-Paper display (SSD1681, 200×200)** with partial refresh:
  - Animated blinking eyes in idle mode
  - Framed countdown screen with progress bar during focus sessions
  - Static "Zzz" sleep screen after 5 minutes of no movement
- **3D-printable enclosure** designed in OpenSCAD (`case/focus_cube_case.scad`) with print-ready STL files

## Hardware

- **MCU**: ESP32-S3-DevKitC-1 (`esp32s3_devkitc/esp32s3/procpu`) — also includes an overlay for ESP32-C3 SuperMini (`esp32c3_devkitm`)
- **IMU**: GY-521 MPU-6050 (`I2C0`: `SDA=GPIO8`, `SCL=GPIO9`, `0x68` on ESP32-S3)
- **Display**: WeAct Studio 1.54" 200×200 E-Paper (`SSD1681` on `SPI2`: `CS=GPIO10`, `MOSI=GPIO11`, `SCLK=GPIO12`, `DC=GPIO14`, `RES=GPIO15`, `BUSY=GPIO16`)
- **Buttons**: 2× R13-507 16mm momentary pushbuttons (`GPIO4`, `GPIO5`)
- **Status LED**: `GPIO2`

## Project Structure

```text
.
├── boards/
│   ├── esp32s3_devkitc_procpu.overlay   # ESP32-S3 pinout & peripherals
│   └── esp32c3_devkitm.overlay          # ESP32-C3 SuperMini pinout
├── case/
│   ├── focus_cube_case.scad             # Parametric OpenSCAD enclosure
│   ├── Enclosure_PrintReady.stl         # Main cube shell STL
│   └── BackPlate_PrintReady.stl         # Bottom base lid STL
├── src/
│   ├── main.c                           # IMU gesture detection & timer logic
│   └── epaper/
│       ├── epaper_display.c             # SSD1681 display thread & UI
│       └── epaper_display.h
├── CMakeLists.txt
└── prj.conf
```

## Building & Flashing (Zephyr)

Run from your Zephyr workspace (with `west` initialized):

```bash
# Build for ESP32-S3-DevKitC
west build -b esp32s3_devkitc/esp32s3/procpu blinky

# Flash
west flash
```

For ESP32-C3 SuperMini:

```bash
west build -b esp32c3_devkitm blinky
west flash
```

## 3D-Printable Case

Open `case/focus_cube_case.scad` in OpenSCAD to customize dimensions, or slice the pre-exported STLs directly:

- `case/Enclosure_PrintReady.stl`
- `case/BackPlate_PrintReady.stl`
