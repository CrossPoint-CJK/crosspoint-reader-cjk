#!/usr/bin/env python3
"""Probe how far SD-font glyph bitmaps compress, to decide whether caching a page helps (T24).

Builds real .cpfont glyph bitmaps with lib/EpdFont/scripts/fontconvert_sdcard.py and
measures them, so the numbers describe the bytes the reader actually reads from SD:

    120 CJK ideographs (U+4E00..U+4E77), one style, 8/10/12 pt, 2 bits per pixel

Every lossless scheme is really encoded and decoded, and the decoded pixels are compared
with the original glyph byte for byte; only verified schemes are used for the page table.
The 1-bit scheme is lossy and is reported separately with its pixel damage.

Probes are generated into a temporary directory on every run (no font binaries are
committed: .gitignore excludes *.cpfont). Needs freetype-py and fonttools, the same
dependencies lib/EpdFont/scripts/requirements.txt already lists for font generation.
Pass --fixture-dir to keep the generated probes, --sizes/--font to change the sample.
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


# --- PackBits, encode and decode ------------------------------------------------


def packbits_encode(payload: bytes) -> bytes:
    """Apple PackBits: runs of 2..128 repeats, otherwise literal blocks of up to 128."""
    out = bytearray()
    index = 0
    length = len(payload)
    while index < length:
        run = 1
        while index + run < length and payload[index + run] == payload[index] and run < 128:
            run += 1
        if run >= 2:
            out.append(257 - run)
            out.append(payload[index])
            index += run
            continue
        start = index
        while index < length and index - start < 128:
            if index + 1 < length and payload[index] == payload[index + 1]:
                break
            index += 1
        out.append(index - start - 1)
        out += payload[start:index]
    return bytes(out)


def packbits_decode(stream: bytes) -> bytes:
    out = bytearray()
    index = 0
    while index < len(stream):
        control = stream[index]
        index += 1
        if control < 128:
            count = control + 1
            out += stream[index : index + count]
            index += count
        elif control > 128:
            out += bytes([stream[index]]) * (257 - control)
            index += 1
        else:
            raise ValueError("PackBits no-op marker in stream")
    return bytes(out)


# --- 2bpp helpers ---------------------------------------------------------------


def unpack(packed: bytes, width: int, height: int) -> list[int]:
    return [(packed[i // 4] >> (6 - 2 * (i % 4))) & 0x3 for i in range(width * height)]


def pack(pixels: list[int], width: int, height: int) -> bytes:
    out = bytearray((width * height + 3) // 4)
    for i, value in enumerate(pixels):
        out[i // 4] |= value << (6 - 2 * (i % 4))
    return bytes(out)


# --- bit-plane codec ------------------------------------------------------------


def planes_encode(packed: bytes, width: int, height: int) -> bytes:
    """Two 1-bit planes (MSB plane first), each packed row-independently and PackBits'd."""
    pixels = unpack(packed, width, height)
    planes = []
    for bit in (1, 0):
        plane = bytearray((width * height + 7) // 8)
        for i, value in enumerate(pixels):
            if (value >> bit) & 1:
                plane[i // 8] |= 1 << (7 - i % 8)
        planes.append(bytes(plane))
    encoded = [packbits_encode(plane) for plane in planes]
    return struct.pack("<HH", len(encoded[0]), len(encoded[1])) + encoded[0] + encoded[1]


def planes_decode(stream: bytes, width: int, height: int) -> bytes:
    size_hi, size_lo = struct.unpack_from("<HH", stream, 0)
    index = 4
    planes = []
    for size in (size_hi, size_lo):
        planes.append(packbits_decode(stream[index : index + size]))
        index += size
    pixels = [0] * (width * height)
    for i in range(width * height):
        value = 0
        for bit_index, plane in enumerate(planes):
            if (plane[i // 8] >> (7 - i % 8)) & 1:
                value |= 1 << (1 - bit_index)
        pixels[i] = value
    return pack(pixels, width, height)


# --- trim codec (bbox carried in the stream) ------------------------------------


def trim_encode(packed: bytes, width: int, height: int) -> bytes:
    """Lossless crop of empty rows/columns; the stream carries x0, y0, cropped w/h."""
    pixels = unpack(packed, width, height)
    columns = [x for x in range(width) if any(pixels[y * width + x] for y in range(height))]
    rows = [y for y in range(height) if any(pixels[y * width : (y + 1) * width])]
    if not columns or not rows:
        return struct.pack("<BBBBH", 0, 0, 0, 0, 0)
    x0, x1, y0, y1 = columns[0], columns[-1], rows[0], rows[-1]
    cropped_w, cropped_h = x1 - x0 + 1, y1 - y0 + 1
    cropped = [pixels[y * width + x] for y in range(y0, y1 + 1) for x in range(x0, cropped_w + x0)]
    payload = pack(cropped, cropped_w, cropped_h)
    return struct.pack("<BBBBH", x0, y0, cropped_w, cropped_h, len(payload)) + payload


def trim_decode(stream: bytes, width: int, height: int) -> bytes:
    x0, y0, cropped_w, cropped_h, size = struct.unpack_from("<BBBBH", stream, 0)
    header = struct.calcsize("<BBBBH")
    payload = stream[header : header + size]
    pixels = [0] * (width * height)
    cropped = unpack(payload, cropped_w, cropped_h) if cropped_w and cropped_h else []
    for y in range(cropped_h):
        for x in range(cropped_w):
            pixels[(y0 + y) * width + x0 + x] = cropped[y * cropped_w + x]
    return pack(pixels, width, height)


def trim_rle_encode(packed: bytes, width: int, height: int) -> bytes:
    trimmed = trim_encode(packed, width, height)
    x0, y0, cropped_w, cropped_h, size = struct.unpack_from("<BBBBH", trimmed, 0)
    cropped = trimmed[struct.calcsize("<BBBBH") :][:size]
    encoded = packbits_encode(cropped)
    return struct.pack("<BBBBHH", x0, y0, cropped_w, cropped_h, size, len(encoded)) + encoded


def trim_rle_decode(stream: bytes, width: int, height: int) -> bytes:
    x0, y0, cropped_w, cropped_h, _size, encoded_size = struct.unpack_from("<BBBBHH", stream, 0)
    payload = packbits_decode(stream[struct.calcsize("<BBBBHH") :][:encoded_size])
    return trim_decode(struct.pack("<BBBBH", x0, y0, cropped_w, cropped_h, len(payload)) + payload, width, height)


# --- lossy 1-bit ----------------------------------------------------------------


def one_bit_encode(packed: bytes, width: int, height: int) -> bytes:
    """Threshold to 1bpp (drops antialiasing), then PackBits."""
    pixels = unpack(packed, width, height)
    plane = bytearray((width * height + 7) // 8)
    for i, value in enumerate(pixels):
        if value >= 2:
            plane[i // 8] |= 1 << (7 - i % 8)
    return packbits_encode(bytes(plane))


def one_bit_damage(packed: bytes, width: int, height: int) -> tuple[int, int]:
    """Return (changed pixels, total pixels) for the 1-bit quantisation."""
    pixels = unpack(packed, width, height)
    changed = sum(1 for value in pixels if value in (1, 2))
    return changed, width * height


# --- measurements ---------------------------------------------------------------

SCHEMES = {
    "RLE": (lambda packed, w, h: packbits_encode(packed),
            lambda stream, w, h: packbits_decode(stream)),
    "bit-planes": (lambda packed, w, h: planes_encode(packed, w, h),
                   lambda stream, w, h: planes_decode(stream, w, h)),
    "trim": (lambda packed, w, h: trim_encode(packed, w, h),
             lambda stream, w, h: trim_decode(stream, w, h)),
    "trim+RLE": (lambda packed, w, h: trim_rle_encode(packed, w, h),
                 lambda stream, w, h: trim_rle_decode(stream, w, h)),
}


def measure(glyphs: list[tuple[int, int, bytes]]) -> dict[str, object]:
    raw = sum(len(packed) for _, _, packed in glyphs)
    result: dict[str, object] = {"glyphs": len(glyphs), "raw": raw, "raw_per_glyph": raw / len(glyphs)}
    for name, (encode, decode) in SCHEMES.items():
        total = 0
        failures = 0
        for width, height, packed in glyphs:
            stream = encode(packed, width, height)
            total += len(stream)
            if decode(stream, width, height) != packed:
                failures += 1
        result[name] = total
        result[f"{name} round-trip failures"] = failures

    one_bit = 0
    changed = 0
    total_pixels = 0
    for width, height, packed in glyphs:
        one_bit += len(one_bit_encode(packed, width, height))
        glyph_changed, glyph_pixels = one_bit_damage(packed, width, height)
        changed += glyph_changed
        total_pixels += glyph_pixels
    result["1-bit RLE (lossy)"] = one_bit
    result["1-bit changed pixels"] = changed
    result["1-bit total pixels"] = total_pixels

    result["h0"] = first_order_bound(glyphs, order=0)
    result["h1"] = first_order_bound(glyphs, order=1)
    return result


def first_order_bound(glyphs: list[tuple[int, int, bytes]], order: int) -> float:
    """Bits-per-byte estimate from an order-0/order-1 byte model (reference only, not a bound)."""
    stream = b"".join(packed for _, _, packed in glyphs)
    if not stream:
        return 1.0
    counts = [0] * 256
    context_counts: dict[int, int] = {}
    pairs: dict[tuple[int, int], int] = {}
    previous = -1
    for byte in stream:
        counts[byte] += 1
        if previous >= 0:
            pairs[(previous, byte)] = pairs.get((previous, byte), 0) + 1
            context_counts[previous] = context_counts.get(previous, 0) + 1
        previous = byte
    total = len(stream)
    h0 = -sum((c / total) * math.log2(c / total) for c in counts if c)
    if order == 0:
        return 8 / h0 if h0 else 1.0
    h1 = 0.0
    for (context, _), count in pairs.items():
        h1 -= (count / total) * math.log2(count / context_counts[context])
    return 8 / h1 if h1 else 1.0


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
    result = subprocess.run(command, capture_output=True, text=True, cwd=ROOT)
    if result.returncode != 0:
        raise SystemExit(f"fontconvert_sdcard.py failed:\n{result.stdout}{result.stderr}")
    for size in sizes:
        (fixtures / f"ProbeCJK_{size}.cpfont").replace(fixtures / f"cjk_{size}pt.cpfont")


def report(fixtures: Path, sizes: tuple[int, ...]) -> int:
    rows = []
    for size in sizes:
        path = fixtures / f"cjk_{size}pt.cpfont"
        if not path.is_file():
            raise SystemExit(f"missing fixture {path}")
        rows.append((size, measure(decode_bitmaps(path))))

    failures = sum(int(m[f"{name} round-trip failures"]) for _, m in rows for name in SCHEMES)
    if failures:
        raise SystemExit(f"{failures} glyph(s) failed the encode/decode round trip")
    verify = ", ".join(f"{name} {sum(int(m['glyphs']) for _, m in rows)}/{sum(int(m['glyphs']) for _, m in rows)}"
                       for name in SCHEMES)
    print(f"Round-trip encode -> decode -> byte compare: {verify}")
    print()

    header = "| size | glyphs | raw B | mean B/glyph |"
    divider = "| ---: | ---: | ---: | ---: |"
    for name in SCHEMES:
        header += f" {name} | ratio | RT |"
        divider += " ---: | ---: | :---: |"
    header += " 1-bit RLE (lossy) | ratio | pixels changed | order-0 est. | order-1 est. |"
    divider += " ---: | ---: | ---: | ---: | ---: |"
    print(header)
    print(divider)
    for size, m in rows:
        raw = m["raw"]
        line = f"| {size}pt | {m['glyphs']} | {raw} | {m['raw_per_glyph']:.1f} |"
        for name in SCHEMES:
            ok = "ok" if m[f"{name} round-trip failures"] == 0 else "FAIL"
            line += f" {m[name]} | {raw / m[name]:.2f}x | {ok} |"
        changed = m["1-bit changed pixels"]
        total_pixels = m["1-bit total pixels"]
        line += (f" {m['1-bit RLE (lossy)']} | {raw / m['1-bit RLE (lossy)']:.2f}x | "
                 f"{100 * changed / total_pixels:.0f}% | {m['h0']:.2f}x | {m['h1']:.2f}x |")
        print(line)

    print()
    print(f"| size | one page raw ({PAGE_GLYPHS} glyphs) | best verified scheme | one page compressed | "
          f"fits {HEAP_BUDGET_KB[0]} KB | fits {HEAP_BUDGET_KB[1]} KB |")
    print("| ---: | ---: | --- | ---: | :---: | :---: |")
    verdicts = []
    for size, m in rows:
        candidates = [("none (store raw)", m["raw"])] + [(name, m[name]) for name in SCHEMES]
        best_name, best = min(candidates, key=lambda pair: pair[1])
        raw_page = m["raw_per_glyph"] * PAGE_GLYPHS
        page = best / m["glyphs"] * PAGE_GLYPHS
        fits_small = page <= HEAP_BUDGET_KB[0] * 1024
        fits_large = page <= HEAP_BUDGET_KB[1] * 1024
        verdicts.append((size, page / 1024, best_name, fits_small, fits_large))
        print(f"| {size}pt | {raw_page / 1024:.1f} KB | {best_name} | {page / 1024:.1f} KB | "
              f"{'YES' if fits_small else 'NO'} | {'YES' if fits_large else 'NO'} |")

    print()
    print("Decode cost model (160 MHz ESP32-C3, ~1 CPI; not measured on device):")
    print("- trim: no decode work besides filling the empty border; the stream carries x0/y0/w/h.")
    biggest = rows[-1]
    page_bytes = biggest[1]["trim+RLE"] / int(biggest[1]["glyphs"]) * PAGE_GLYPHS
    print(f"- RLE: ~3 ops/output byte -> ~{page_bytes * 3 / 160:.0f} us for one {biggest[0]}pt page.")
    print(f"- bit-planes: ~8 ops/output byte -> ~{page_bytes * 8 / 160:.0f} us for the same page.")
    print("- Reference: the measured 2bpp glyphs come from a bold face, the least compressible weight;")
    print("  a serif/regular face has thinner strokes and compresses slightly better at the same size.")
    print()
    for size, page_kb, best_name, fits_small, fits_large in verdicts:
        fits = (f"fits both {HEAP_BUDGET_KB[0]} KB and {HEAP_BUDGET_KB[1]} KB" if fits_small and fits_large
                else f"fits only {HEAP_BUDGET_KB[1]} KB" if fits_large
                else f"fits neither {HEAP_BUDGET_KB[0]} KB nor {HEAP_BUDGET_KB[1]} KB")
        print(f"VERDICT {size}pt: {best_name} puts a {PAGE_GLYPHS}-glyph page at {page_kb:.1f} KB -> {fits}.")
    print("Order-0/order-1 columns are first-order byte-model estimates for reference, not a limit on")
    print("what other coders could reach.")
    return 0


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


if __name__ == "__main__":
    raise SystemExit(main())
