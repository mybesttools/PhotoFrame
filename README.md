# Digital Photo Frame – ePaper 7-color

Battery-powered digital photo frame using a Waveshare 7-color ACeP ePaper
display and an Unexpected Maker FeatherS2.  Changes picture once per hour,
draws no current between updates, and lasts several months on a single charge.

![Photo frame](Pictureframe.png)

**Improved fork** of [MakeMagazinDE/Bilderrahmen-mit-ePaper](https://github.com/MakeMagazinDE/Bilderrahmen-mit-ePaper)
(Florian Sommer, *Digitaler Bilderrahmen mit ePaper*, Make 2/2022).

Key improvements over the original:

| Feature | Original | This repo |
|---|---|---|
| Image conversion | PC/Raspberry Pi Python script required | **On-device** – drop JPEGs on the SD card and the firmware converts them automatically |
| Palette calibration file | Must download `eink-7color.png` separately | Not needed |
| Image count tracking | `anzahl.txt` on the SD card | Dynamic filesystem scan |
| Image formats | JPEG only | **JPEG and PNG** |
| Resize / crop | ImageMagick on host | Nearest-neighbor + center-crop on device |
| Color enhancement | Host-side only | **Auto-levels + saturation boost** on device |
| Battery awareness | None | Skips update when ambient light is below threshold (dark room / night) |
| Random seed | Reseeded each boot (less variety) | Persists in RTC memory across deep sleeps |

---

## How it works

### Firmware boot sequence (`src/main.cpp`)

1. **Darkness check** – reads the ambient light sensor; if the room is dark the
   device skips the picture update and goes straight back to deep sleep.
2. **SD init** – mounts the FAT32 card.
3. **Image selection** – scans `/dithered/` for ready-to-display 4-bpp BMPs,
   picks one at random using an RTC-persisted seed (so the sequence differs
   every wake-up without needing WiFi/Bluetooth entropy).
4. **Render** – loads the selected BMP into PSRAM and pushes it to the
   Waveshare 7-color ACeP display via GxEPD2.
5. **On-device conversion** (`src/converter.cpp`) – after the display has
   refreshed, scans `/raw/` for any JPEG or PNG files that don't yet have a
   matching BMP in `/dithered/` and converts up to 5 per boot:
   - Decode JPEG (hardware-scaled) or PNG (streaming row-by-row)
   - Nearest-neighbor resize + center-crop to 600 × 448
   - Per-channel auto-levels (histogram stretch)
   - Saturation × 2 + brightness × 1.2
   - Floyd-Steinberg dithering to the 7 Waveshare ACeP colors
   - Pack to 4-bpp BMP3 and write to `/dithered/<name>.bmp`
6. **Deep sleep** – enters deep sleep for 1 hour (configurable).

### SD card layout

```
/ (root)
├── raw/        ← drop your JPEG / PNG files here
└── dithered/   ← firmware writes converted BMPs here automatically
```

No manual conversion step is required.  Just copy photos to `/raw/` and the
frame will process them across subsequent wake-ups (up to 5 per boot to
protect battery life).

---

## Hardware

| Part | Notes |
|---|---|
| Waveshare 5.65" 7-color ACeP display (600 × 448 px, no PCB) | Handle carefully – glass and ribbon cable are fragile |
| Unexpected Maker FeatherS2 (ESP32-S2, 8 MB PSRAM) | `um_feathers2` in PlatformIO |
| Adafruit eInk Feather Friend (32 kB RAM, microSD slot) | Carries ribbon cable connector |
| microSD card, FAT32 formatted | Any capacity ≥ 256 MB |
| LiPo battery, 3.7 V, JST-PH 2-pin | ≥ 2000 mAh recommended |
| Photo frame 10 × 15 cm + white passepartout | To hide display borders |

---

## Project structure

```
Photoframe/
├── platformio.ini          ← PlatformIO build configuration
├── src/
│   ├── main.cpp            ← ESP32-S2 firmware (boot logic, display rendering)
│   ├── converter.cpp       ← On-device JPEG/PNG → 7-color BMP converter
│   └── converter.h         ← Converter interface + SD directory constants
└── tools/                  ← Optional: pre-convert images on a PC instead
    ├── convert_bmp.py      ← Nibble-remap helper (imported by picture_display.py)
    └── picture_display.py  ← Batch image conversion script (host-side alternative)
```

---

## Getting started

### 1 – Build and flash

```bash
pio run -t upload
```

On first upload: hold **BOOT** on the FeatherS2, tap **RESET**, then trigger
the upload.

### 2 – Prepare the SD card

1. Format the SD card as FAT32.
2. Create a `raw/` folder at the root of the SD card.
3. Copy your JPEG or PNG photos into `raw/`.
4. Insert the card into the Adafruit eInk Feather Friend.

The firmware will convert images on the first few wake-ups (up to 5 per boot).

### 3 – Optional: pre-convert on a PC

If you prefer to convert images on your computer rather than on-device,
the original toolchain still works.  Install dependencies:

```bash
# macOS
brew install imagemagick
pip3 install numpy

# Raspberry Pi / Ubuntu
sudo apt update && sudo apt install imagemagick
pip3 install numpy
```

Put JPEG files in `tools/original/` and run:

```bash
cd tools
python3 picture_display.py
```

Copy the output from `tools/converted/` directly into a `dithered/` folder
on the SD card (skipping the `raw/` step entirely).

---

## Wiring (Feather Friend → FeatherS2)

```mermaid
%%{init: {"flowchart": {"curve": "linear"}}}%%
flowchart LR
    BATT["LiPo Battery<br/>3.7 V JST"] -- JST --> FS2["FeatherS2<br/>ESP32-S2"]

    FS2 -- "Feather header<br/>SPI + CS + power" --> FF["Feather Friend<br/>+ SD slot"]
    FS2 -- "3V3O pin 21 to 3V" --> FF
    FF  -- "BUSY to pin 1 (green)" --> FS2
    FS2 -- "pin 38 to RST (red)" --> FF

    FF  -- "ribbon cable" --> EPD["Waveshare 5.65in<br/>7-color ACeP"]
    SD["microSD FAT32"] -- "insert" --> FF
```

The two boards are physically stacked and share power/SPI/CS via the standard
Feather header.  Only three extra wires are needed:

| From | To | Wire colour |
|---|---|---|
| FeatherS2 **3V3O** (pin 21 output) | Feather Friend **3V** input | — |
| Feather Friend **BUSY** | FeatherS2 **pin 1** | green |
| Feather Friend pin next to BUSY | FeatherS2 **RST** (pin 38) | red |

> **Important:** Separate the RST pads on the back of the Feather Friend with
> a cutter knife *before* wiring, otherwise the boards may interfere.

Place an insulating strip (Kapton tape, Scotch tape) between the boards
before stacking so they do not short-circuit.

---

## Firmware upload

### Prerequisites

- [PlatformIO](https://platformio.org/) (VS Code extension **or** CLI)
- The FeatherS2 board package will be fetched automatically.

### Enter bootloader mode

1. Connect FeatherS2 via USB-C.
2. Hold the **BOOT** button.
3. Tap the **RESET** button.
4. Release BOOT.

### Build & upload

```bash
pio run --target upload
```

Or use the PlatformIO sidebar in VS Code → *Upload*.

---

## Runtime behaviour

| Condition | Behaviour |
|---|---|
| Ambient light ≥ threshold | Load a random image from SD, refresh display, sleep 1 hour |
| Ambient light < threshold (dark) | Skip update, sleep 1 hour |

The random seed is stored in RTC memory and survives deep sleep, so a
different image is picked on each wake-up without needing WiFi/Bluetooth.

---

## Adjusting sleep interval

Edit in `src/main.cpp`:

```cpp
static constexpr uint64_t TIME_TO_SLEEP_US = 3600ULL * 1000000ULL;  // 1 hour
```

---

## Image conversion parameters

Open `tools/picture_display.py` and adjust the ImageMagick command template:

| Flag | Default | Effect |
|---|---|---|
| `-modulate 120,200` | brightness 120 %, saturation 200 % | Compensates for display's limited gamut |
| `dither:diffusion-amount=75%` | 75 % | Floyd-Steinberg spread strength |
