"""
convert_bmp.py – Fixes the color-index nibble order in a 4-bpp BMP file so
that the Waveshare 7-color ACeP display receives the correct color indices.

Background
----------
ImageMagick's BMP3 palette output uses a different color-index mapping than
the one the Waveshare display hardware expects.  This script rearranges the
nibble values in the pixel data, leaving the 118-byte BMP header intact.

ImageMagick → Waveshare color index remapping
  IM 0x1 → WS 0x4  (white → red slot)
  IM 0x3 → WS 0x6  (blue  → orange slot)
  IM 0x4 → WS 0x5  (red   → yellow slot)
  IM 0x5 → WS 0x3  (yellow→ blue slot)
  IM 0x6 → WS 0x1  (orange→ white slot)
  (0x0 and 0x2 are unchanged – black and green)

After this remapping the nibble values in the file are the native ACeP
color indices:  0=black  1=white  2=green  3=blue  4=red  5=yellow  6=orange

Usage
-----
    from convert_bmp import convert_bmp
    convert_bmp("dithered/42.bmp", "converted/42.bmp")
"""

import numpy as np


# Raw byte → split into [high-nibble, low-nibble]
def _split_byte(b: int) -> list[int]:
    return [(b >> 4) & 0x0F, b & 0x0F]


def convert_bmp(filename: str, outfile: str, headerlength: int = 118) -> None:
    """Re-map color nibbles in *filename* and write the result to *outfile*."""
    with open(filename, "rb") as f:
        data = f.read()

    header = list(data[:headerlength])
    raw    = data[headerlength:]

    # Expand each byte into two nibbles stored as hex strings so NumPy can
    # do vectorised equality comparisons without integer overflow issues.
    nibbles = np.array(
        [[hex(n) for n in _split_byte(b)] for b in raw],
        dtype=object,
    )

    result = nibbles.copy()
    result[nibbles == "0x1"] = "0x4"
    result[nibbles == "0x3"] = "0x6"
    result[nibbles == "0x4"] = "0x5"
    result[nibbles == "0x5"] = "0x3"
    result[nibbles == "0x6"] = "0x1"
    # 0x0 (black) and 0x2 (green) are unchanged.

    # Pack nibble pairs back into bytes
    packed = [
        int(f"{row[0][-1]}{row[1][-1]}", 16)
        for row in result.tolist()
    ]

    with open(outfile, "wb") as f:
        f.write(bytearray(header + packed))
