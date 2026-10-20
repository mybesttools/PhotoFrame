// converter.cpp – on-device JPEG/PNG → 7-color ePaper BMP conversion
//
// Pipeline per image:
//   /raw/<name>.jpg|.jpeg|.png
//     1.  Decode (JPEG: scaled; PNG: streaming row-by-row into resized buffer)
//     2.  Nearest-neighbor resize + center-crop to 600 × 448
//     3.  Auto-level (per-channel histogram stretch)
//     4.  Saturation × 2  +  brightness × 1.2  (mirrors ImageMagick -modulate)
//     5.  Floyd-Steinberg dithering to 7 Waveshare ACeP colors
//     6.  Pack to 4-bpp BMP3 and write to /dithered/<name>.bmp
//
// Memory budget (8 MB PSRAM on FeatherS2):
//   JPEG: decode buffer freed before 0.80 MB RGB buffer is allocated.
//   PNG:  streaming decode — only the 0.80 MB RGB output buffer needed at once.
//   BMP output buffer: ~0.13 MB, allocated after RGB buffer is freed.

#include "converter.h"

#include <Arduino.h>
#include <SD.h>
#include <JPEGDEC.h>
// Suppress macro redefinition warnings: JPEGDEC and PNGdec define the same helpers
#undef INTELSHORT
#undef INTELLONG
#undef MOTOSHORT
#undef MOTOLONG
#include <PNGdec.h>

// ── Waveshare ACeP 7-color palette (RGB888) ───────────────────────────────
// Index order must match Waveshare hardware: 0=black 1=white 2=green 3=blue
//                                            4=red   5=yellow 6=orange
static const uint8_t PALETTE[7][3] = {
    {  0,   0,   0},  // 0  Black
    {255, 255, 255},  // 1  White
    {  0, 128,   0},  // 2  Green  (approximate)
    {  0,   0, 255},  // 3  Blue
    {255,   0,   0},  // 4  Red
    {255, 255,   0},  // 5  Yellow
    {255, 128,   0},  // 6  Orange
};

// ── Display geometry ──────────────────────────────────────────────────────
static constexpr int DST_W      = 600;
static constexpr int DST_H      = 448;
static constexpr int DST_PIXELS = DST_W * DST_H;
static constexpr int BMP_ROW    = DST_W / 2;          // 300 bytes, no padding needed
static constexpr int BMP_HEADER_LEN = 118;
static constexpr int BMP_PIXEL_BYTES = BMP_ROW * DST_H; // 134 400

// ── JPEG decode state ────────────────────────────────────────────────────
static JPEGDEC  s_jpeg;
static File     s_jpegFile;
static uint8_t* s_decodeBuf = nullptr;
static int      s_decodeW   = 0;
static int      s_decodeH   = 0;

// ── PNG decode state (streaming resize) ──────────────────────────────────
static PNG  s_png;
static File s_pngFile;

struct PngStream {
    uint8_t* rgbOut;    // DST_W x DST_H x 3, pre-allocated before decode starts
    int      srcW;
    int      srcH;
    float    scale;     // source pixels per dest pixel
    float    offX;
    float    offY;
    int      nextDstY;  // next output row yet to be written
};
static PngStream s_pngStream;

// ── JPEG SD file-I/O callbacks ────────────────────────────────────────────
static void* jpegOpen(const char* filename, int32_t* size) {
    s_jpegFile = SD.open(filename);
    if (!s_jpegFile) return nullptr;
    *size = (int32_t)s_jpegFile.size();
    return (void*)&s_jpegFile;
}
static void   jpegClose(void* /*h*/) { s_jpegFile.close(); }
static int32_t jpegRead(JPEGFILE* h, uint8_t* buf, int32_t len) {
    return (int32_t)((File*)h->fHandle)->read(buf, (size_t)len);
}
static int32_t jpegSeek(JPEGFILE* h, int32_t pos) {
    return ((File*)h->fHandle)->seek((uint32_t)pos) ? pos : -1;
}

// ── PNG SD file-I/O callbacks ─────────────────────────────────────────────
static void*   pngOpen (const char* fn, int32_t* sz) {
    s_pngFile = SD.open(fn);
    if (!s_pngFile) return nullptr;
    *sz = (int32_t)s_pngFile.size();
    return (void*)&s_pngFile;
}
static void    pngClose(void* /*h*/) { s_pngFile.close(); }
static int32_t pngRead (PNGFILE* h, uint8_t* buf, int32_t len) {
    return (int32_t)((File*)h->fHandle)->read(buf, (size_t)len);
}
static int32_t pngSeek (PNGFILE* h, int32_t pos) {
    return ((File*)h->fHandle)->seek((uint32_t)pos) ? pos : -1;
}

// PNG row callback.  Pixels arrive as RGB565 LE (PNG_RGB565_LITTLE_ENDIAN).
// Alpha is dropped; transparent areas default to white (memset before decode).
// Handles both scale >1 (shrink: source rows skipped) and
// scale <=1 (zoom: multiple dest rows share one source row).
static int pngDraw(PNGDRAW* d) {
    PngStream& st = s_pngStream;
    if (!st.rgbOut) return 1;
    int srcRow = (int)d->y;
    while (st.nextDstY < DST_H) {
        int mappedSrcY = (int)(st.offY + st.nextDstY * st.scale);
        if (mappedSrcY > srcRow) break;
        if (mappedSrcY < srcRow) { st.nextDstY++; continue; }
        uint8_t* outRow = st.rgbOut + st.nextDstY * DST_W * 3;
        for (int dstX = 0; dstX < DST_W; dstX++) {
            int srcX = (int)(st.offX + dstX * st.scale);
            if (srcX < 0)        srcX = 0;
            if (srcX >= st.srcW) srcX = st.srcW - 1;
            uint16_t px      = ((const uint16_t*)d->pPixels)[srcX];
            outRow[dstX*3+0] = ((px >> 11) & 0x1F) << 3;
            outRow[dstX*3+1] = ((px >>  5) & 0x3F) << 2;
            outRow[dstX*3+2] =  (px        & 0x1F) << 3;
        }
        st.nextDstY++;
    }
    return 1;
}

// JPEG MCU block callback: pack RGB565 → RGB888 into s_decodeBuf.
static int jpegDraw(JPEGDRAW* pDraw) {
    if (!s_decodeBuf) return 0;
    for (int row = 0; row < pDraw->iHeight; row++) {
        int dy = pDraw->y + row;
        if (dy >= s_decodeH) break;
        const uint16_t* src = pDraw->pPixels + row * pDraw->iWidth;
        uint8_t*        dst = s_decodeBuf + (dy * s_decodeW + pDraw->x) * 3;
        for (int col = 0; col < pDraw->iWidth; col++) {
            if (pDraw->x + col >= s_decodeW) break;
            uint16_t px  = src[col];
            dst[col*3+0] = ((px >> 11) & 0x1F) << 3;
            dst[col*3+1] = ((px >>  5) & 0x3F) << 2;
            dst[col*3+2] =  (px        & 0x1F) << 3;
        }
    }
    return 1;
}

// ─────────────────────────────────────────────────────────────────────────
// Image processing helpers
// ─────────────────────────────────────────────────────────────────────────

static inline int clamp8(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

// Find nearest Waveshare ACeP color index using squared RGB distance.
static inline uint8_t nearestColor(int r, int g, int b) {
    int32_t bestDist = INT32_MAX;
    uint8_t bestIdx  = 0;
    for (int i = 0; i < 7; i++) {
        int dr = r - (int)PALETTE[i][0];
        int dg = g - (int)PALETTE[i][1];
        int db = b - (int)PALETTE[i][2];
        int32_t d = dr*dr + dg*dg + db*db;
        if (d < bestDist) { bestDist = d; bestIdx = (uint8_t)i; }
    }
    return bestIdx;
}

// Per-channel histogram stretch (mirrors ImageMagick -auto-level).
static void autoLevel(uint8_t* rgb, int count) {
    uint8_t lo[3] = {255, 255, 255};
    uint8_t hi[3] = {  0,   0,   0};
    for (int i = 0; i < count; i++) {
        for (int c = 0; c < 3; c++) {
            if (rgb[i*3+c] < lo[c]) lo[c] = rgb[i*3+c];
            if (rgb[i*3+c] > hi[c]) hi[c] = rgb[i*3+c];
        }
    }
    for (int i = 0; i < count; i++) {
        for (int c = 0; c < 3; c++) {
            int range = hi[c] - lo[c];
            if (range > 0)
                rgb[i*3+c] = (uint8_t)(((int)(rgb[i*3+c] - lo[c]) * 255) / range);
        }
    }
}

// Saturation + brightness boost (mirrors ImageMagick -modulate 120,200).
// brightness = 1.2, saturation = 2.0
static void modulate(uint8_t* rgb, int count, float brightness, float saturation) {
    for (int i = 0; i < count; i++) {
        int r = rgb[i*3+0], g = rgb[i*3+1], b = rgb[i*3+2];
        // Luminance-weighted gray
        int gray = (r * 77 + g * 150 + b * 29) >> 8;
        // Saturate: push each channel away from gray
        r = clamp8((int)((float)gray + (float)(r - gray) * saturation));
        g = clamp8((int)((float)gray + (float)(g - gray) * saturation));
        b = clamp8((int)((float)gray + (float)(b - gray) * saturation));
        // Brighten
        rgb[i*3+0] = (uint8_t)clamp8((int)((float)r * brightness));
        rgb[i*3+1] = (uint8_t)clamp8((int)((float)g * brightness));
        rgb[i*3+2] = (uint8_t)clamp8((int)((float)b * brightness));
    }
}

// Nearest-neighbor resize with center-crop: fills DST_W × DST_H from src.
static void resizeAndCrop(const uint8_t* src, int srcW, int srcH, uint8_t* dst) {
    // Choose scale so the shorter relative side exactly fills the output (cover).
    float scaleX = (float)srcW / DST_W;
    float scaleY = (float)srcH / DST_H;
    float scale  = (scaleX < scaleY) ? scaleX : scaleY;
    float offX   = (srcW - scale * DST_W) * 0.5f;
    float offY   = (srcH - scale * DST_H) * 0.5f;

    for (int y = 0; y < DST_H; y++) {
        for (int x = 0; x < DST_W; x++) {
            int sx = (int)(offX + x * scale);
            int sy = (int)(offY + y * scale);
            if (sx < 0) sx = 0; else if (sx >= srcW) sx = srcW - 1;
            if (sy < 0) sy = 0; else if (sy >= srcH) sy = srcH - 1;
            const uint8_t* s = src + (sy * srcW + sx) * 3;
            uint8_t*       d = dst + ( y * DST_W +  x) * 3;
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
        }
    }
}

// Floyd-Steinberg dithering.
// rgb    : DST_W × DST_H × 3, top-to-bottom row order.
// bmpPx  : pre-allocated BMP_PIXEL_BYTES buffer.
// BMP stores rows bottom-to-top, so image row y → BMP row (DST_H-1-y).
static void doFSDither(const uint8_t* rgb, uint8_t* bmpPx) {
    // Error arrays – size DST_W+2 with index offset +1 so edge pixels
    // can safely write to index -1 (stored at [0], then ignored next row).
    static int16_t errR[DST_W + 2], errG[DST_W + 2], errB[DST_W + 2];
    static int16_t nxtR[DST_W + 2], nxtG[DST_W + 2], nxtB[DST_W + 2];
    memset(errR, 0, sizeof(errR));
    memset(errG, 0, sizeof(errG));
    memset(errB, 0, sizeof(errB));

    for (int y = 0; y < DST_H; y++) {
        memset(nxtR, 0, sizeof(nxtR));
        memset(nxtG, 0, sizeof(nxtG));
        memset(nxtB, 0, sizeof(nxtB));

        for (int x = 0; x < DST_W; x++) {
            const uint8_t* p = rgb + (y * DST_W + x) * 3;
            int r = clamp8((int)p[0] + errR[x + 1]);
            int g = clamp8((int)p[1] + errG[x + 1]);
            int b = clamp8((int)p[2] + errB[x + 1]);

            uint8_t idx = nearestColor(r, g, b);

            int er = r - (int)PALETTE[idx][0];
            int eg = g - (int)PALETTE[idx][1];
            int eb = b - (int)PALETTE[idx][2];

            // Distribute error: right (7/16), lower-left (3/16),
            //                   below (5/16), lower-right (1/16)
            errR[x + 2] += (er * 7) >> 4;
            errG[x + 2] += (eg * 7) >> 4;
            errB[x + 2] += (eb * 7) >> 4;

            nxtR[x    ] += (er * 3) >> 4;
            nxtG[x    ] += (eg * 3) >> 4;
            nxtB[x    ] += (eb * 3) >> 4;

            nxtR[x + 1] += (er * 5) >> 4;
            nxtG[x + 1] += (eg * 5) >> 4;
            nxtB[x + 1] += (eb * 5) >> 4;

            nxtR[x + 2] += (er * 1) >> 4;
            nxtG[x + 2] += (eg * 1) >> 4;
            nxtB[x + 2] += (eb * 1) >> 4;

            // Pack into BMP (rows stored bottom-to-top)
            int bmpRow  = (DST_H - 1 - y);
            int byteIdx = bmpRow * BMP_ROW + x / 2;
            if (x & 1) bmpPx[byteIdx] |=  (idx & 0x0F);       // low nibble
            else       bmpPx[byteIdx]  = (uint8_t)(idx << 4); // high nibble
        }

        memcpy(errR, nxtR, sizeof(errR));
        memcpy(errG, nxtG, sizeof(errG));
        memcpy(errB, nxtB, sizeof(errB));
    }
}

// Write the 118-byte BMP3 file header (BITMAPFILEHEADER + BITMAPINFOHEADER +
// 16-entry 4-byte-per-entry color table) to an open file.
static void writeBmpHeader(File& f) {
    uint8_t hdr[BMP_HEADER_LEN];
    memset(hdr, 0, sizeof(hdr));

    // ── BITMAPFILEHEADER (14 bytes) ───────────────────────────────────────
    hdr[0] = 'B'; hdr[1] = 'M';
    uint32_t fileSize = (uint32_t)(BMP_HEADER_LEN + BMP_PIXEL_BYTES);
    memcpy(hdr +  2, &fileSize,           4);
    uint32_t pixOffset = BMP_HEADER_LEN;
    memcpy(hdr + 10, &pixOffset,          4);

    // ── BITMAPINFOHEADER (40 bytes, starts at offset 14) ─────────────────
    uint32_t hdrSize = 40;
    memcpy(hdr + 14, &hdrSize,            4);
    int32_t  bmpW = DST_W, bmpH = DST_H;     // positive height → bottom-up
    memcpy(hdr + 18, &bmpW,               4);
    memcpy(hdr + 22, &bmpH,               4);
    uint16_t planes = 1, bpp = 4;
    memcpy(hdr + 26, &planes,             2);
    memcpy(hdr + 28, &bpp,               2);
    // biCompression = 0 (BI_RGB), biXPelsPerMeter/biYPelsPerMeter = 0 (already 0)
    uint32_t imgSz = (uint32_t)BMP_PIXEL_BYTES;
    memcpy(hdr + 34, &imgSz,              4);
    uint32_t clrUsed = 7;
    memcpy(hdr + 46, &clrUsed,            4);

    // ── Color table (16 × RGBQUAD = 64 bytes, starts at offset 54) ───────
    // RGBQUAD = { blue, green, red, reserved }
    for (int i = 0; i < 7; i++) {
        hdr[54 + i*4 + 0] = PALETTE[i][2];  // blue
        hdr[54 + i*4 + 1] = PALETTE[i][1];  // green
        hdr[54 + i*4 + 2] = PALETTE[i][0];  // red
        // hdr[54 + i*4 + 3] = 0;           // already zero
    }
    // Entries 7-15 remain zero (unused).

    f.write(hdr, sizeof(hdr));
}

// ─────────────────────────────────────────────────────────────────────────
// decodeJpeg() – JPEG → DST_W×DST_H RGB888 buffer in PSRAM.  Caller frees.
// ─────────────────────────────────────────────────────────────────────────
static uint8_t* decodeJpeg(const char* srcPath) {
    if (!s_jpeg.open(srcPath, jpegOpen, jpegClose, jpegRead, jpegSeek, jpegDraw)) {
        Serial.println("  JPEG open failed");
        return nullptr;
    }
    int origW = s_jpeg.getWidth();
    int origH = s_jpeg.getHeight();
    Serial.printf("  [jpeg] source %d x %d\n", origW, origH);

    int scaleDiv = 1, decOptions = 0;
    {
        int maxDiv = min(origW / DST_W, origH / DST_H);
        if      (maxDiv >= 8) { scaleDiv = 8; decOptions = JPEG_SCALE_EIGHTH;  }
        else if (maxDiv >= 4) { scaleDiv = 4; decOptions = JPEG_SCALE_QUARTER; }
        else if (maxDiv >= 2) { scaleDiv = 2; decOptions = JPEG_SCALE_HALF;    }
    }
    s_decodeW = (origW + scaleDiv - 1) / scaleDiv;
    s_decodeH = (origH + scaleDiv - 1) / scaleDiv;
    Serial.printf("  [jpeg] decode 1/%d -> %d x %d\n", scaleDiv, s_decodeW, s_decodeH);

    size_t decBufSz = (size_t)s_decodeW * s_decodeH * 3;
    s_decodeBuf = (uint8_t*)ps_malloc(decBufSz);
    if (!s_decodeBuf) {
        Serial.printf("  ps_malloc(%u) decode failed\n", (unsigned)decBufSz);
        s_jpeg.close();
        return nullptr;
    }
    memset(s_decodeBuf, 0, decBufSz);

    if (!s_jpeg.decode(0, 0, decOptions)) {
        Serial.println("  JPEG decode failed");
        free(s_decodeBuf); s_decodeBuf = nullptr;
        s_jpeg.close();
        return nullptr;
    }
    s_jpeg.close();

    uint8_t* rgb = (uint8_t*)ps_malloc((size_t)DST_PIXELS * 3);
    if (!rgb) {
        Serial.println("  ps_malloc RGB failed");
        free(s_decodeBuf); s_decodeBuf = nullptr;
        return nullptr;
    }
    resizeAndCrop(s_decodeBuf, s_decodeW, s_decodeH, rgb);
    free(s_decodeBuf); s_decodeBuf = nullptr;
    return rgb;
}

// ─────────────────────────────────────────────────────────────────────────
// decodePng() – PNG → DST_W×DST_H RGB888 buffer in PSRAM.  Caller frees.
// Uses streaming row callback; never allocates a full-resolution source buf.
// ─────────────────────────────────────────────────────────────────────────
static uint8_t* decodePng(const char* srcPath) {
    if (s_png.open(srcPath, pngOpen, pngClose, pngRead, pngSeek, pngDraw) != PNG_SUCCESS) {
        Serial.println("  PNG open failed");
        return nullptr;
    }
    int origW = s_png.getWidth();
    int origH = s_png.getHeight();
    Serial.printf("  [png] source %d x %d\n", origW, origH);

    float scaleX = (float)origW / DST_W;
    float scaleY = (float)origH / DST_H;
    float scale  = (scaleX < scaleY) ? scaleX : scaleY;

    uint8_t* rgb = (uint8_t*)ps_malloc((size_t)DST_PIXELS * 3);
    if (!rgb) {
        Serial.println("  ps_malloc RGB failed");
        s_png.close();
        return nullptr;
    }
    memset(rgb, 255, (size_t)DST_PIXELS * 3);  // white bg for transparent areas

    s_pngStream = { rgb, origW, origH, scale,
                    (origW - scale * DST_W) * 0.5f,
                    (origH - scale * DST_H) * 0.5f, 0 };

    int rc = s_png.decode(nullptr, PNG_RGB565_LITTLE_ENDIAN);
    s_png.close();
    s_pngStream.rgbOut = nullptr;

    if (rc != PNG_SUCCESS) {
        Serial.printf("  PNG decode error %d\n", rc);
        free(rgb);
        return nullptr;
    }
    return rgb;
}

// ─────────────────────────────────────────────────────────────────────────
// convertOneImage() – dispatch by extension, then apply shared pipeline
// ─────────────────────────────────────────────────────────────────────────
static bool convertOneImage(const char* srcPath, const char* dstPath) {
    Serial.printf("[conv] %s\n", srcPath);

    // ── 1. Decode to DST_W×DST_H RGB888 ──────────────────────────────────
    int  len   = strlen(srcPath);
    bool isPng = (len >= 4 && strcasecmp(srcPath + len - 4, ".png")  == 0);
    bool isJpg = (len >= 4 && strcasecmp(srcPath + len - 4, ".jpg")  == 0)
              || (len >= 5 && strcasecmp(srcPath + len - 5, ".jpeg") == 0);

    uint8_t* rgb = nullptr;
    if      (isJpg) rgb = decodeJpeg(srcPath);
    else if (isPng) rgb = decodePng(srcPath);
    else { Serial.println("  unsupported format"); return false; }
    if (!rgb) return false;

    // ── 2. Colour enhancement ─────────────────────────────────────────────
    autoLevel(rgb, DST_PIXELS);
    modulate(rgb, DST_PIXELS, 1.2f, 2.0f);

    // ── 3. Dither ─────────────────────────────────────────────────────────
    uint8_t* bmpPx = (uint8_t*)ps_malloc(BMP_PIXEL_BYTES);
    if (!bmpPx) {
        Serial.println("  ps_malloc BMP failed");
        free(rgb);
        return false;
    }
    memset(bmpPx, 0, BMP_PIXEL_BYTES);
    doFSDither(rgb, bmpPx);
    free(rgb);

    // ── 4. Write BMP to SD card ───────────────────────────────────────────
    SD.remove(dstPath);  // remove partial file from a prior interrupted write
    File out = SD.open(dstPath, FILE_WRITE);
    if (!out) {
        Serial.printf("  cannot create %s\n", dstPath);
        free(bmpPx);
        return false;
    }
    writeBmpHeader(out);
    out.write(bmpPx, BMP_PIXEL_BYTES);
    out.close();
    free(bmpPx);

    Serial.printf("  -> %s\n", dstPath);
    return true;
}

// ─────────────────────────────────────────────────────────────────────────
// convertNewImages() – public entry point
// Scans /raw/ for JPEG files and converts any whose corresponding BMP in
// /dithered/ is missing or has the wrong size (indicating a partial write).
// ─────────────────────────────────────────────────────────────────────────
void convertNewImages() {
    if (!SD.exists(DITHERED_DIR)) SD.mkdir(DITHERED_DIR);

    File rawDir = SD.open(RAW_DIR);
    if (!rawDir || !rawDir.isDirectory()) {
        Serial.println("[conv] No /raw directory");
        return;
    }

    int converted = 0;
    File f = rawDir.openNextFile();
    while (f && converted < MAX_CONVERSIONS_PER_BOOT) {
        if (!f.isDirectory()) {
            const char* name = f.name();   // full path, e.g. "/raw/photo.jpg"
            int len = strlen(name);
            bool isSupported = (len >= 4 && strcasecmp(name + len - 4, ".jpg")  == 0)
                            || (len >= 5 && strcasecmp(name + len - 5, ".jpeg") == 0)
                            || (len >= 4 && strcasecmp(name + len - 4, ".png")  == 0);

            // Extract basename after the last '/'
            const char* base = strrchr(name, '/');
            base = base ? base + 1 : name;

            // Skip hidden files, e.g. macOS "._photo.jpg" metadata stubs
            if (isSupported && base[0] != '.') {

                // Build stem (filename without extension)
                char stem[64];
                strncpy(stem, base, sizeof(stem) - 1);
                stem[sizeof(stem) - 1] = '\0';
                char* dot = strrchr(stem, '.');
                if (dot) *dot = '\0';

                // Destination: /dithered/<stem>.bmp
                char dstPath[96];
                snprintf(dstPath, sizeof(dstPath), "%s/%s.bmp", DITHERED_DIR, stem);

                // Convert if destination is absent or was only partially written
                bool needsConvert = true;
                if (SD.exists(dstPath)) {
                    File ex = SD.open(dstPath);
                    needsConvert = !ex || (size_t)ex.size() != BMP_FILESIZE;
                    if (ex) ex.close();
                }

                if (needsConvert) {
                    char srcPath[96];
                    snprintf(srcPath, sizeof(srcPath), "%s/%s", RAW_DIR, base);
                    if (convertOneImage(srcPath, dstPath)) converted++;
                }
            }
        }
        f.close();
        f = rawDir.openNextFile();
    }
    rawDir.close();

    if (converted > 0)
        Serial.printf("[conv] Converted %d image(s) this boot\n", converted);
}
