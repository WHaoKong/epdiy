#!/usr/bin/env python3
"""
EPDiy-Reader V1 PC Asset Generator (RBF1 4-bit Chinese Font + GBK->Unicode Table).

Usage examples:
  # Generate 28px/32px/40px 4-bit antialiased Chinese fonts + gbk2uni.bin into ./sd_assets/.reader/
  python gen_reader_assets.py --ttf "C:/Windows/Fonts/msyh.ttc" --sizes 28 32 40 --out ./sd_assets/.reader

  # Generate only the 48KB GBK->Unicode lookup table (no Pillow required)
  python gen_reader_assets.py --gbk-only --out ./sd_assets/.reader

Copy the generated `.reader/` directory directly to the root of your MicroSD card.
"""

import argparse
import pathlib
import struct
import sys

RBF1_MAGIC = b"RBF1"
RBF1_VERSION = 1
RBF1_HEADER_FMT = "<4sHBBHhhHIIII"  # 32 bytes
RBF1_ENTRY_FMT = "<IIHBBbbBB"       # 16 bytes


def generate_gbk_table(out_path: pathlib.Path) -> None:
    """Generate exact 48,132-byte GBK (lead 0x81..0xFE x trail 0x40..0xFE) -> UCS-2 LE table."""
    out_path.parent.mkdir(parents=True, exist_ok=True)
    buf = bytearray()
    mapped = 0
    for lead in range(0x81, 0xFF):
        for trail in range(0x40, 0xFF):
            if trail == 0x7F:
                buf += struct.pack("<H", 0)
                continue
            try:
                ch = bytes([lead, trail]).decode("gb18030")
                cp = ord(ch) if len(ch) == 1 and ord(ch) <= 0xFFFF else 0
            except UnicodeDecodeError:
                cp = 0
            if cp != 0:
                mapped += 1
            buf += struct.pack("<H", cp)
    out_path.write_bytes(buf)
    print(f"[OK] Wrote {out_path} ({len(buf)} bytes, {mapped} GBK mappings)")


def collect_codepoints(charset: str) -> list[int]:
    """Collect sorted unique Unicode codepoints for ASCII + CJK punctuation + Chinese charset."""
    cps: set[int] = set()
    # Basic ASCII printable
    cps.update(range(0x20, 0x7F))
    # Common Latin/Typographic punctuation
    cps.update([
        0x00A0, 0x00B7, 0x00D7, 0x2014, 0x2018, 0x2019, 0x201C, 0x201D,
        0x2022, 0x2026, 0x25A1, 0xFFFD,
    ])
    # CJK Symbols & Punctuation + Fullwidth Forms
    cps.update(range(0x3000, 0x3020))
    cps.update(range(0xFF01, 0xFF5F))

    if charset == "gb2312":
        # All 6,763 GB2312 Hanzi + symbols (~7,445 chars)
        for lead in range(0xA1, 0xF8):
            for trail in range(0xA1, 0xFF):
                try:
                    ch = bytes([lead, trail]).decode("gb2312")
                    if len(ch) == 1:
                        cps.add(ord(ch))
                except UnicodeDecodeError:
                    pass
    elif charset == "cjk":
        # Full CJK Unified Ideographs (U+4E00..U+9FFF, 20,992 Hanzi)
        cps.update(range(0x4E00, 0xA000))
    elif charset == "ascii":
        pass
    else:
        raise ValueError(f"Unknown charset: {charset}")

    return sorted(cps)


def pack_bitmap_4bpp(img) -> bytes:
    """Pack an 8-bit Pillow 'L' glyph bitmap into 4-bit (2 pixels/byte, high nibble left)."""
    w, h = img.size
    if w == 0 or h == 0:
        return b""
    px = img.tobytes()
    out = bytearray()
    for y in range(h):
        row = y * w
        for x in range(0, w, 2):
            hi = (px[row + x] + 8) >> 4
            if hi > 15:
                hi = 15
            if x + 1 < w:
                lo = (px[row + x + 1] + 8) >> 4
                if lo > 15:
                    lo = 15
            else:
                lo = 0
            out.append((hi << 4) | lo)
    return bytes(out)


def generate_rbf1(ttf_path: pathlib.Path, size: int, charset: str, out_path: pathlib.Path) -> None:
    try:
        from PIL import Image, ImageDraw, ImageFont
    except ImportError:
        print("ERROR: Pillow is required to build .rbf fonts. Install with: pip install pillow", file=sys.stderr)
        sys.exit(1)

    font = ImageFont.truetype(str(ttf_path), size=size)
    ascent, descent = font.getmetrics()
    # Store descent as negative value matching FreeType/epdiy convention
    descent_neg = -abs(int(descent))
    line_height = int(ascent + abs(descent))

    codepoints = collect_codepoints(charset)
    entries = []
    bitmaps = bytearray()

    for cp in codepoints:
        ch = chr(cp)
        adv = max(1, min(255, int(round(font.getlength(ch)))))
        if cp in (0x20, 0x00A0, 0x3000):
            entries.append((cp, len(bitmaps), 0, 0, 0, 0, 0, adv, 0))
            continue

        bbox = font.getbbox(ch, anchor="ls")
        if bbox is None:
            entries.append((cp, len(bitmaps), 0, 0, 0, 0, 0, adv, 0))
            continue

        x0, y0, x1, y1 = bbox
        w = x1 - x0
        h = y1 - y0
        if w <= 0 or h <= 0 or w > 255 or h > 255:
            entries.append((cp, len(bitmaps), 0, 0, 0, 0, 0, adv, 0))
            continue

        img = Image.new("L", (w, h), 0)
        draw = ImageDraw.Draw(img)
        draw.text((-x0, -y0), ch, font=font, fill=255, anchor="ls")
        data = pack_bitmap_4bpp(img)

        x_off = max(-128, min(127, int(x0)))
        # y0 is relative to baseline (negative = above baseline); RBF1 y_offset is upward-positive
        y_off = max(-128, min(127, int(-y0)))
        off = len(bitmaps)
        bitmaps += data
        entries.append((cp, off, len(data), w, h, x_off, y_off, adv, 0))

    header_size = struct.calcsize(RBF1_HEADER_FMT)
    entry_size = struct.calcsize(RBF1_ENTRY_FMT)
    assert header_size == 32 and entry_size == 16

    index_offset = header_size
    bitmap_offset = index_offset + len(entries) * entry_size

    header = struct.pack(
        RBF1_HEADER_FMT,
        RBF1_MAGIC,
        RBF1_VERSION,
        4,  # 4bpp antialiased
        0,
        size,
        int(ascent),
        descent_neg,
        line_height,
        len(entries),
        index_offset,
        bitmap_offset,
        0,
    )

    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("wb") as f:
        f.write(header)
        for e in entries:
            f.write(struct.pack(RBF1_ENTRY_FMT, *e))
        f.write(bitmaps)

    total_kb = out_path.stat().st_size / 1024.0
    print(f"[OK] Wrote {out_path} ({total_kb:.1f} KB, {len(entries)} glyphs, h={size}px, 4bpp)")


def main() -> None:
    ap = argparse.ArgumentParser(description="Generate EPDiy-Reader V1 RBF1 fonts & gbk2uni.bin")
    ap.add_argument("--ttf", type=pathlib.Path, help="Input TrueType/OpenType font (.ttf/.otf/.ttc)")
    ap.add_argument("--sizes", type=int, nargs="+", default=[28, 32, 40], help="Pixel sizes to generate")
    ap.add_argument(
        "--charset",
        choices=["ascii", "gb2312", "cjk"],
        default="gb2312",
        help="Character set: gb2312 (~7.4k chars, recommended) or cjk (~21k full Hanzi)",
    )
    ap.add_argument("--gbk-only", action="store_true", help="Only generate gbk2uni.bin")
    ap.add_argument("--out", type=pathlib.Path, default=pathlib.Path("sd_reader_assets/.reader"),
                    help="Output .reader directory to copy onto MicroSD root")
    args = ap.parse_args()

    generate_gbk_table(args.out / "gbk2uni.bin")

    if not args.gbk_only:
        if not args.ttf:
            ap.error("--ttf is required unless --gbk-only is specified")
        for sz in args.sizes:
            generate_rbf1(args.ttf, sz, args.charset, args.out / "fonts" / f"reader_{sz}.rbf")


if __name__ == "__main__":
    main()
