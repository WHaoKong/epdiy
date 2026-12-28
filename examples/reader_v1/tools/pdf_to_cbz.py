#!/usr/bin/env python3
"""
Convert any PDF (papers, textbooks, scanned books, manga) into a crisp
1072x1448 (ED060KC1 / ED060KD1 300 PPI Portrait) auto-cropped CBZ archive
for instant, battery-friendly reading on EPDiy-Reader V1.

Dependencies:
  pip install pymupdf pillow

Usage:
  python pdf_to_cbz.py book.pdf --out book.cbz
  python pdf_to_cbz.py paper.pdf --no-crop --quality 85
"""

import argparse
import io
import pathlib
import sys
import zipfile


def autocrop_whitespace(img, pad_px: int = 18, threshold: int = 242):
    """Trim uniform white margins around a grayscale PIL image while keeping pad_px border."""
    from PIL import ImageOps

    # Invert so ink pixels are bright, mask faint background noise below (255 - threshold)
    inv = ImageOps.invert(img)
    mask = inv.point(lambda v: 255 if v > (255 - threshold) else 0)
    bbox = mask.getbbox()
    if bbox is None:
        return img
    x0, y0, x1, y1 = bbox
    w, h = img.size
    x0 = max(0, x0 - pad_px)
    y0 = max(0, y0 - pad_px)
    x1 = min(w, x1 + pad_px)
    y1 = min(h, y1 + pad_px)
    if (x1 - x0) < w * 0.15 or (y1 - y0) < h * 0.15:
        return img
    return img.crop((x0, y0, x1, y1))


def convert_pdf_to_cbz(
    pdf_path: pathlib.Path,
    out_cbz: pathlib.Path,
    width: int,
    height: int,
    crop: bool,
    quality: int,
    dpi: int,
) -> None:
    try:
        import fitz  # PyMuPDF
        from PIL import Image, ImageOps
    except ImportError:
        print("ERROR: Install dependencies first: pip install pymupdf pillow", file=sys.stderr)
        sys.exit(1)

    doc = fitz.open(str(pdf_path))
    total = len(doc)
    out_cbz.parent.mkdir(parents=True, exist_ok=True)

    # Note: ESP32-S3 ROM tjpgd requires Baseline Sequential JPEG (progressive=False)
    with zipfile.ZipFile(out_cbz, "w", compression=zipfile.ZIP_STORED) as zf:
        for i in range(total):
            page = doc[i]
            pix = page.get_pixmap(dpi=dpi, colorspace=fitz.csGRAY, alpha=False)
            img = Image.frombytes("L", [pix.width, pix.height], pix.samples)
            if crop:
                img = autocrop_whitespace(img)
            img = ImageOps.contain(img, (width, height), method=Image.Resampling.LANCZOS)

            buf = io.BytesIO()
            img.save(buf, format="JPEG", quality=quality, progressive=False, optimize=False)
            zf.writestr(f"page_{i + 1:04d}.jpg", buf.getvalue())
            if (i + 1) % 25 == 0 or (i + 1) == total:
                print(f"  Rendered {i + 1}/{total} pages...")

    doc.close()
    mb = out_cbz.stat().st_size / (1024.0 * 1024.0)
    print(f"[OK] Created {out_cbz} ({total} pages, {mb:.2f} MB, baseline JPEG for ROM tjpgd)")


def main() -> None:
    ap = argparse.ArgumentParser(description="Convert PDF -> 1072x1448 CBZ for EPDiy-Reader V1")
    ap.add_argument("pdf", type=pathlib.Path, help="Input PDF file")
    ap.add_argument("--out", type=pathlib.Path, help="Output .cbz path (default: <pdf_stem>.cbz)")
    ap.add_argument("--width", type=int, default=1072, help="Target width (default 1072)")
    ap.add_argument("--height", type=int, default=1380, help="Target height (default 1380)")
    ap.add_argument("--dpi", type=int, default=260, help="PDF raster DPI before resize (default 260)")
    ap.add_argument("--quality", type=int, default=82, help="Baseline JPEG quality (default 82)")
    ap.add_argument("--no-crop", action="store_true", help="Disable automatic white-margin cropping")
    args = ap.parse_args()

    out_cbz = args.out if args.out else args.pdf.with_suffix(".cbz")
    convert_pdf_to_cbz(
        args.pdf, out_cbz, args.width, args.height, not args.no_crop, args.quality, args.dpi
    )


if __name__ == "__main__":
    main()
