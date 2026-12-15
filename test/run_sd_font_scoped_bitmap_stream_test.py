#!/usr/bin/env python3
"""SD-font glyph reads: a scoped stream is preferred, and a resident handle covers the rest.

drawText still lends a scoped .cpfont handle for its bitmap stream (no ownership transfer),
but the glyph overflow path must never open a file on a drained heap: the font keeps a
resident handle opened at load and reads from it on a miss. HalStorage's handle allocation
is nothrow, so a low-heap open is a false return rather than an abort.
"""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
renderer = (ROOT / "lib/GfxRenderer/GfxRenderer.cpp").read_text(encoding="utf-8")
font_h = (ROOT / "lib/EpdFont/SdCardFont.h").read_text(encoding="utf-8")
font_cpp = (ROOT / "lib/EpdFont/SdCardFont.cpp").read_text(encoding="utf-8")
storage = (ROOT / "lib/hal/HalStorage.cpp").read_text(encoding="utf-8")

match = re.search(r"bool GfxRenderer::drawText\([^\{]+\{(?P<body>.*?)\n\}", renderer, re.S)
if not match:
    print("drawText not found", file=sys.stderr)
    raise SystemExit(1)
body = match.group("body")
for token in ("HalFile bitmapFile", "beginOverflowRead", "endOverflowRead"):
    if token not in body:
        print(f"drawText missing scoped bitmap stream token: {token}", file=sys.stderr)
        raise SystemExit(1)

# The scoped stream stays non-owning, and the font keeps its own resident handle.
if "HalFile* overflowFile_" not in font_h:
    print("SdCardFont must keep the scoped overflow stream non-owning", file=sys.stderr)
    raise SystemExit(1)
if "HalFile residentFile_;" not in font_h:
    print("SdCardFont must own a resident .cpfont handle", file=sys.stderr)
    raise SystemExit(1)
if 'Storage.openFileForRead("SDCF", filePath_, residentFile_)' not in font_cpp:
    print("the resident handle must be opened at load", file=sys.stderr)
    raise SystemExit(1)
if "residentFile_ = HalFile();" not in font_cpp:
    print("the resident handle must be closed in freeAll()", file=sys.stderr)
    raise SystemExit(1)

# A glyph miss must read from the resident handle instead of opening a file.
if "self->residentFile_.isOpen() ? &self->residentFile_ : &localFile" not in font_cpp:
    print("the glyph overflow path must use the resident handle", file=sys.stderr)
    raise SystemExit(1)
if "if (!file) file = &localFile;" in font_cpp:
    print("the glyph overflow path must not open a file per miss", file=sys.stderr)
    raise SystemExit(1)

miss = re.search(r"SdCardFont::onGlyphMiss\([^\{]+\{(?P<body>.*?)\n\}", font_cpp, re.S)
if not miss or "overflowFile_" not in miss.group("body"):
    print("onGlyphMiss does not reuse the scoped overflow stream", file=sys.stderr)
    raise SystemExit(1)

# HalStorage handle allocation must not throw: a low-heap open returns false.
if "std::make_unique<HalFile::Impl>" in storage:
    print("HalStorage must allocate file handles with makeUniqueNoThrow", file=sys.stderr)
    raise SystemExit(1)
if storage.count("makeUniqueNoThrow<HalFile::Impl>") < 3:
    print("HalStorage open/openFileForRead/openFileForWrite must all be nothrow", file=sys.stderr)
    raise SystemExit(1)

print("SD_FONT_SCOPED_BITMAP_STREAM_OK")
