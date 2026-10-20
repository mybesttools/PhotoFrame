"""
dither_to_sd.py – Convert JPEG/PNG photos into the 4-bpp BMP files the
firmware reads from /dithered/, on a computer instead of on the device.

Mirrors the on-device pipeline in src/converter.cpp (center-crop to 600×448,
auto-level, saturation ×2 / brightness ×1.2, Floyd-Steinberg to the 7 ACeP
colors, bottom-up BMP3 with a 118-byte header), but additionally honours EXIF
orientation and uses a smoother resize.

Usage
-----
    python3 tools/dither_to_sd.py /Volumes/PHOTOFRAME/raw /Volumes/PHOTOFRAME/dithered
"""

import struct
import sys
from pathlib import Path

import numpy as np
from PIL import Image, ImageOps

W, H = 600, 448
HEADER_LEN = 118

# Waveshare ACeP index order: 0=black 1=white 2=green 3=blue 4=red 5=yellow 6=orange
PALETTE = np.array([
    (0, 0, 0), (255, 255, 255), (0, 128, 0), (0, 0, 255),
    (255, 0, 0), (255, 255, 0), (255, 128, 0),
], dtype=np.int32)


def load_cropped(path: Path) -> np.ndarray:
    img = ImageOps.exif_transpose(Image.open(path)).convert("RGB")
    img = ImageOps.fit(img, (W, H), Image.LANCZOS, centering=(0.5, 0.5))
    return np.asarray(img, dtype=np.int32)


def auto_level(rgb: np.ndarray) -> np.ndarray:
    lo = rgb.min(axis=(0, 1))
    hi = rgb.max(axis=(0, 1))
    rng = np.where(hi > lo, hi - lo, 1)
    out = (rgb - lo) * 255 // rng
    return np.where(hi > lo, out, rgb)


def modulate(rgb: np.ndarray, brightness=1.2, saturation=2.0) -> np.ndarray:
    gray = (rgb[..., 0] * 77 + rgb[..., 1] * 150 + rgb[..., 2] * 29) >> 8
    gray = gray[..., None].astype(np.float32)
    sat = np.clip((gray + (rgb - gray) * saturation).astype(np.int32), 0, 255)
    return np.clip((sat * brightness).astype(np.int32), 0, 255)


def fs_dither(rgb: np.ndarray) -> np.ndarray:
    """Floyd-Steinberg to palette indices, same integer maths as the firmware."""
    buf = rgb.astype(np.int32).copy()
    idx = np.zeros((H, W), dtype=np.uint8)
    pal = PALETTE
    for y in range(H):
        row = buf[y]
        nxt = buf[y + 1] if y + 1 < H else None
        for x in range(W):
            px = np.clip(row[x], 0, 255)
            d = ((pal - px) ** 2).sum(axis=1)
            i = int(d.argmin())
            idx[y, x] = i
            err = px - pal[i]
            if x + 1 < W:
                row[x + 1] += (err * 7) >> 4
            if nxt is not None:
                if x > 0:
                    nxt[x - 1] += (err * 3) >> 4
                nxt[x] += (err * 5) >> 4
                if x + 1 < W:
                    nxt[x + 1] += err >> 4
    return idx


def bmp_bytes(idx: np.ndarray) -> bytes:
    pix_bytes = W // 2 * H
    hdr = bytearray(HEADER_LEN)
    hdr[0:2] = b"BM"
    struct.pack_into("<I", hdr, 2, HEADER_LEN + pix_bytes)
    struct.pack_into("<I", hdr, 10, HEADER_LEN)
    struct.pack_into("<IiiHHIIiiII", hdr, 14,
                     40, W, H, 1, 4, 0, pix_bytes, 0, 0, 7, 0)
    for i, (r, g, b) in enumerate(PALETTE):
        hdr[54 + i * 4: 58 + i * 4] = bytes((b, g, r, 0))
    rows = idx[::-1]                                  # BMP is bottom-up
    packed = (rows[:, 0::2] << 4) | rows[:, 1::2]
    return bytes(hdr) + packed.astype(np.uint8).tobytes()


def main(src_dir: str, dst_dir: str) -> None:
    src, dst = Path(src_dir), Path(dst_dir)
    dst.mkdir(exist_ok=True)
    photos = sorted(p for p in src.iterdir()
                    if p.suffix.lower() in (".jpg", ".jpeg", ".png")
                    and not p.name.startswith("."))
    for n, p in enumerate(photos, 1):
        out = dst / (p.stem + ".bmp")
        print(f"[{n}/{len(photos)}] {p.name} -> {out.name}", flush=True)
        rgb = modulate(auto_level(load_cropped(p)))
        out.write_bytes(bmp_bytes(fs_dither(rgb)))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2])
