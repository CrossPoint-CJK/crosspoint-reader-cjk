#!/usr/bin/env python3
"""Freed mini bitmaps must be dropped, and stale chunks must not be republished."""

import pathlib
import sys

root = pathlib.Path(__file__).resolve().parents[1]
source = (root / "lib" / "EpdFont" / "SdCardFont.cpp").read_text(encoding="utf-8")
header = (root / "lib" / "EpdFont" / "SdCardFont.h").read_text(encoding="utf-8")

free_start = source.index("void SdCardFont::freeStyleMiniData(")
free_body = source[free_start : source.index("\n}\n", free_start)]
if "s.miniBitmapChunks = decltype(s.miniBitmapChunks){};" not in free_body:
    print("freeStyleMiniData keeps the chained bitmap blocks", file=sys.stderr)
    raise SystemExit(1)
if "s.miniBitmapReady = false;" not in free_body:
    print("freeStyleMiniData does not invalidate the bitmap", file=sys.stderr)
    raise SystemExit(1)

if "bool miniBitmapReady = false;" not in header:
    print("PerStyle does not track bitmap validity", file=sys.stderr)
    raise SystemExit(1)

if "s.miniBitmapReady = !metadataOnly && !s.miniBitmapUsesCoverageArena;" not in source:
    print("bitmap validity is not set from the pass kind", file=sys.stderr)
    raise SystemExit(1)

if "if (!s.miniBitmapUsesCoverageArena && s.miniBitmapReady && s.miniBitmapChunks.size() > 0) {" not in source:
    print("the chunked resolver can still be published from stale chunks", file=sys.stderr)
    raise SystemExit(1)

# Counter-proof: the pre-fix condition (chunks only) must fail this check.
mutated = source.replace(
    "if (!s.miniBitmapUsesCoverageArena && s.miniBitmapReady && s.miniBitmapChunks.size() > 0) {",
    "if (!s.miniBitmapUsesCoverageArena && s.miniBitmapChunks.size() > 0) {",
    1,
)
if mutated == source:
    print("mutation self-check could not apply", file=sys.stderr)
    raise SystemExit(1)
if "if (!s.miniBitmapUsesCoverageArena && s.miniBitmapReady && s.miniBitmapChunks.size() > 0) {" in mutated:
    print("mutation self-check: a stale-chunk publish would not be caught", file=sys.stderr)
    raise SystemExit(1)

print("SD_FONT_MINI_BITMAP_RELEASE_OK")
