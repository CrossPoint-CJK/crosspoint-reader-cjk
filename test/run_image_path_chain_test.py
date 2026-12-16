#!/usr/bin/env python3
"""The image path chain must be allocation-free and every failure must fail the build.

The parser used to build the resolved/cached paths with a std::string chain (contentBase +
src, decodeUriEscapes, normalisePath, substr, to_string, concatenations) that allocated ~8
times per image before any placement check, and the probe-failure branch fell back to alt/skip
without failing the build, so a page could be cached missing a legitimate image.

This pins: no std::string construction in the image handler, the buffer builders are used,
and each failure branch sets pageBuildFailed_ while still returning through the alt/skip path
that keeps the XML depth contract.

The contracts are only text assertions, so the runner also proves they can fail: it rewrites
the real ChapterHtmlSlimParser.cpp with a mutation, re-runs the contracts on the mutated file,
requires a failure, and restores the original in a finally block (verifying the restore).
"""

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PARSER_PATH = ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.cpp"
DECODER_H_PATH = ROOT / "lib" / "Epub" / "Epub" / "converters" / "ImageToFramebufferDecoder.h"
FACTORY_H_PATH = ROOT / "lib" / "Epub" / "Epub" / "converters" / "ImageDecoderFactory.h"
EPUB_H_PATH = ROOT / "lib" / "Epub" / "Epub.h"
EPUB_CPP_PATH = ROOT / "lib" / "Epub" / "Epub.cpp"
PATH_BUFFERS_PATH = ROOT / "lib" / "FsHelpers" / "PathBuffers.h"

# Each mutation is applied to the real parser source; the contracts must then report a failure.
MUTATIONS = [
    (
        "probe failure no longer fails the build",
        '                LOG_ERR("EHP", "Failed to get image dimensions");\n'
        "                self->pageBuildFailed_ = true;",
        '                LOG_ERR("EHP", "Failed to get image dimensions");',
    ),
    (
        "src/alt are std::string again",
        "    std::string_view src;\n    std::string_view alt;",
        "    std::string src;\n    std::string alt;",
    ),
    (
        "path-too-long no longer fails the build",
        "          if (!resolvedOk) {\n            self->pageBuildFailed_ = true;",
        "          if (!resolvedOk) {",
    ),
]


def check_contracts(parser: str) -> list[str]:
    failures: list[str] = []
    decoder_h = DECODER_H_PATH.read_text(encoding="utf-8")
    factory_h = FACTORY_H_PATH.read_text(encoding="utf-8")
    epub_h = EPUB_H_PATH.read_text(encoding="utf-8")
    epub_cpp = EPUB_CPP_PATH.read_text(encoding="utf-8")

    # The image handler is the img/image branch; take its body up to the skip-tags branch.
    handler_start = parser.index('if (matches(name, IMAGE_TAGS, std::size(IMAGE_TAGS))) {')
    handler_end = parser.index('if (matches(name, SKIP_TAGS', handler_start)
    handler = parser[handler_start:handler_end]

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
    if "virtual bool getDimensions(const char* imagePath" not in decoder_h:
        failures.append("ImageToFramebufferDecoder.h: getDimensions must take a const char*")
    if "static bool isFormatSupported(const char* imagePath)" not in factory_h:
        failures.append("ImageDecoderFactory.h: isFormatSupported must take a const char*")
    if "bool readItemContentsToStream(const char* itemHref" not in epub_h:
        failures.append("Epub.h: readItemContentsToStream needs an allocation-free const char* overload")

    # The allocation-free helpers exist and are used by Epub too.
    if not PATH_BUFFERS_PATH.is_file():
        failures.append("lib/FsHelpers/PathBuffers.h must exist")
    if "FsHelpers::normalisePathTo(" not in epub_cpp:
        failures.append("Epub.cpp: readItemContentsToStream must normalise without a std::string")
    return failures


def main() -> int:
    original = PARSER_PATH.read_text(encoding="utf-8")
    failures = check_contracts(original)
    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1
    print("  ok   contracts hold on the current source")

    # Real-mutation negative control: rewrite the production source, run the contracts on it,
    # require a failure, then restore. This proves the checks above can actually fail.
    for description, anchor, replacement in MUTATIONS:
        if anchor not in original:
            print(f"FAIL: mutation anchor not found: {description}", file=sys.stderr)
            return 1
        mutated = original.replace(anchor, replacement, 1)
        if mutated == original:
            print(f"FAIL: mutation produced no change: {description}", file=sys.stderr)
            return 1
        try:
            PARSER_PATH.write_text(mutated, encoding="utf-8")
            mutated_failures = check_contracts(PARSER_PATH.read_text(encoding="utf-8"))
        finally:
            PARSER_PATH.write_text(original, encoding="utf-8")
        if PARSER_PATH.read_text(encoding="utf-8") != original:
            print(f"FAIL: source not restored after mutation: {description}", file=sys.stderr)
            return 1
        if not mutated_failures:
            print(f"FAIL: mutation not detected: {description}", file=sys.stderr)
            return 1
        print(f"  ok   mutation detected ({len(mutated_failures)} contract(s)): {description}")

    print("IMAGE_PATH_CHAIN_OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
