<img width="2688" height="1512" alt="Gemini_Generated_Image_10dd84d37c6dab9a" src="https://github.com/user-attachments/assets/c15bd3bc-69af-46a6-9b81-69ed75b7f2c5" />

# Watcher DAP

A standalone Digital Audio Player (DAP) firmware for the **Seeed Studio SenseCAP Watcher** (ESP32-S3, 32 MB QIO Flash, 8 MB Octal PSRAM) built on ESP-IDF v5.2+ / v6.0+ and LVGL v9.

The firmware turns the SenseCAP Watcher into a dedicated circular-screen music player with hardware-accelerated MP3/WAV playback, a real-time 5-band biquad equalizer + Bass Boost DSP, tactile rotary encoder navigation, and battery-aware power management — while keeping the Himax AI chip (`EXP_Himax_EN` LOW, `GPIO21` unasserted) and ES7243E microphone ADC completely disabled.

---
<img width="899" height="1599" alt="WhatsApp Image 2026-12-30 at 10 06 09" src="https://github.com/user-attachments/assets/b73f2029-8788-492f-a10c-ebe1bd591433" />

## Features

- **Audio Playback Engine (Core 1)**
  - 16-bit PCM `.wav` and `.mp3` (`espressif/esp_audio_codec`) playback from FAT32 MicroSD (`/sdcard/music`, recursive up to 4 levels deep).
  - 128 KB PSRAM stream ring buffer decoupling SD card SPI reads (Core 0) from audio decoding and I2S DMA output (Core 1).
  - ES8311 DAC over I2S0 (`MCLK=10, BCLK=11, WS=12, DOUT=16`) with automatic Class-D speaker PA gating (`EXP_PA_EN` / PCA9535 `P14` HIGH only while actively playing, pulled LOW when paused/stopped to eliminate speaker hiss and save battery).
  - ID3v2 metadata (`TIT2` title, `TPE1` artist) parsing with clean filename fallback.
  - Real-time **5-Band Peaking Biquad EQ** (`60 Hz`, `230 Hz`, `910 Hz`, `4 kHz`, `14 kHz`, `±12 dB`) + **Bass Boost** low-shelf (`100 Hz`, `+6 dB`), with 5 presets (`Flat`, `Acoustic`, `Rock`, `Jazz`, `Pop`) + `Custom`.
- **4-Screen Circular LVGL UI (Core 0, 412×412)**
  - SPD2010 QSPI display + SPD2010 capacitive touch with double PSRAM draw buffers.
  - Now Playing, Music Library, Volume & Quick Controls, and Equalizer & Sound Presets screens designed for the round bezel.
- **Power & Status Management**
  - Immediate battery power latch (`EXP_POWER_ON/OFF` / PCA9535 `P12` HIGH on boot) so the device stays powered when unplugged.
  - Gated battery ADC sampling on `GPIO3` (`EXP_BAT_ADC_EN` / `P17` enabled only during reads every 15s).
  - WS2813-Mini RGB LED status indicator (`GPIO40`).
  - Global **3-second long press** on the encoder button from any screen for clean shutdown.

---

## Hardware Pinout

| Subsystem | Interface / Pin | Notes |
|---|---|---|
| **I2C0 (General)** | `SDA=GPIO47`, `SCL=GPIO48` (400 kHz) | PCA9535 (`0x21`), ES8311 (`0x18`) |
| **PCA9535 IO Expander** | `0x21` on I2C0 | `P03`=Encoder Btn, `P04`=SD_DET (active LOW), `P05`=Touch INT, `P10`=SD_EN, `P11`=LCD_EN, `P12`=POWER_ON/OFF, `P13`=Himax_EN (**forced LOW**), `P14`=PA_EN, `P17`=BAT_ADC_EN |
| **MicroSD Card** | `SPI2`: `SCK=4`, `MOSI=5`, `MISO=6`, `CS=46` | Powered via `EXP_SD_EN` (`P10`), FAT32 mounted at `/sdcard` |
| **Audio DAC (ES8311)** | `I2S0` TX-only: `MCLK=10`, `BCLK=11`, `WS=12`, `DOUT=16` | I2C0 `0x18` (8-bit `0x30`); ES7243E (`0x14`) & `GPIO15` DIN unused |
| **Display (SPD2010)** | `SPI3` QSPI: `SCK=7`, `CS=45`, `IO0=9`, `IO1=1`, `IO2=14`, `IO3=13` | 412×412 RGB565, PWM backlight on `GPIO8`, powered via `P11` |
| **Touch (SPD2010)** | `I2C1`: `SDA=39`, `SCL=38` (400 kHz) | Address `0x53`, interrupt on `P05` |
| **Rotary Encoder K1** | `A=GPIO41`, `B=GPIO42`, `BTN=PCA9535 P03` | Quadrature ISR + debounced short/double/3s-long press |
| **Battery Monitor** | `GPIO3` (`ADC1_CH2`) | Divider gated by `EXP_BAT_ADC_EN` (`P17`) |
| **RGB Status LED** | `GPIO40` (RMT) | WS2813-Mini |
| **Himax AI Chip** | **Disabled** | `EXP_Himax_EN` (`P13`) driven LOW; `GPIO21` & `UART1` untouched |

---

## Preparing Music (MicroSD or Wi-Fi Upload to Internal Flash)

### Option A: Wi-Fi Upload to Internal 16 MB Flash (No SD Card Needed)
When booted without a MicroSD card, Watcher DAP automatically mounts a **16 MB internal FAT flash partition** (`/flash/music`) and starts a Wi-Fi Access Point:

1. Connect your phone or laptop to Wi-Fi network **`Watcher-DAP`** (password: **`watcherdap`**).
2. Open **`http://192.168.4.1`** in your browser.
3. Drag and drop `.mp3` or 16-bit PCM `.wav` files to upload them directly to the board.
4. Uploaded tracks immediately appear in the Music Library and start playing automatically if playback is idle. You can also play, pause, skip, or delete tracks from the web UI.
5. Toggle Wi-Fi Upload **ON / OFF** anytime from **Screen 3 (Volume & Quick Controls)** via the Wi-Fi icon to save battery when finished.

> If a MicroSD card is inserted, Wi-Fi uploads save directly to `/sdcard/music` instead of `/flash/music`.

### Option B: MicroSD Card
1. Format a MicroSD card as **FAT32**.
2. Create a top-level folder named `music` (mounted as `/sdcard/music`).
3. Copy `.mp3` and/or 16-bit PCM `.wav` files into `/music` (subfolders up to 4 levels deep are supported; hidden dotfiles such as macOS `._*.mp3` are automatically ignored).
4. Insert the card into the SenseCAP Watcher and power on or reset the device. On boot, the firmware scans `/sdcard/music`, prints the playlist to UART0, and auto-plays the first track at **50% volume**.

---

## Building & Flashing

### Prerequisites
- **ESP-IDF v5.2+** (tested on ESP-IDF v6.0.3) targeting `esp32s3`.
- USB-C cable connected to the SenseCAP Watcher.

### Build
```bash
# Source your ESP-IDF environment
source ~/esp/esp-idf/export.sh

# Build firmware (target esp32s3 and 4 MB app partition are configured in sdkconfig.defaults)
idf.py build
```

> **macOS note:** If Miniconda or another Python precedes Homebrew Python in `PATH`, prepend `/opt/homebrew/bin` before sourcing `export.sh`:
> ```bash
> export PATH="/opt/homebrew/bin:$PATH"
> source ~/esp/esp-idf/export.sh
> ```

### Flash & Monitor
The SenseCAP Watcher exposes **two** CH342 USB-to-UART serial ports on macOS/Linux (one for the Himax chip and one for the ESP32-S3 — typically the higher-numbered port, e.g. `/dev/cu.wchusbserial...03`):

```bash
# List serial ports
ls /dev/cu.wchusbserial*

# Flash and open UART0 serial monitor (115200 baud)
idf.py -p /dev/cu.wchusbserial58910170303 flash monitor
```

Press `Ctrl+]` to exit the serial monitor.

---

## User Guide

### Screen Navigation Overview
You can switch between the 4 circular screens using **touch swipes** or by **double-pressing the rotary encoder** (cycles `Now Playing → Library → Volume → Equalizer → Now Playing`).

---

### Screen 1: Now Playing (Main)
- **Display**:
  - Outer circular progress arc showing track position (`0–100%`) with elapsed and total `MM:SS` timestamps.
  - Top `VOL: XX%` badge and battery percentage indicator.
  - Center disc icon, scrolling track title, artist, and codec/bitrate readout (e.g., `MP3 · 320 kbps` or `WAV · 44.1 kHz 16-bit`).
  - Bottom control bar: **Shuffle**, **Prev**, **Play/Pause**, **Next**, **Repeat** (`Off → All → One`).
- **Touch Controls**:
  - **Drag outer arc**: Scrub/seek to any position in the current track.
  - **Tap center disc** (or Play/Pause button): Toggle Play / Pause.
  - **Swipe Left**: Next track.
  - **Swipe Right**: Previous track.
  - **Swipe Up**: Open **Music Library** (Screen 2).
- **Encoder Controls**:
  - **Rotate CW / CCW**: Adjust volume (`±5%`) and open a transient Volume overlay (auto-returns to Now Playing after 2.5 seconds).
  - **Short Press**: Play / Pause.
  - **Double Press**: Cycle to next screen.

---

### Screen 2: Music Library (Playlist)
- **Display**:
  - Header showing `MUSIC LIBRARY (N Tracks)` and an `A-Z` / `Z-A` sort toggle button.
  - Vertical scrollable track list with highlighted selection bar and a green audio icon on the currently playing track.
- **Touch Controls**:
  - **Swipe Up / Down**: Scroll through tracks.
  - **Tap a track**: Start playing immediately.
  - **Tap `A-Z` / `Z-A`**: Toggle alphabetical sort order.
  - **Swipe Right**: Return to **Now Playing**.
- **Encoder Controls**:
  - **Rotate CW / CCW**: Move selection highlight down / up.
  - **Short Press**: Play the highlighted track.
  - **Double Press**: Cycle to next screen.

---

### Screen 3: Volume & Quick Controls
- **Display**:
  - Radial tick-mark volume gauge (`0–100%`) with large numeric readout and speaker/mute icon.
  - Quick toggle row: **Mute**, **Shuffle**, **Repeat**, and **EQ** shortcut (opens Screen 4).
  - Speaker status pill: `INTERNAL SPEAKER (8 ohm 1W)`.
- **Touch Controls**:
  - **Drag volume arc**: Set volume directly (`0–100%`).
  - **Tap quick buttons**: Toggle Mute, Shuffle, Repeat, or jump to Equalizer.
  - **Swipe Right**: Return to **Now Playing**.
  - **Swipe Left**: Open **Equalizer** (Screen 4).
- **Encoder Controls**:
  - **Rotate CW / CCW**: Adjust volume (`±5%`).
  - **Short Press**: Mute / Unmute.
  - **Double Press**: Cycle to next screen.

---

### Screen 4: Equalizer & Sound Presets
- **Display**:
  - Top header displaying the active preset (`EQ: FLAT`, `ACOUSTIC`, `ROCK`, `JAZZ`, `POP`, or `CUSTOM`).
  - Five vertical sliders (`60 Hz`, `230 Hz`, `910 Hz`, `4 kHz`, `14 kHz`) spanning `-12 dB` to `+12 dB` with live dB readouts.
  - Bottom `< BASS BOOST: ON/OFF >` toggle and `NEXT PRESET` button.
- **Touch Controls**:
  - **Drag any slider**: Adjust band gain (switches preset label to `CUSTOM`).
  - **Tap `< BASS BOOST >`**: Toggle the 100 Hz low-shelf bass boost.
  - **Tap `NEXT PRESET`**: Cycle through `Flat → Acoustic → Rock → Jazz → Pop`.
  - **Swipe Right**: Return to **Volume** (Screen 3).
- **Encoder Controls**:
  - **Rotate CW / CCW**: Cycle EQ presets.
  - **Short Press**: Toggle Bass Boost ON / OFF.
  - **Double Press**: Cycle to next screen.

---

### RGB LED Status Indicator (`GPIO40`)

| Color | Meaning |
|---|---|
| **Green** | Actively playing audio |
| **Amber** | Paused or stopped |
| **Red** | Low battery (`≤ 15%`, overrides playback color) |

---

### Global Power-Off & Power-On (Safety Rule)
- **Power Off — Hold the rotary encoder button for 3 seconds** from **any screen**:
  1. Stops playback and pulls Class-D speaker PA (`EXP_PA_EN`, `P14`) LOW.
  2. Turns off the LCD backlight (`GPIO8`) and RGB LED (`GPIO40`).
  3. Pulls `EXP_POWER_ON/OFF` (`P12`) LOW to cut battery power (enters low-power standby if USB-C is plugged in).
- **Power On — Hold the same rotary encoder button for 3 seconds** to turn the device back on (works both from battery power-off and from USB-C standby).

---

## Project Layout

```text
watcher-dap/
├── CMakeLists.txt                  # Top-level ESP-IDF project
├── partitions.csv                  # Custom 32 MB flash partition table (4 MB factory app)
├── sdkconfig.defaults              # ESP32-S3, 32 MB QIO flash, 8 MB Octal PSRAM, LVGL v9 config
├── main/
│   ├── CMakeLists.txt
│   └── main.c                      # Boot sequence, /sdcard/music scanner, auto-play & telemetry
└── components/
    ├── watcher_bsp/                # I2C0, PCA9535, SD SPI2, SPD2010 LCD/Touch, Encoder, ADC, RGB LED
    ├── audio_player/               # ES8311 I2S0 driver, Core 1 player, PSRAM ringbuf, 5-band EQ DSP
    └── watcher_ui/                 # 4-screen circular LVGL v9 UI & encoder/gesture router
```
