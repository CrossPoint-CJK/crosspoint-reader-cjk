#!/usr/bin/env python3
"""Embedded-image decode failures must be classified, and the heap gate checked first.

ImageBlock::render used to fall through to the decoder and let it fail on its own heap
check, so a device log only showed "Failed to decode image". It now logs one reason line
(reason=heap|extract|read|other) with free/maxAlloc/need, checks the decoder's real
requiredHeapBytes() before decoding, and frees the rebuildable font cache once to retry.
"""

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

IMAGE_BLOCK = (ROOT / "lib" / "Epub" / "Epub" / "blocks" / "ImageBlock.cpp").read_text(encoding="utf-8")
DECODER_H = (ROOT / "lib" / "Epub" / "Epub" / "converters" / "ImageToFramebufferDecoder.h").read_text(
    encoding="utf-8"
)
JPEG_H = (ROOT / "lib" / "Epub" / "Epub" / "converters" / "JpegToFramebufferConverter.h").read_text(encoding="utf-8")
PNG_H = (ROOT / "lib" / "Epub" / "Epub" / "converters" / "PngToFramebufferConverter.h").read_text(encoding="utf-8")
JPEG_C = (ROOT / "lib" / "Epub" / "Epub" / "converters" / "JpegToFramebufferConverter.cpp").read_text(
    encoding="utf-8"
)
PNG_C = (ROOT / "lib" / "Epub" / "Epub" / "converters" / "PngToFramebufferConverter.cpp").read_text(encoding="utf-8")

failures: list[str] = []


def require(text: str, needle: str, where: str) -> None:
    if needle not in text:
        failures.append(f"{where}: missing {needle!r}")


# One reason line per skip, with the heap state and the decoder's real requirement.
require(IMAGE_BLOCK, "decode skip reason=%s free=%u maxAlloc=%u need=%u src=%s", "ImageBlock.cpp")
for reason in ('logSkip("heap", need)', 'logSkip("extract", 0)', 'logSkip("read", 0)', 'logSkip("other", 0)'):
    require(IMAGE_BLOCK, reason, "ImageBlock.cpp")

# The decoder exposes its own requirement (no hardcoded number at the call site) and
# ImageBlock consults it before decoding, freeing the font cache once to retry.
require(DECODER_H, "virtual size_t requiredHeapBytes() const { return 0; }", "ImageToFramebufferDecoder.h")
require(JPEG_H, "size_t requiredHeapBytes() const override;", "JpegToFramebufferConverter.h")
require(PNG_H, "size_t requiredHeapBytes() const override;", "PngToFramebufferConverter.h")
require(JPEG_C, "return MIN_FREE_HEAP_FOR_JPEG;", "JpegToFramebufferConverter.cpp")
require(PNG_C, "return MIN_FREE_HEAP_FOR_PNG;", "PngToFramebufferConverter.cpp")
require(IMAGE_BLOCK, "const size_t need = decoder->requiredHeapBytes();", "ImageBlock.cpp")
require(IMAGE_BLOCK, "if (need > 0 && ESP.getFreeHeap() < need) {", "ImageBlock.cpp")
require(IMAGE_BLOCK, "fcm->clearCache();", "ImageBlock.cpp")
# The gate must run before the decoder so a doomed attempt never fragments the heap.
gate = "const size_t need = decoder->requiredHeapBytes();"
decode = "decoder->decodeToFramebuffer(imagePath, renderer, config)"
if gate in IMAGE_BLOCK and decode in IMAGE_BLOCK and IMAGE_BLOCK.index(gate) > IMAGE_BLOCK.index(decode):
    failures.append("ImageBlock.cpp: the heap gate must run before decodeToFramebuffer")

if failures:
    for failure in failures:
        print(f"FAIL: {failure}", file=sys.stderr)
    sys.exit(1)

print("IMAGE_DECODE_REASON_OK")
