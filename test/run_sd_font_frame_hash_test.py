#!/usr/bin/env python3
"""Frame-buffer hash baseline for the SD-font reader page path (T26 guard, host side).

Composites 480x800 1bpp pages from real 12pt reader glyphs (test/sd_font_frame_glyphs.json,
2bpp, extracted from the .cpfont the device reads) with the same rule the firmware applies in
BW mode: a pixel gets ink when the stored 2bpp value is non-zero (GfxRenderer::drawText).
Every page is hashed; the hashes live in test/sd_font_frame_hashes.json.

The self-check runs on every invocation: dropping one visible glyph must change the page hash,
and replacing a blank glyph with another blank glyph must not. That is the negative control
proving this baseline actually catches a lost or wrong glyph.

    python3 test/run_sd_font_frame_hash_test.py --record
    python3 test/run_sd_font_frame_hash_test.py
"""

import argparse
import hashlib
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GLYPHS = ROOT / "test" / "sd_font_frame_glyphs.json"
HASHES = ROOT / "test" / "sd_font_frame_hashes.json"
WIDTH = 480
HEIGHT = 800
MARGIN_X = 16
MARGIN_Y = 40
CELL = 24
LINE = 26
COLUMNS = 18
ROWS = 28


def blank_glyph(size: int = 23) -> tuple[int, int, bytes]:
    return size, size, bytes((size * size + 3) // 4)


def replacement_glyph(size: int = 23) -> tuple[int, int, bytes]:
    """Hollow box, as the font's replacement character looks on the device."""
    pixels = [0] * (size * size)
    for i in range(size):
        pixels[i] = 3
        pixels[(size - 1) * size + i] = 3
        pixels[i * size] = 3
        pixels[i * size + size - 1] = 3
    packed = bytearray((size * size + 3) // 4)
    for i, value in enumerate(pixels):
        packed[i // 4] |= value << (6 - 2 * (i % 4))
    return size, size, bytes(packed)


def rasterize_page(slots: list[tuple[int, int, bytes]]) -> bytearray:
    """Composite glyph slots into the 1bpp framebuffer, firmware BW rule: ink when value != 0."""
    frame = bytearray(WIDTH * HEIGHT // 8)
    for index, (glyph_w, glyph_h, packed) in enumerate(slots):
        column = index % COLUMNS
        row = index // COLUMNS
        origin_x = MARGIN_X + column * CELL
        origin_y = MARGIN_Y + row * LINE
        for y in range(glyph_h):
            target_y = origin_y + y
            if not 0 <= target_y < HEIGHT:
                continue
            for x in range(glyph_w):
                target_x = origin_x + x
                if not 0 <= target_x < WIDTH:
                    continue
                value = (packed[(y * glyph_w + x) // 4] >> (6 - 2 * ((y * glyph_w + x) % 4))) & 0x3
                if value:
                    frame[(target_y * WIDTH + target_x) // 8] |= 1 << (7 - (target_x % 8))
    return frame


def layout(glyphs: list[tuple[int, int, bytes]], variant: str) -> list[tuple[int, int, bytes]]:
    slots = []
    for index in range(COLUMNS * ROWS):
        if variant == "blank-mixed" and index % 3 == 2:
            slots.append(blank_glyph())
        elif variant == "missing" and index == 40:
            slots.append(replacement_glyph())
        else:
            slots.append(glyphs[index % len(glyphs)])
    return slots


def describe(name: str, slots: list[tuple[int, int, bytes]], frame: bytearray) -> dict:
    ink = sum(bin(byte).count("1") for byte in frame)
    return {"name": name, "slots": len(slots), "ink_pixels": ink, "sha256": hashlib.sha256(frame).hexdigest()}


def load_glyphs() -> list[tuple[int, int, bytes]]:
    data = json.loads(GLYPHS.read_text(encoding="utf-8"))
    return [(item["w"], item["h"], bytes.fromhex(item["data"])) for item in data["glyphs"]]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--record", action="store_true", help="rewrite the hash fixture from this run")
    args = parser.parse_args()

    glyphs = load_glyphs()
    variants = ["dense", "blank-mixed", "missing"]
    pages = []
    for variant in variants:
        slots = layout(glyphs, variant)
        pages.append(describe(variant, slots, rasterize_page(slots)))
        print(f"{variant:12s} slots={pages[-1]['slots']:3d} ink={pages[-1]['ink_pixels']:6d} "
              f"sha256={pages[-1]['sha256'][:16]}")

    # Negative control 1: losing one visible glyph must change the page hash.
    dense = layout(glyphs, "dense")
    dropped = list(dense)
    visible = next(i for i, (_, _, packed) in enumerate(dropped) if any(packed))
    dropped[visible] = blank_glyph()
    if hashlib.sha256(rasterize_page(dropped)).hexdigest() == pages[0]["sha256"]:
        print("FAIL: the baseline does not notice a dropped glyph", file=sys.stderr)
        return 1

    # Negative control 2: a blank glyph swapping for another blank glyph must not change it.
    blanks = list(layout(glyphs, "blank-mixed"))
    blank_index = next(i for i, (_, _, packed) in enumerate(blanks) if not any(packed))
    blanks[blank_index] = blank_glyph(17)
    blank_page = rasterize_page(blanks)
    if hashlib.sha256(blank_page).hexdigest() != pages[1]["sha256"]:
        print("FAIL: blank glyphs must not alter the frame", file=sys.stderr)
        return 1
    print("negative control: dropping a visible glyph changes the hash; a blank glyph does not")

    if args.record:
        HASHES.write_text(json.dumps({"width": WIDTH, "height": HEIGHT, "pages": pages}, indent=2) + "\n",
                          encoding="utf-8")
        print(f"recorded {len(pages)} page hashes to {HASHES.relative_to(ROOT)}")
        return 0

    if not HASHES.is_file():
        print(f"missing fixture {HASHES}; run with --record first", file=sys.stderr)
        return 1
    expected = json.loads(HASHES.read_text(encoding="utf-8"))
    failures = []
    for want, got in zip(expected["pages"], pages):
        if want["sha256"] != got["sha256"]:
            failures.append(f"{got['name']}: {got['sha256'][:16]} != {want['sha256'][:16]} "
                            f"(ink {got['ink_pixels']} vs {want['ink_pixels']})")
    if failures:
        print("FRAME HASH REGRESSION:", file=sys.stderr)
        for failure in failures:
            print(f"- {failure}", file=sys.stderr)
        return 1
    print(f"SD_FONT_FRAME_HASH_OK: {len(pages)} pages match")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
