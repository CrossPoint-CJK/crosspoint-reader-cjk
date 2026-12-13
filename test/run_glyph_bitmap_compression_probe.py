#!/usr/bin/env python3
"""Probe how far SD-font glyph bitmaps compress, to decide whether caching a page helps (T24).

Builds real .cpfont glyph bitmaps with lib/EpdFont/scripts/fontconvert_sdcard.py and
measures them, so the numbers describe the bytes the reader actually reads from SD:

    120 CJK ideographs (U+4E00..U+4E77), one style, 8/10/12 pt, 2 bits per pixel

The probes are generated into a temporary directory on every run (no font binaries are
committed: .gitignore excludes *.cpfont). Needs freetype-py and fonttools, the same
dependencies lib/EpdFont/scripts/requirements.txt already lists for font generation.
Pass --fixture-dir to keep the generated probes somewhere, e.g. to add sizes.
"""

import argparse
import math
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GENERATOR = ROOT / "lib" / "EpdFont" / "scripts" / "fontconvert_sdcard.py"
SOURCE_FONT = ROOT / "fonts" / "思源黑体-Bold.otf"
GLYPH_INTERVAL = "(0x4E00-0x4E77)"
SIZES = (8, 10, 12)
PAGE_GLYPHS = 109  # measured on device: 109 glyph slots per CJK page
HEAP_BUDGET_KB = (12, 20)


def decode_bitmaps(path: Path) -> list[tuple[int, int, bytes]]:
    """Return (width, height, packed 2bpp stream) for every glyph in a .cpfont."""
    data = path.read_bytes()
    magic, _version, _flags, style_count, _reserved = struct.unpack_from("<8sHHB19s", data, 0)
    if magic[:6] != b"CPFONT":
        raise SystemExit(f"not a .cpfont file: {path}")
    glyphs = []
    for index in range(style_count):
        (style_id, interval_count, glyph_count, _advance_y, _asc, _desc, _kl, _kr, _klc, _krc, _lig,
         data_offset) = struct.unpack_from("<B3xIIBhhHHBBBI4x", data, 32 + 32 * index)
        if style_id != 0:
            continue
        glyph_base = data_offset + 12 * interval_count
        # Section order: intervals, glyphs, kern-left, kern-right, kern-matrix, ligatures, bitmaps.
        bitmap_base = glyph_base + 16 * glyph_count + 3 * _kl + 3 * _kr + _klc * _krc + 8 * _lig
        for g in range(glyph_count):
            width, height, _advance, _left, _top, length, offset = struct.unpack_from(
                "<BBHhhH2xI", data, glyph_base + 16 * g)
            packed = data[bitmap_base + offset : bitmap_base + offset + length]
            glyphs.append((width, height, packed))
    return glyphs


def packbits_length(payload: bytes) -> int:
    """Apple PackBits size: runs of 2..128 repeat, else literal blocks of up to 128."""
    size = 0
    index = 0
    length = len(payload)
    while index < length:
        run = 1
        while index + run < length and payload[index + run] == payload[index] and run < 128:
            run += 1
        if run >= 2:
            size += 2
            index += run
        else:
            start = index
            while index < length and index - start < 128:
                if index + 1 < length and payload[index] == payload[index + 1]:
                    break
                index += 1
            size += 1 + (index - start)
    return size


def bitplane_length(width: int, height: int, packed: bytes) -> int:
    """Split 2bpp into two 1-bit planes (4 pixels per byte, flat) and PackBits each."""
    pixels = width * height
    planes = [bytearray((pixels + 7) // 8), bytearray((pixels + 7) // 8)]
    for i in range(pixels):
        byte = packed[i // 4]
        value = (byte >> (6 - 2 * (i % 4))) & 0x3
        for bit in (1, 0):
            if (value >> bit) & 1:
                planes[bit][i // 8] |= 1 << (7 - i % 8)
    return sum(packbits_length(bytes(plane)) for plane in planes) + 1  # +1: 1-bit flag


def one_bit_length(width: int, height: int, packed: bytes) -> int:
    """Lossy fallback: threshold the 2bpp stream to 1bpp (drops antialiasing), then PackBits."""
    pixels = width * height
    plane = bytearray((pixels + 7) // 8)
    for i in range(pixels):
        if ((packed[i // 4] >> (6 - 2 * (i % 4))) & 0x3) >= 2:
            plane[i // 8] |= 1 << (7 - i % 8)
    return packbits_length(bytes(plane))


def unpack(packed: bytes, width: int, height: int) -> list[int]:
    return [(packed[i // 4] >> (6 - 2 * (i % 4))) & 0x3 for i in range(width * height)]


def pack(pixels: list[int], width: int, height: int) -> bytes:
    out = bytearray((width * height + 3) // 4)
    for i, value in enumerate(pixels):
        out[i // 4] |= value << (6 - 2 * (i % 4))
    return bytes(out)


def trim_bbox(packed: bytes, width: int, height: int) -> tuple[int, int, bytes]:
    """Lossless crop of empty rows/columns; drawing offsets absorb the new origin."""
    pixels = unpack(packed, width, height)
    columns = [x for x in range(width) if any(pixels[y * width + x] for y in range(height))]
    rows = [y for y in range(height) if any(pixels[y * width : (y + 1) * width])]
    if not columns or not rows:
        return 0, 0, b""
    x0, x1, y0, y1 = columns[0], columns[-1], rows[0], rows[-1]
    cropped = [pixels[y * width + x] for y in range(y0, y1 + 1) for x in range(x0, x1 + 1)]
    return x1 - x0 + 1, y1 - y0 + 1, pack(cropped, x1 - x0 + 1, y1 - y0 + 1)


def entropy_bounds(glyphs: list[tuple[int, int, bytes]]) -> tuple[float, float]:
    """Upper bound for any lossless coder: 8/H0 and 8/H1 (H1 conditions on the previous byte)."""
    stream = b"".join(packed for _, _, packed in glyphs)
    if not stream:
        return 1.0, 1.0
    counts = [0] * 256
    pairs = {}
    previous = -1
    for byte in stream:
        counts[byte] += 1
        if previous >= 0:
            pairs[(previous, byte)] = pairs.get((previous, byte), 0) + 1
        previous = byte
    total = len(stream)
    h0 = -sum((c / total) * math.log2(c / total) for c in counts if c)
    h1 = 0.0
    for (context, _), count in pairs.items():
        context_total = sum(v for (c, _), v in pairs.items() if c == context)
        h1 -= (count / total) * math.log2(count / context_total)
    return (8 / h0 if h0 else 1.0), (8 / h1 if h1 else 1.0)


def measure(glyphs: list[tuple[int, int, bytes]]) -> dict[str, float]:
    raw = sum(len(packed) for _, _, packed in glyphs)
    rle = sum(packbits_length(packed) for _, _, packed in glyphs)
    planes = sum(bitplane_length(w, h, packed) for w, h, packed in glyphs)
    trimmed = 0
    trimmed_rle = 0
    one_bit = 0
    for width, height, packed in glyphs:
        _new_w, _new_h, cropped = trim_bbox(packed, width, height)
        trimmed += len(cropped) + 2  # +2: bbox origin delta, one byte each
        trimmed_rle += packbits_length(cropped) + 2
        one_bit += one_bit_length(width, height, packed)
    count = len(glyphs)
    h0_bound, h1_bound = entropy_bounds(glyphs)
    return {
        "glyphs": count,
        "raw": raw,
        "raw_per_glyph": raw / count,
        "rle": rle,
        "planes": planes,
        "trimmed": trimmed,
        "trimmed_rle": trimmed_rle,
        "one_bit": one_bit,
        "h0": h0_bound,
        "h1": h1_bound,
    }


def regenerate(fixtures: Path, sizes: tuple[int, ...], font: Path) -> None:
    try:
        import fontTools  # noqa: F401
        import freetype  # noqa: F401
    except ImportError:
        raise SystemExit("probe needs freetype-py and fonttools (see lib/EpdFont/scripts/requirements.txt)")
    fixtures.mkdir(parents=True, exist_ok=True)
    command = [sys.executable, str(GENERATOR), "--intervals", GLYPH_INTERVAL, "--sizes",
               ",".join(map(str, sizes)), "--style", "regular", str(font), "--name", "ProbeCJK",
               "--output-dir", str(fixtures)]
    subprocess.run(command, check=True, cwd=ROOT)
    for size in sizes:
        (fixtures / f"ProbeCJK_{size}.cpfont").replace(fixtures / f"cjk_{size}pt.cpfont")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fixture-dir", type=Path, help="keep the generated .cpfont probes in this directory")
    parser.add_argument("--sizes", default=",".join(map(str, SIZES)), help="comma-separated point sizes")
    parser.add_argument("--font", type=Path, default=SOURCE_FONT,
                        help="source font; must cover the probe interval (default: the full Source Han Sans Bold)")
    args = parser.parse_args()
    sizes = tuple(int(size) for size in args.sizes.split(","))
    if args.fixture_dir is not None:
        regenerate(args.fixture_dir, sizes, args.font)
        return report(args.fixture_dir, sizes)
    with tempfile.TemporaryDirectory(prefix="glyph-probe-") as tmp:
        regenerate(Path(tmp), sizes, args.font)
        return report(Path(tmp), sizes)


def report(fixtures: Path, sizes: tuple[int, ...]) -> int:
    rows = []
    for size in sizes:
        path = fixtures / f"cjk_{size}pt.cpfont"
        if not path.is_file():
            raise SystemExit(f"missing fixture {path}")
        rows.append((size, measure(decode_bitmaps(path))))

    print("| size | glyphs | raw B | mean B/glyph | RLE | ratio | bit-planes | ratio | trim | ratio | trim+RLE | ratio |"
          " 1-bit RLE (lossy) | ratio | order-0 bound | order-1 bound |")
    print("| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"
          " ---: | ---: |")
    for size, m in rows:
        raw = m["raw"]
        print(f"| {size}pt | {m['glyphs']:.0f} | {raw:.0f} | {m['raw_per_glyph']:.1f} | {m['rle']:.0f} | "
              f"{raw / m['rle']:.2f}x | {m['planes']:.0f} | {raw / m['planes']:.2f}x | {m['trimmed']:.0f} | "
              f"{raw / m['trimmed']:.2f}x | {m['trimmed_rle']:.0f} | {raw / m['trimmed_rle']:.2f}x | "
              f"{m['one_bit']:.0f} | {raw / m['one_bit']:.2f}x | {m['h0']:.2f}x | {m['h1']:.2f}x |")

    print()
    print("| size | one page raw (109 glyphs) | best method | one page compressed | fits 12 KB? | fits 20 KB? |")
    print("| ---: | ---: | --- | ---: | :---: | :---: |")
    for size, m in rows:
        best_name, best = min(
            (("RLE", m["rle"]), ("bit-planes", m["planes"]), ("trim", m["trimmed"]), ("trim+RLE", m["trimmed_rle"])),
            key=lambda pair: pair[1],
        )
        raw_page = m["raw_per_glyph"] * PAGE_GLYPHS
        page = best / m["glyphs"] * PAGE_GLYPHS
        print(f"| {size}pt | {raw_page / 1024:.1f} KB | {best_name} | {page / 1024:.1f} KB | "
              f"{'yes' if page <= 12 * 1024 else 'no'} | {'yes' if page <= 20 * 1024 else 'no'} |")

    print()
    print("Decode cost model (160 MHz ESP32-C3, ~1 CPI on this path):")
    print("- trim: no decode work -- each glyph keeps its own origin, only 2 metadata bytes are added.")
    biggest = rows[-1]
    for size, m in rows:
        print(f"- {size}pt: trim saves {m['raw'] - m['trimmed']} B of SD reads ({m['raw'] / max(m['trimmed'], 1):.2f}x); "
              f"RLE saves {m['raw'] - m['rle']} B ({m['raw'] / m['rle']:.2f}x)")
    page_bytes = biggest[1]["trimmed_rle"] / biggest[1]["glyphs"] * PAGE_GLYPHS
    print(f"- RLE decode: ~3 ops/output byte -> ~{page_bytes * 3 / 160:.0f} us for a {PAGE_GLYPHS}-glyph "
          f"{biggest[0]}pt page at 160 MHz (SD read of the same bytes is far slower).")
    print(f"- bit-plane decode: ~8 ops/output byte -> ~{page_bytes * 8 / 160:.0f} us for the same page.")
    print()
    lossless = max(m["raw"] / min(m["rle"], m["planes"], m["trimmed"], m["trimmed_rle"]) for _, m in rows)
    bound = max(m["h1"] for _, m in rows)
    lossy = max(m["raw"] / m["one_bit"] for _, m in rows)
    print(f"Lossless best ratio: {lossless:.2f}x. Entropy bound for any lossless coder: {bound:.2f}x. "
          f"Lossy 1-bit ratio: {lossy:.2f}x (antialiasing dropped).")
    if lossless < 1.6:
        print(f"VERDICT: not worth it for simple lossless schemes -- best {lossless:.2f}x is below 1.6x, so a "
              f"{HEAP_BUDGET_KB[0]}-{HEAP_BUDGET_KB[1]} KB page budget still cannot hold the glyphs.")
        print(f"Only a context-modelled entropy coder could approach the {bound:.2f}x bound; that is a new codec "
              f"(model tables + range coder), not a tweak, and has to be scoped separately.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
