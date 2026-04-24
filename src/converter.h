#pragma once
#include <cstddef>  // size_t

// SD card directories
static constexpr const char* RAW_DIR      = "/raw";      // place raw JPEGs here
static constexpr const char* DITHERED_DIR = "/dithered"; // firmware-produced BMPs go here

// Expected byte size of a converted BMP (600×448, 4-bpp, 118-byte header)
static constexpr size_t BMP_FILESIZE = 118 + (600 / 2) * 448; // 134,518

// Limit new conversions per boot so we never drain the battery converting a
// full card of photos in one sitting.  Remaining images are converted on
// subsequent wake-ups.
static constexpr int MAX_CONVERSIONS_PER_BOOT = 5;

// Scan /raw/ for JPEGs that do not yet have a matching BMP in /dithered/
// and convert up to MAX_CONVERSIONS_PER_BOOT of them.  Called from setup()
// after the display has been refreshed, before entering deep sleep.
void convertNewImages();
