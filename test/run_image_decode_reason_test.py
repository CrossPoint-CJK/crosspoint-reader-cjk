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
require(PNG_C, "return MIN_FREE_HEAP_FOR_PNG;", "PngToFramebufferConverter.cpp")
require(IMAGE_BLOCK, "const size_t need = decoder->requiredHeapBytes();", "ImageBlock.cpp")
require(IMAGE_BLOCK, "heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= need", "ImageBlock.cpp")
require(IMAGE_BLOCK, "fcm->clearCache();", "ImageBlock.cpp")
# The gate must run before the decoder so a doomed attempt never fragments the heap.
gate = "const size_t need = decoder->requiredHeapBytes();"
decode = "decoder->decodeToFramebuffer(imagePath, renderer, config)"
if gate in IMAGE_BLOCK and decode in IMAGE_BLOCK and IMAGE_BLOCK.index(gate) > IMAGE_BLOCK.index(decode):
    failures.append("ImageBlock.cpp: the heap gate must run before decodeToFramebuffer")

# The gate must be the decoder object's real contiguous size plus a small margin, not the
# old 20 KB + 16 KB estimate the device could never satisfy.
require(JPEG_C, "constexpr size_t JPEG_DECODE_MIN_BLOCK_BYTES = sizeof(JPEGDEC) + JPEG_DECODE_HEADROOM_BYTES;",
        "JpegToFramebufferConverter.cpp")
require(JPEG_C, "heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= JPEG_DECODE_MIN_BLOCK_BYTES",
        "JpegToFramebufferConverter.cpp")
require(JPEG_C, "return JPEG_DECODE_MIN_BLOCK_BYTES;", "JpegToFramebufferConverter.cpp")
for banned in ("JPEG_DECODER_APPROX_SIZE = 20 * 1024", "MIN_FREE_HEAP_FOR_JPEG"):
    if banned in JPEG_C:
        failures.append(f"JpegToFramebufferConverter.cpp: the old estimate must be gone ({banned})")

# Branch order: an absent extracted source is attempted through prepareSource and then logged
# as reason=extract; a heap refusal is logged before the decoder is entered.
extract_call = IMAGE_BLOCK.index("prepareSource(cancellation)")
open_call = IMAGE_BLOCK.index('Storage.openFileForRead("IMG", imagePath, file)')
extract_log = IMAGE_BLOCK.index('logSkip("extract", 0)')
if not (extract_call < open_call < extract_log):
    failures.append("ImageBlock.cpp: missing source must try prepareSource, then log reason=extract")
heap_log = IMAGE_BLOCK.index('logSkip("heap", need)')
if not (IMAGE_BLOCK.index("if (!heapAllowsDecode()) {") < heap_log < IMAGE_BLOCK.index(decode)):
    failures.append("ImageBlock.cpp: the heap refusal must run before the decoder")

if failures:
    for failure in failures:
        print(f"FAIL: {failure}", file=sys.stderr)
    sys.exit(1)

print("IMAGE_DECODE_REASON_OK")
