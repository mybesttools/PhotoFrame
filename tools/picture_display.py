#!/usr/bin/env python3
"""
picture_display.py – Batch-convert JPEG photos for the 7-color ePaper frame.

Pipeline per image
------------------
  original/foo.jpg
    → ImageMagick dither + resize → dithered/<n>.bmp   (4-bpp, Floyd-Steinberg)
    → convert_bmp.py nibble remap → converted/<n>.bmp  (Waveshare-ready)

The converted BMPs are copied to the SD card root as 0.bmp, 1.bmp, …
After copying, create /anzahl.txt on the SD card containing the total count
as a zero-padded 5-digit string, e.g. "00732".

Requirements
------------
  pip install numpy
  brew install imagemagick   # macOS
  sudo apt install imagemagick  # Debian/Ubuntu/Raspberry Pi OS

Files expected in the same directory as this script
----------------------------------------------------
  eink-7color.png   – calibration palette image (7 solid colour patches)
  tools/convert_bmp.py  (imported automatically via sys.path)

Usage
-----
  python3 picture_display.py [--src original] [--out converted]

Directory layout created automatically
---------------------------------------
  dithered/   intermediate dithered BMPs (can be deleted afterwards)
  converted/  final Waveshare-ready BMPs to copy to the SD card
"""

import argparse
import os
import sys

# Allow running from project root or from tools/ directory
_here = os.path.dirname(os.path.abspath(__file__))
for _candidate in (_here, os.path.join(_here, "..", "tools")):
    if os.path.isfile(os.path.join(_candidate, "convert_bmp.py")):
        sys.path.insert(0, _candidate)
        break

from convert_bmp import convert_bmp  # noqa: E402

# ── ImageMagick command template ──────────────────────────────────────────
# Adjustable parameters:
#   -modulate 120,200   brightness 120 %, saturation 200 % (compensates
#                       for the display's limited colour gamut)
#   dither:diffusion-amount=75%  Floyd-Steinberg spread strength
#   -resize 600x448^    cover the full display area, then crop to exact size
IMAGEMAGICK_CMD = (
    "convert {src}"
    " -channel luminance -auto-level"
    " -modulate 120,200"
    " -gravity center -resize 600x448^ -extent 600x448"
    " -background white"
    " -dither FloydSteinberg"
    " -define dither:diffusion-amount=75%"
    " -remap {palette}"
    " -depth 4 -type Palette"
    " BMP3:{dst}"
)


def dither_image(src: str, dst_dithered: str, palette: str) -> None:
    cmd = IMAGEMAGICK_CMD.format(
        src=f"'{src}'",
        palette=f"'{palette}'",
        dst=dst_dithered,
    )
    ret = os.system(cmd)
    if ret != 0:
        print(f"  [WARN] ImageMagick returned {ret} for {src}")


def process_all(src_dir: str, out_dir: str, palette: str) -> int:
    dithered_dir = os.path.join(os.path.dirname(out_dir), "dithered")
    os.makedirs(dithered_dir, exist_ok=True)
    os.makedirs(out_dir,      exist_ok=True)

    images = sorted(
        f for f in os.listdir(src_dir) if f.lower().endswith(".jpg")
    )
    total = len(images)
    if total == 0:
        print(f"No JPEG files found in '{src_dir}'.")
        return 0

    print(f"Found {total} image(s) in '{src_dir}'.")

    for n, filename in enumerate(images):
        src_path      = os.path.join(src_dir,     filename)
        dithered_path = os.path.join(dithered_dir, f"{n}.bmp")
        converted_path = os.path.join(out_dir,    f"{n}.bmp")

        print(f"  [{n + 1}/{total}] {filename}")
        dither_image(src_path, dithered_path, palette)
        convert_bmp(dithered_path, converted_path)

    return total


def write_count_file(out_dir: str, count: int) -> None:
    count_file = os.path.join(out_dir, "anzahl.txt")
    with open(count_file, "w") as f:
        f.write(f"{count:05d}")
    print(f"\nWrote image count ({count:05d}) to '{count_file}'.")
    print("Copy that file to the SD card root as /anzahl.txt.")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--src", default="original",
        help="Folder containing source JPEG files (default: original/)",
    )
    parser.add_argument(
        "--out", default="converted",
        help="Output folder for Waveshare-ready BMPs (default: converted/)",
    )
    parser.add_argument(
        "--palette", default="eink-7color.png",
        help="ImageMagick calibration palette (default: eink-7color.png)",
    )
    args = parser.parse_args()

    palette = args.palette
    if not os.path.isfile(palette):
        # Try finding it relative to this script
        candidate = os.path.join(_here, palette)
        if os.path.isfile(candidate):
            palette = candidate
        else:
            sys.exit(
                f"Palette file '{args.palette}' not found.\n"
                "Download it from the Make magazine article resources."
            )

    count = process_all(args.src, args.out, palette)
    if count > 0:
        write_count_file(args.out, count)
        print(
            f"\nDone.  Copy the {count} BMP files from '{args.out}/' "
            "and anzahl.txt to the root of your FAT32-formatted SD card."
        )


if __name__ == "__main__":
    main()
