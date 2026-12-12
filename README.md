# ESP32 CYD Winamp Bluetooth MP3 Player

| Playlist View | 10-Band Equalizer View |
| :---: | :---: |
| <img width="400" alt="playlist" src="https://github.com/user-attachments/assets/81597e78-d233-4c88-9952-42a1de6ab6cc" /> | <img width="400" alt="equalizer" src="https://github.com/user-attachments/assets/434c3e58-3ef3-444b-bbfc-3db0b7d58726" />
 |

---

A Winamp-inspired standalone MP3 player for the **ESP32 Cheap Yellow Display (CYD)** (`ST7789` / `ST7796`), built with **PlatformIO**, **LVGL**, **Arduino Audio Tools**, and **ESP32-A2DP**.

Streams MP3 files directly from a microSD card to any Bluetooth A2DP speaker or headphones, complete with classic Winamp skinning, volume/balance sliders, a 10-band equalizer, and real-time peak meter.

---

## Features

- **Classic Winamp UI (LVGL):** Custom `.wsz` skin sprite extraction (`extract_winamp_skin.py`), volume & stereo balance sliders, track controls, and toggleable 10-band graphic equalizer (`60 Hz` – `16 kHz`).
- **Bluetooth A2DP Audio Streaming:** Connects automatically to a configured Bluetooth speaker/headset via `/BT.CFG` on the SD card.
- **On-Device DSP:** Real-time volume curve, stereo balance attenuation, and 3-band/10-band EQ processing in the A2DP audio callback.
- **Dual-SPI Bus Architecture:** Display/touch (`HSPI`) and microSD card (`VSPI`) run on independent hardware SPI buses to eliminate bus contention during audio playback.

---

## Hardware & Pinout

Designed for **ESP32-2432S028R** (ST7789 320×240 CYD) and compatible ST7796 variants:

| Peripheral | Bus | Signal | GPIO |
| :--- | :--- | :--- | :--- |
| **TFT Display (ST7789)** | HSPI | CS | `15` |
| | HSPI | DC | `2` |
| | HSPI | RST | `-1` |
| | HSPI | SCLK | `14` |
| | HSPI | MOSI | `13` |
| | HSPI | MISO | `12` |
| **Touch (XPT2046)** | HSPI | TOUCH_CS | `33` |
| **microSD Card** | VSPI | CS | `5` |
| | VSPI | CLK | `18` |
| | VSPI | MOSI (CMD) | `23` |
| | VSPI | MISO (D0) | `19` |
| **Misc** | ADC1 | Battery Sense | `34` |

---

## SD Card Setup

Format a microSD card as **FAT32** and set up the following structure:

1. **`/BT.CFG` (Required):**
   Create a plain text file named `BT.CFG` in the root directory of the SD card containing the exact Bluetooth device name of your speaker or headphones on the **first line without quotes**:
   ```text
   JBL Flip 6
   ```
   *(Do not wrap the name in `"..."` or `'...'`, as the parser reads the first line literally up to the newline.)*

2. **MP3 Files:**
   Place your `.mp3` tracks inside `/music` (or the root folder, depending on your `AudioSourceSDFAT` path configuration).

---

## Customizing the Winamp Skin

You can replace the UI sprites using any classic Winamp 2.x `.wsz` skin file:

```bash
python3 extract_winamp_skin.py your-skin.wsz
```

This regenerates `src/winamp_sprites.h` with updated LVGL C-array bitmaps.

---

## Building & Flashing (PlatformIO CLI)

1. Clone the repository:
   ```bash
   git clone https://github.com/pbozin/ESP32-WINAMP.git
   cd ESP32-WINAMP
   ```
2. Build and upload firmware via USB:
   ```bash
   pio run -e CYD_ST7789 -t upload
   ```
3. Monitor serial debug output (`115200` baud):
   ```bash
   pio device monitor -b 115200
   ```

### ⚡ One-Click Browser Installer
**[Launch ESP32 Winamp Web Flasher](https://pbozin.github.io/ESP32-WINAMP/docs/)** *(Requires Chrome, Edge, or Opera)* 

---

## Libraries Used

- [LVGL](https://github.com/lvgl/lvgl) — Embedded graphics & UI widgets
- [TFT_eSPI](https://github.com/bodmer/TFT_eSPI) — High-speed ST7789/ST7796 SPI display & touch driver
- [arduino-audio-tools](https://github.com/pschatzmann/arduino-audio-tools.git) — MP3 decoding (`MP3DecoderHelix`) and SD audio streaming
- [ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP.git) — Bluetooth Classic A2DP source streaming
- [arduino-libhelix](https://github.com/pschatzmann/arduino-libhelix.git) — A lightweight, fixed-point audio decoder library
- [SdFat](https://github.com/greiman/SdFat) — Fast SPI microSD filesystem access

---

## License

Code in this repository is released under the MIT License. Classic Winamp `.wsz` skin artwork belongs to its respective copyright holders.

