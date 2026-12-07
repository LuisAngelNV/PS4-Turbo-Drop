#!/usr/bin/env python3
"""Generates valid PS4 PKG artwork (icon0.png 512x512, pic0.png 1920x1080) using stdlib only."""

import struct
import zlib
from pathlib import Path


def _png_chunk(tag: bytes, payload: bytes) -> bytes:
    crc = zlib.crc32(tag + payload) & 0xFFFFFFFF
    return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", crc)


def write_png_rgba(path: Path, width: int, height: int, row_fn) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    raw = bytearray()
    for y in range(height):
        raw.append(0)  # filter type 0 (None)
        raw.extend(row_fn(y, width, height))

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    idat = zlib.compress(bytes(raw), level=6)
    png = b"\x89PNG\r\n\x1a\n" + _png_chunk(b"IHDR", ihdr) + _png_chunk(b"IDAT", idat) + _png_chunk(b"IEND", b"")
    path.write_bytes(png)
    print(f"Generated {path} ({width}x{height}, {len(png)} bytes)")


def _icon_row(y: int, w: int, h: int) -> bytes:
    row = bytearray(w * 4)
    for x in range(w):
        # PlayStation-inspired deep blue to cyan gradient + crisp inner frame
        r = int(10 + (x / w) * 14)
        g = int(20 + (y / h) * 85)
        b = int(60 + ((x + y) / (w + h)) * 185)
        if 24 <= x < w - 24 and 24 <= y < h - 24:
            if x < 34 or x >= w - 34 or y < 34 or y >= h - 34:
                r, g, b = 0, 194, 255
        # Simple geometric 'TD' monogram in center
        cx, cy = x - w // 2, y - h // 2
        if -90 <= cy <= 90:
            # 'T' on the left (-120..-20)
            if (-120 <= cx <= -20 and -90 <= cy <= -62) or (-84 <= cx <= -56 and -90 <= cy <= 90):
                r, g, b = 238, 243, 255
            # 'D' on the right (15..115)
            if 15 <= cx <= 43 and -90 <= cy <= 90:
                r, g, b = 0, 194, 255
            if 43 <= cx <= 95 and (-90 <= cy <= -62 or 62 <= cy <= 90):
                r, g, b = 0, 194, 255
            if 87 <= cx <= 115 and -70 <= cy <= 70:
                r, g, b = 0, 194, 255
        off = x * 4
        row[off] = r
        row[off + 1] = g
        row[off + 2] = b
        row[off + 3] = 255
    return bytes(row)


def _pic_row(y: int, w: int, h: int) -> bytes:
    # Fast per-scanline gradient (minimal memory/CPU for 1920x1080)
    t = y / max(1, h - 1)
    r = int(11 + t * 12)
    g = int(16 + t * 24)
    b = int(32 + t * 48)
    return bytes((r, g, b, 255)) * w


def main() -> None:
    root = Path(__file__).resolve().parent.parent
    pkg_dir = root / "ps4_app" / "pkg"
    write_png_rgba(pkg_dir / "icon0.png", 512, 512, _icon_row)
    write_png_rgba(pkg_dir / "pic0.png", 1920, 1080, _pic_row)


if __name__ == "__main__":
    main()
