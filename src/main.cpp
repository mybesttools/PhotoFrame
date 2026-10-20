// Digital Photo Frame with 7-color ePaper Display
// Based on: Florian Sommer, "Digitaler Bilderrahmen mit ePaper", Make 2/2022
//
// Hardware
//   Unexpected Maker FeatherS2 (ESP32-S2, 8 MB PSRAM)
//   Adafruit eInk Feather Friend (32 kB RAM, microSD slot)
//   Waveshare 5.65" 7-color ACeP ePaper display (600 × 448 px)
//   LiPo battery, 3.7 V, JST 2-pin (≥ 2000 mAh recommended)
//
// SD card layout
//   /raw/        – drop JPEGs here; firmware converts them automatically at boot
//   /dithered/   – converted 4-bpp BMP3 files (produced on-device by converter.cpp)
//
// Build / upload
//   PlatformIO: pio run -t upload
//   First upload: hold BOOT on FeatherS2, tap RESET, then trigger upload

#include <Arduino.h>

#include <SPI.h>
#include <SD.h>
#include "converter.h"   // convertNewImages(), DITHERED_DIR, BMP_FILESIZE

// GxEPD2 – pick the driver that matches the Waveshare 5.65" 7-color ACeP panel
#include <GxEPD2_7C.h>
#include <epd7c/GxEPD2_565c.h>  // Waveshare 5.65" 600x448 7-color driver

// ── Pin definitions – FeatherS2 ───────────────────────────────────────────
static constexpr uint8_t PIN_LED    = 13;  // Onboard LED (active HIGH)
static constexpr uint8_t PIN_LDO2   = 21;  // 3V3O rail – enables display + SD power

// SPI pins on FeatherS2 (non-default; SPI is restarted after display.init())
static constexpr uint8_t SPI_SCK    = 36;
static constexpr uint8_t SPI_MISO   = 37;
static constexpr uint8_t SPI_MOSI   = 35;

// ePaper control pins (wired via Adafruit eInk Feather Friend).
// The Feather Friend uses the standard Feather positions; on the FeatherS2
// those are D9 = IO1 (ECS), D10 = IO3 (D/C), D6 = IO38, D5 = IO33 (SDCS).
static constexpr uint8_t EPD_CS     =  1;
static constexpr uint8_t EPD_DC     =  3;
static constexpr uint8_t EPD_RST    = 38;
static constexpr uint8_t EPD_BUSY   = 11;  // Feather Friend BUSY pad, wired to IO11 (LOW = busy)

// SD card CS on the Feather Friend
static constexpr uint8_t SD_CS      = 33;  // Feather "D5" position

// Ambient light sensor on FeatherS2
static constexpr uint8_t PIN_LIGHT  =  4;  // ADC pin
static constexpr int     DARK_THRESHOLD = 150;  // below this → skip update

// ── Build mode ────────────────────────────────────────────────────────────
// Production (default env):  new random picture every hour, darkness check on.
// Debug (pio run -e debug):  8 s serial banner, splash screen on cold boot,
//                            darkness check off, new picture every 10 s.
#ifdef PHOTOFRAME_DEBUG
static constexpr bool     DEBUG_MODE       = true;
static constexpr uint64_t TIME_TO_SLEEP_US = 10ULL * 1000000ULL;    // 10 s
#else
static constexpr bool     DEBUG_MODE       = false;
static constexpr uint64_t TIME_TO_SLEEP_US = 3600ULL * 1000000ULL;  // 1 hour
#endif

// Use page_height=16 (4 800-byte buffer) so the framebuffer stays in DRAM.
// drawBmp() loops over all rows per page; GxEPD2 silently ignores pixels
// outside the current page window, so correctness is unaffected.
// GxEPD2 gives up waiting on BUSY after 25 s, but this panel's full refresh
// takes longer than that – raise the limit so we never act mid-refresh.
class GxEPD2_565c_SlowBusy : public GxEPD2_565c {
  public:
    GxEPD2_565c_SlowBusy(int16_t cs, int16_t dc, int16_t rst, int16_t busy)
        : GxEPD2_565c(cs, dc, rst, busy) { _busy_timeout = 60000000; }  // µs
};

GxEPD2_7C<GxEPD2_565c_SlowBusy, 16>
    display(GxEPD2_565c_SlowBusy(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY));

// ── Color palette ─────────────────────────────────────────────────────────
// Maps the 4-bit color index in the converted BMP (output of convert_bmp.py)
// to the GxEPD2 RGB565 color constants understood by the 7-color driver.
// Waveshare ACeP index: 0=black, 1=white, 2=green, 3=blue, 4=red, 5=yellow, 6=orange
static const uint16_t COLOR_MAP[8] = {
    GxEPD_BLACK,    // 0
    GxEPD_WHITE,    // 1
    GxEPD_GREEN,    // 2
    GxEPD_BLUE,     // 3
    GxEPD_RED,      // 4
    GxEPD_YELLOW,   // 5
    GxEPD_ORANGE,   // 6
    GxEPD_WHITE,    // 7 – unused; mapped to white as a safe fallback
};

// ── RTC memory – survives deep sleep ─────────────────────────────────────
RTC_DATA_ATTR int lastPicIndex = -1;  // avoids showing the same picture twice in a row

// ── BMP constants ─────────────────────────────────────────────────────────
// 4-bit palette BMP3 at 600×448: 118-byte header + 300 bytes/row × 448 rows
static constexpr int    BMP_HEADER   = 118;
static constexpr int    BMP_WIDTH    = 600;
static constexpr int    BMP_HEIGHT   = 448;
static constexpr size_t BMP_ROW      = BMP_WIDTH / 2;  // 300 bytes (no padding needed)
// BMP_FILESIZE is defined in converter.h (included above)

// ─────────────────────────────────────────────────────────────────────────
// Forward declarations
// ─────────────────────────────────────────────────────────────────────────
static void mysleep();
static void initDisplay();
static void drawSplash();
static int  countBmpFiles(const char* dir);
static bool getNthBmpPath(const char* dir, int n, char* out, size_t outLen);
static bool loadImage(const char* path, uint8_t* buf, size_t size);
static void drawBmp(const uint8_t* pixelData);

// ─────────────────────────────────────────────────────────────────────────
// setup() – all logic lives here; loop() is never reached
// ─────────────────────────────────────────────────────────────────────────
void setup() {
    // Blink LED immediately to confirm the device is alive (before Serial)
    pinMode(PIN_LED, OUTPUT);
    for (int i = 0; i < 6; i++) { digitalWrite(PIN_LED, i % 2); delay(200); }

    Serial.begin(115200);
    const bool coldBoot = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_UNDEFINED;

    // Debug, cold boot only: print boot banner for 8 s so a serial monitor
    // can attach.  No flush() – with ARDUINO_USB_CDC_ON_BOOT=1 it could block
    // without a host.
    if (DEBUG_MODE && coldBoot) {
        unsigned long t0 = millis();
        while (millis() - t0 < 8000) {
            Serial.println("=== Photo Frame booting ===");
            delay(500);
        }
    }

    // ── Darkness check: skip picture update when ambient light is too low ──
    int lightVal = analogRead(PIN_LIGHT);
    Serial.printf("Light sensor: %d (threshold %d)\n", lightVal, DARK_THRESHOLD);
    if (!DEBUG_MODE && lightVal < DARK_THRESHOLD) {
        Serial.println("Dark – sleeping");
        mysleep();
    }

    // ── Enable peripheral power rail and status LED ────────────────────────
    pinMode(PIN_LED,  OUTPUT);
    pinMode(PIN_LDO2, OUTPUT);
    digitalWrite(PIN_LDO2,  HIGH);
    digitalWrite(PIN_LED,   HIGH);
    delay(250);  // let the rail stabilise (some cards need >100 ms)

    // ── Debug: splash screen on cold boot (not on timer wake-ups) ──────────
    // Proves the 3V3O rail, SPI SCK/MOSI and the display wiring all work
    // before the SD card is touched.
    bool displayReady = false;
    if (DEBUG_MODE && coldBoot) {
        initDisplay();
        displayReady = true;
        Serial.println("Drawing splash screen");
        drawSplash();
        Serial.println("Splash done");
    }

    // ── SD card init ───────────────────────────────────────────────────────
    // Deselect the display so it can't interfere with the shared SPI bus.
    pinMode(EPD_CS, OUTPUT);
    digitalWrite(EPD_CS, HIGH);
    SPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI, SD_CS);

    if (!SD.begin(SD_CS, SPI)) {
        while (true) {
            Serial.println("ERROR: SD init failed");
            delay(1000);
        }
    }
    Serial.printf("SD mounted: type %d, %llu MB\n",
                  (int)SD.cardType(), SD.cardSize() / (1024ULL * 1024ULL));

    // ── Count available images by scanning /dithered/ ──────────────────────
    int totalImages = countBmpFiles(DITHERED_DIR);
    if (totalImages <= 0) {
        // Fresh card (or /dithered/ emptied): convert a first batch now,
        // otherwise there is never anything to show and conversion never runs.
        Serial.println("No BMPs yet – converting from /raw/ first");
        convertNewImages();
        totalImages = countBmpFiles(DITHERED_DIR);
    }
    if (totalImages <= 0) {
        while (true) {
            Serial.println("ERROR: No BMP files found in /dithered/");
            delay(1000);
        }
    }
    Serial.printf("Total images on SD: %d\n", totalImages);

    // ── Select a random image ──────────────────────────────────────────────
    // esp_random() is seeded from hardware noise, so the order differs on
    // every power-up; lastPicIndex (RTC memory) prevents an immediate repeat.
    int picIndex = (int)(esp_random() % (uint32_t)totalImages);
    if (totalImages > 1 && picIndex == lastPicIndex)
        picIndex = (picIndex + 1 + (int)(esp_random() % (uint32_t)(totalImages - 1))) % totalImages;
    lastPicIndex = picIndex;

    char filePath[64];
    if (!getNthBmpPath(DITHERED_DIR, (int)picIndex, filePath, sizeof(filePath))) {
        Serial.println("Failed to resolve image path");
        Serial.flush();
        mysleep();
    }
    Serial.printf("Loading: %s\n", filePath);

    // ── Load image into PSRAM ──────────────────────────────────────────────
    uint8_t* imgBuf = static_cast<uint8_t*>(malloc(BMP_FILESIZE));
    if (!imgBuf) {
        Serial.println("malloc failed – not enough PSRAM?");
        Serial.flush();
        mysleep();
    }

    if (!loadImage(filePath, imgBuf, BMP_FILESIZE)) {
        free(imgBuf);
        mysleep();
    }

    // ── Init display (resets SPI to correct FeatherS2 pins afterwards) ─────
    if (!displayReady) initDisplay();

    // ── Render image ───────────────────────────────────────────────────────
    // No clearScreen() first: a full ACeP refresh already overwrites every
    // pixel, and clearing would add another 30 s refresh to every wake-up.
    drawBmp(imgBuf + BMP_HEADER);  // skip header, pass raw pixel data
    free(imgBuf);

    // Convert any new JPEGs in /raw/ that don't yet have a BMP in /dithered/.
    // Runs after the display has refreshed so the picture is already showing.
    convertNewImages();

    mysleep();
}

void loop() {
    // Never reached – the MCU is in deep sleep between wake-ups.
}

// ─────────────────────────────────────────────────────────────────────────
// initDisplay()
// GxEPD2 starts SPI on the default pins, so SPI is restarted afterwards on
// the FeatherS2 pins.
// ─────────────────────────────────────────────────────────────────────────
static void initDisplay() {
    display.init(115200);
    SPI.end();
    SPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI, EPD_CS);
    delay(1000);
}

// ─────────────────────────────────────────────────────────────────────────
// drawSplash()
// Seven vertical colour bars with a title box – one bar per ACeP colour, so
// a missing or wrong colour is easy to spot.
// ─────────────────────────────────────────────────────────────────────────
static void drawSplash() {
    static const uint16_t BARS[] = {
        GxEPD_BLACK, GxEPD_WHITE, GxEPD_GREEN, GxEPD_BLUE,
        GxEPD_RED,   GxEPD_YELLOW, GxEPD_ORANGE,
    };
    constexpr int nBars = sizeof(BARS) / sizeof(BARS[0]);
    const int16_t w = display.width(), h = display.height();

    display.setFullWindow();
    display.firstPage();
    do {
        for (int i = 0; i < nBars; i++) {
            int16_t x0 = i * w / nBars, x1 = (i + 1) * w / nBars;
            display.fillRect(x0, 0, x1 - x0, h, BARS[i]);
        }
        display.fillRect(60, 150, w - 120, 148, GxEPD_WHITE);
        display.drawRect(60, 150, w - 120, 148, GxEPD_BLACK);
        display.setTextColor(GxEPD_BLACK);
        display.setTextSize(4);
        display.setCursor(110, 180);
        display.print("Photo Frame");
        display.setTextSize(2);
        display.setCursor(110, 240);
        display.print("Display + power OK");
        display.setCursor(110, 264);
        display.print("Checking SD card...");
    } while (display.nextPage());
}

// ─────────────────────────────────────────────────────────────────────────
// isVisibleBmp()
// True for "*.bmp", false for hidden files such as macOS "._photo.bmp".
// ─────────────────────────────────────────────────────────────────────────
static bool isVisibleBmp(const char* name, int len) {
    const char* base = strrchr(name, '/');
    base = base ? base + 1 : name;
    return base[0] != '.' && len >= 4 && strcasecmp(name + len - 4, ".bmp") == 0;
}

// ─────────────────────────────────────────────────────────────────────────
// countBmpFiles()
// Opens a directory on the SD card and counts files with a .bmp extension.
// ─────────────────────────────────────────────────────────────────────────
static int countBmpFiles(const char* dir) {
    File d = SD.open(dir);
    if (!d || !d.isDirectory()) return 0;
    int count = 0;
    File f = d.openNextFile();
    while (f) {
        if (!f.isDirectory()) {
            const char* name = f.name();
            int len = strlen(name);
            if (isVisibleBmp(name, len)) count++;
        }
        f.close();
        f = d.openNextFile();
    }
    d.close();
    return count;
}

// ─────────────────────────────────────────────────────────────────────────
// getNthBmpPath()
// Returns the full path of the Nth (0-based) BMP file in dir.
// ─────────────────────────────────────────────────────────────────────────
static bool getNthBmpPath(const char* dir, int n, char* out, size_t outLen) {
    File d = SD.open(dir);
    if (!d || !d.isDirectory()) return false;
    int idx = 0;
    File f = d.openNextFile();
    while (f) {
        if (!f.isDirectory()) {
            const char* name = f.name();
            int len = strlen(name);
            if (isVisibleBmp(name, len)) {
                if (idx == n) {
                    // f.path() is the full path; f.name() is only the file name
                    strncpy(out, f.path(), outLen - 1);
                    out[outLen - 1] = '\0';
                    f.close();
                    d.close();
                    return true;
                }
                idx++;
            }
        }
        f.close();
        f = d.openNextFile();
    }
    d.close();
    return false;
}

// ─────────────────────────────────────────────────────────────────────────
// loadImage()
// Opens a BMP file on the SD card and reads exactly `size` bytes into buf.
// ─────────────────────────────────────────────────────────────────────────
static bool loadImage(const char* path, uint8_t* buf, size_t size) {
    File f = SD.open(path);
    if (!f) {
        Serial.printf("Cannot open %s\n", path);
        return false;
    }
    if (f.size() < size) {
        Serial.printf("File too small: %u bytes\n", (unsigned)f.size());
        f.close();
        return false;
    }
    f.read(buf, size);
    f.close();
    return true;
}

// ─────────────────────────────────────────────────────────────────────────
// drawBmp()
// Draws a 4-bpp palette BMP pixel buffer onto the display using paged
// rendering.  BMP rows are stored bottom-to-top, so we flip Y here.
//
// Each byte holds two pixels: high nibble = left pixel, low nibble = right.
// The nibble values are Waveshare ACeP color indices (0–6) as produced by
// convert_bmp.py.  We look them up in COLOR_MAP to get GxEPD2 RGB565 values.
// ─────────────────────────────────────────────────────────────────────────
static void drawBmp(const uint8_t* px) {
    display.setFullWindow();
    display.firstPage();
    do {
        for (int16_t y = 0; y < BMP_HEIGHT; y++) {
            // BMP rows are stored bottom-to-top
            int srcRow = (BMP_HEIGHT - 1 - y);
            const uint8_t* row = px + srcRow * BMP_ROW;

            for (int16_t x = 0; x < BMP_WIDTH; x += 2) {
                uint8_t byte  = row[x / 2];
                uint8_t left  = (byte >> 4) & 0x0F;
                uint8_t right =  byte       & 0x0F;
                display.drawPixel(x,     y, COLOR_MAP[left  & 0x07]);
                display.drawPixel(x + 1, y, COLOR_MAP[right & 0x07]);
            }
        }
    } while (display.nextPage());
}

// ─────────────────────────────────────────────────────────────────────────
// mysleep()
// Powers down peripherals and enters deep sleep for TIME_TO_SLEEP_US.
// RTC memory (lastPicIndex) is preserved across sleep.
// ─────────────────────────────────────────────────────────────────────────
static void mysleep() {
    display.powerOff();  // waits on BUSY until the panel has fully powered down
    digitalWrite(PIN_LDO2,  LOW);  // cut power to display + SD
    digitalWrite(PIN_LED,   LOW);

    esp_sleep_enable_timer_wakeup(TIME_TO_SLEEP_US);
    esp_deep_sleep_start();
}
