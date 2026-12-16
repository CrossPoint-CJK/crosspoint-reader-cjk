#!/usr/bin/env python3
"""The image path chain must be allocation-free and every failure must fail the build.

The parser used to build the resolved/cached paths with a std::string chain (contentBase +
src, decodeUriEscapes, normalisePath, substr, to_string, concatenations) that allocated ~8
times per image before any placement check, and the probe-failure branch fell back to alt/skip
without failing the build, so a page could be cached missing a legitimate image.

This pins: no std::string construction in the image handler, the buffer builders are used,
and each failure branch sets pageBuildFailed_ while still returning through the alt/skip path
that keeps the XML depth contract. Reversal: restoring a std::string build or dropping a
pageBuildFailed_ fails the matching contract.
"""

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PARSER = (ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.cpp").read_text(encoding="utf-8")
DECODER_H = (ROOT / "lib" / "Epub" / "Epub" / "converters" / "ImageToFramebufferDecoder.h").read_text(
    encoding="utf-8"
)
FACTORY_H = (ROOT / "lib" / "Epub" / "Epub" / "converters" / "ImageDecoderFactory.h").read_text(encoding="utf-8")
EPUB_H = (ROOT / "lib" / "Epub" / "Epub.h").read_text(encoding="utf-8")

failures: list[str] = []

# The image handler is the img/image branch; take its body up to the skip-tags branch.
handler_start = PARSER.index('if (matches(name, IMAGE_TAGS, std::size(IMAGE_TAGS))) {')
handler_end = PARSER.index('if (matches(name, SKIP_TAGS', handler_start)
handler = PARSER[handler_start:handler_end]

# No throwing path construction remains in the handler.
for banned in ("std::string src", "std::string alt", "std::to_string", "std::string ext",
               "std::string resolvedPath", "std::string cachedImagePath"):
    if banned in handler:
        failures.append(f"ChapterHtmlSlimParser.cpp: the image handler still builds {banned!r}")

for needle in ("FsHelpers::appendPath(", "FsHelpers::decodeUriEscapesTo(", "FsHelpers::normalisePathTo(",
               "FsHelpers::appendUnsigned(", "std::string_view src", "std::string_view alt"):
    if needle not in handler:
        failures.append(f"ChapterHtmlSlimParser.cpp: the image handler is missing {needle!r}")

# Every failure branch fails the build (so a cache missing the image is never committed).
for needle in ("if (!resolvedOk) {", "if (!cachedOk) {"):
    start = handler.index(needle)
    block = handler[start : handler.index("} else", start)]
    if "pageBuildFailed_ = true;" not in block:
        failures.append(f"ChapterHtmlSlimParser.cpp: {needle!r} must set pageBuildFailed_")
probe_fail = handler.index("Failed to get image dimensions")
probe_block = handler[probe_fail : probe_fail + 300]
if "pageBuildFailed_ = true;" not in probe_block:
    failures.append("ChapterHtmlSlimParser.cpp: a probe failure must set pageBuildFailed_")

# The decoder APIs take a C string so no std::string temporary is built at the call sites.
if "virtual bool getDimensions(const char* imagePath" not in DECODER_H:
    failures.append("ImageToFramebufferDecoder.h: getDimensions must take a const char*")
if "static bool isFormatSupported(const char* imagePath)" not in FACTORY_H:
    failures.append("ImageDecoderFactory.h: isFormatSupported must take a const char*")
if "bool readItemContentsToStream(const char* itemHref" not in EPUB_H:
    failures.append("Epub.h: readItemContentsToStream needs an allocation-free const char* overload")

# The allocation-free helpers exist and are used by Epub too.
path_buffers = ROOT / "lib" / "FsHelpers" / "PathBuffers.h"
if not path_buffers.is_file():
    failures.append("lib/FsHelpers/PathBuffers.h must exist")
epub_cpp = (ROOT / "lib" / "Epub" / "Epub.cpp").read_text(encoding="utf-8")
if "FsHelpers::normalisePathTo(" not in epub_cpp:
    failures.append("Epub.cpp: readItemContentsToStream must normalise without a std::string")

if failures:
    for failure in failures:
        print(f"FAIL: {failure}", file=sys.stderr)
    sys.exit(1)

print("IMAGE_PATH_CHAIN_OK")
