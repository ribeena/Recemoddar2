#!/usr/bin/env python3
"""Pack a numbered frame series into one sheet + *.sequence.json.

Some retail animations are a numbered file series rather than one image. The
water layer is bmp/umi/umi_00000.bmp .. umi_00029.bmp (stage `waterfile:` plus
`wateranimnum:`), 30 separate 64x64 files. Recemoddar2 can serve that series
from one authored sheet described by a `*.sequence.json` beside it.

This tool builds the starter pair from the retail frames (or any numbered
series), so a mod can ship one PNG and repaint it:

    python tools/umi_pack.py "<extracted>/bmp/umi" \
        --out-dir "<game>/mods/bmp/umi" --name umi

Writes:
    umi_sheet.png        30 cells, 6 x 5 by default
    umi.sequence.json    { "pattern": "bmp/umi/umi_%05d", "sheet": ... }

Then the game's requests for bmp/umi/umi_00007 resolve to cell 7 of the sheet;
no individual frame files are needed. Point-sampling stays as before.

No Pillow or numpy: the reader handles uncompressed 24/32-bit BMPs and the
writer emits a normal RGBA PNG, so this runs on a stock Python install.
"""

import argparse
import glob
import json
import os
import re
import struct
import sys
import zlib

PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"


# ---------------------------------------------------------------------------
# BMP reader (uncompressed 24/32-bit, either row order)
# ---------------------------------------------------------------------------

def read_bmp(path):
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 54 or data[0:2] != b"BM":
        raise ValueError("%s: not a BMP" % path)
    off_bits = struct.unpack_from("<I", data, 10)[0]
    header_size = struct.unpack_from("<I", data, 14)[0]
    if header_size < 40:
        raise ValueError("%s: unsupported BMP header (%d)" % (path, header_size))
    width = struct.unpack_from("<i", data, 18)[0]
    height = struct.unpack_from("<i", data, 22)[0]
    bpp = struct.unpack_from("<H", data, 28)[0]
    compression = struct.unpack_from("<I", data, 30)[0]
    if bpp not in (24, 32) or compression != 0:
        raise ValueError("%s: expected uncompressed 24/32-bit BMP" % path)
    if width <= 0 or height == 0:
        raise ValueError("%s: invalid dimensions" % path)

    top_down = height < 0
    height = abs(height)
    bytes_per_pixel = bpp // 8
    row_size = ((width * bytes_per_pixel + 3) // 4) * 4
    rgba = bytearray(width * height * 4)

    for y in range(height):
        src_y = y if top_down else (height - 1 - y)
        row = off_bits + src_y * row_size
        dst = y * width * 4
        for x in range(width):
            o = row + x * bytes_per_pixel
            b = data[o]
            g = data[o + 1]
            r = data[o + 2]
            a = data[o + 3] if bytes_per_pixel == 4 else 255
            rgba[dst + x * 4:dst + x * 4 + 4] = bytes((r, g, b, a))

    # BI_RGB 32-bit BMPs often leave the fourth byte as 0; treat an all-zero
    # plane as opaque rather than fully transparent.
    if bytes_per_pixel == 4 and not any(rgba[3::4]):
        rgba[3::4] = b"\xff" * (width * height)
    return width, height, rgba


# ---------------------------------------------------------------------------
# PNG writer (RGBA, filter 0)
# ---------------------------------------------------------------------------

def _chunk(tag, payload):
    return (struct.pack(">I", len(payload)) + tag + payload +
            struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF))


def write_png(path, width, height, rgba):
    stride = width * 4
    raw = bytearray()
    for y in range(height):
        raw.append(0)  # filter: none
        raw += rgba[y * stride:(y + 1) * stride]
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    with open(path, "wb") as f:
        f.write(PNG_SIGNATURE)
        f.write(_chunk(b"IHDR", ihdr))
        f.write(_chunk(b"IDAT", zlib.compress(bytes(raw), 9)))
        f.write(_chunk(b"IEND", b""))


# ---------------------------------------------------------------------------
# Frame discovery and packing
# ---------------------------------------------------------------------------

def frame_number(path):
    stem = os.path.splitext(os.path.basename(path))[0]
    match = re.search(r"(\d+)$", stem)
    if not match:
        raise ValueError("%s: no trailing frame number" % path)
    return int(match.group(1))


def collect_frames(directory, pattern):
    files = glob.glob(os.path.join(directory, pattern))
    if not files:
        raise SystemExit("no files matching %s in %s" % (pattern, directory))
    numbered = sorted((frame_number(p), p) for p in files)
    indices = [n for n, _ in numbered]
    if len(set(indices)) != len(indices):
        raise SystemExit("duplicate frame numbers in %s" % directory)
    if indices[0] != 0:
        raise SystemExit("frames must start at 0 (found %d)" % indices[0])
    if indices != list(range(len(indices))):
        missing = sorted(set(range(indices[-1] + 1)) - set(indices))
        raise SystemExit("missing frame numbers: %s" % missing)
    return [p for _, p in numbered]


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("frames_dir", help="directory holding the numbered frames")
    ap.add_argument("--pattern", default="*.bmp",
                    help="glob for the frames (default: *.bmp)")
    ap.add_argument("--cols", type=int, default=6,
                    help="sheet columns (default: 6)")
    ap.add_argument("--order", choices=("row", "column"), default="row",
                    help="cell order in the sheet (default: row)")
    ap.add_argument("--asset-pattern", default="bmp/umi/umi_%05d",
                    help="asset stem pattern the game requests (default: bmp/umi/umi_%%05d)")
    ap.add_argument("--name", default="umi",
                    help="output base name (default: umi)")
    ap.add_argument("--out-dir", default="overrides/bmp/umi",
                    help="output directory (default: overrides/bmp/umi)")
    args = ap.parse_args()

    if args.cols <= 0:
        raise SystemExit("--cols must be positive")
    files = collect_frames(args.frames_dir, args.pattern)
    count = len(files)

    frames = []
    cell_w = cell_h = 0
    for path in files:
        w, h, rgba = read_bmp(path)
        if cell_w == 0:
            cell_w, cell_h = w, h
        elif (w, h) != (cell_w, cell_h):
            raise SystemExit("%s is %dx%d, expected %dx%d (all frames must match)"
                             % (path, w, h, cell_w, cell_h))
        frames.append(rgba)

    rows = (count + args.cols - 1) // args.cols
    sheet_w = cell_w * args.cols
    sheet_h = cell_h * rows
    sheet = bytearray(sheet_w * sheet_h * 4)

    for index, rgba in enumerate(frames):
        if args.order == "row":
            col, row = index % args.cols, index // args.cols
        else:
            col, row = index // rows, index % rows
        x0, y0 = col * cell_w, row * cell_h
        for y in range(cell_h):
            src = y * cell_w * 4
            dst = ((y0 + y) * sheet_w + x0) * 4
            sheet[dst:dst + cell_w * 4] = rgba[src:src + cell_w * 4]

    os.makedirs(args.out_dir, exist_ok=True)
    sheet_name = args.name + "_sheet.png"
    sheet_path = os.path.join(args.out_dir, sheet_name)
    manifest_path = os.path.join(args.out_dir, args.name + ".sequence.json")

    write_png(sheet_path, sheet_w, sheet_h, sheet)

    manifest = {
        "pattern": args.asset_pattern,
        "sheet": sheet_name,
        "frames": count,
        "grid": [args.cols, rows],
        "order": args.order,
    }
    with open(manifest_path, "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")

    print("packed %d frames %dx%d -> %dx%d sheet" %
          (count, cell_w, cell_h, sheet_w, sheet_h))
    print("  sheet   : %s" % sheet_path)
    print("  manifest: %s" % manifest_path)
    print("Cell size %dx%d; the game still gets %d separate textures."
          % (cell_w, cell_h, count))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError) as exc:
        sys.exit("umi_pack: %s" % exc)
