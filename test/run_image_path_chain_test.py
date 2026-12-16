#!/usr/bin/env python3
"""The image chain must be allocation-free, not reject legal long URIs, and fail softly.

Pins the parser/decoder fixes:
  - ImageDecoderFactory allocates its decoders with makeUniqueNoThrow (a plain new aborts the
    -fno-exceptions build on the first image when the heap is short);
  - the class/style/dir attribute strings are views, not std::string;
  - the image path buffers are large enough for a legal long URI;
  - a bad/missing image or a low-heap probe failure falls back to alt/skip instead of failing
    the whole section, and the alt label is not dropped silently;
  - ImageBlock stores the (possibly long) source href in the page arena.

The parser cannot be host-compiled (Expat + Epub + GfxRenderer + ZipFile), so the checks are
text contracts. The negative controls run them on a TEMP COPY of the mutated source; the real
production files are never written.
"""

import pathlib
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
PARSER_PATH = ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.cpp"
FACTORY_PATH = ROOT / "lib" / "Epub" / "Epub" / "converters" / "ImageDecoderFactory.cpp"
DECODER_H_PATH = ROOT / "lib" / "Epub" / "Epub" / "converters" / "ImageToFramebufferDecoder.h"
EPUB_H_PATH = ROOT / "lib" / "Epub" / "Epub.h"
EPUB_CPP_PATH = ROOT / "lib" / "Epub" / "Epub.cpp"
IMAGEBLOCK_H_PATH = ROOT / "lib" / "Epub" / "Epub" / "blocks" / "ImageBlock.h"
IMAGEBLOCK_C_PATH = ROOT / "lib" / "Epub" / "Epub" / "blocks" / "ImageBlock.cpp"

# (description, file to copy+mutate, anchor, replacement)
MUTATIONS = [
    (
        "decoder allocation uses throwing new again",
        FACTORY_PATH,
        "      jpegDecoder = makeUniqueNoThrow<JpegToFramebufferConverter>();",
        "      jpegDecoder.reset(new JpegToFramebufferConverter());",
    ),
    (
        "class attribute is std::string again",
        PARSER_PATH,
        "  std::string_view classAttr;",
        "  std::string classAttr;",
    ),
    (
        "image path buffer shrunk to the old 512",
        PARSER_PATH,
        "constexpr size_t kImagePathCap = 1024;",
        "constexpr size_t kImagePathCap = 512;",
    ),
    (
        "probe failure fails the whole section again",
        PARSER_PATH,
        "                LOG_ERR(\"EHP\", \"Failed to get image dimensions\");\n                Storage.remove(cached);",
        "                LOG_ERR(\"EHP\", \"Failed to get image dimensions\");\n"
        "                self->pageBuildFailed_ = true;\n                Storage.remove(cached);",
    ),
    (
        "long source href stored inline again",
        IMAGEBLOCK_H_PATH,
        "  char* srcPath = nullptr;  // arena-owned; empty once known-extracted",
        "  char srcPath[kMaxPathLen] = {};",
    ),
]


def check_contracts(overrides: dict[pathlib.Path, str] | None = None) -> list[str]:
    overrides = overrides or {}

    def read(path: pathlib.Path) -> str:
        return overrides[path] if path in overrides else path.read_text(encoding="utf-8")

    parser = read(PARSER_PATH)
    factory = read(FACTORY_PATH)
    decoder_h = read(DECODER_H_PATH)
    epub_h = read(EPUB_H_PATH)
    epub_cpp = read(EPUB_CPP_PATH)
    imageblock_h = read(IMAGEBLOCK_H_PATH)
    imageblock_c = read(IMAGEBLOCK_C_PATH)

    failures: list[str] = []

    # Blocker 1: decoder init must not use throwing new.
    for banned in ("jpegDecoder.reset(new ", "pngDecoder.reset(new "):
        if banned in factory:
            failures.append(f"ImageDecoderFactory.cpp: still uses {banned!r}")
    for needle in ("makeUniqueNoThrow<JpegToFramebufferConverter>()", "makeUniqueNoThrow<PngToFramebufferConverter>()"):
        if needle not in factory:
            failures.append(f"ImageDecoderFactory.cpp: missing {needle!r}")

    # Blocker 1b: long attribute strings must not be std::string.
    handler_start = parser.index('if (matches(name, IMAGE_TAGS, std::size(IMAGE_TAGS))) {')
    handler_end = parser.index('if (matches(name, SKIP_TAGS', handler_start)
    handler = parser[handler_start:handler_end]
    for banned in ("std::string classAttr", "std::string styleAttr", "std::string dirAttr"):
        if banned in parser:
            failures.append(f"ChapterHtmlSlimParser.cpp: {banned!r} still allocates")
    for needle in ("std::string_view classAttr", "std::string_view styleAttr", "std::string_view dirAttr"):
        if needle not in parser:
            failures.append(f"ChapterHtmlSlimParser.cpp: missing {needle!r}")

    # Blocker 2a: the path buffer must hold a legal long URI.
    if "constexpr size_t kImagePathCap = 1024;" not in parser:
        failures.append("ChapterHtmlSlimParser.cpp: kImagePathCap must be at least 1024")
    if "constexpr size_t kMaxItemHrefLen = 1024;" not in epub_cpp:
        failures.append("Epub.cpp: the href buffer must be at least 1024")

    # Blocker 2b: a bad image / probe failure must fall back, not fail the section.
    probe_fail = handler.index("Failed to get image dimensions")
    probe_block = handler[probe_fail : probe_fail + 220]
    if "pageBuildFailed_" in probe_block:
        failures.append("ChapterHtmlSlimParser.cpp: a probe failure must fall back to alt, not fail the build")
    for needle in ("if (!resolvedOk) {", "if (!cachedOk) {"):
        start = handler.index(needle)
        block = handler[start : handler.index("} else", start)]
        if "pageBuildFailed_ = true;" in block:
            failures.append(f"ChapterHtmlSlimParser.cpp: {needle!r} must fall back, not fail the build")
    # The alt label must be reported when it does not fit.
    if "Alt text too long" not in handler:
        failures.append("ChapterHtmlSlimParser.cpp: a dropped alt label must be logged, not silent")

    # Blocker 2c: the source href lives in the arena.
    for needle in ("char* srcPath = nullptr;", "PageElementArena& arena", "static constexpr size_t kMaxPathLen = 384;"):
        if needle not in imageblock_h:
            failures.append(f"ImageBlock.h: missing {needle!r}")
    if "char srcPath[kMaxPathLen]" in imageblock_h:
        failures.append("ImageBlock.h: the source href must not be an inline buffer")
    if "arena.take(len + 1" not in imageblock_c:
        failures.append("ImageBlock.cpp: the source href must be copied into the page arena")

    # Allocation-free path builders still used.
    for needle in ("FsHelpers::appendPath(", "FsHelpers::decodeUriEscapesTo(", "FsHelpers::normalisePathTo(",
                   "FsHelpers::appendUnsigned(", "std::string_view src", "std::string_view alt"):
        if needle not in handler:
            failures.append(f"ChapterHtmlSlimParser.cpp: the image handler is missing {needle!r}")

    # Decoder APIs take a C string so no std::string temporary is built at the call sites.
    if "virtual bool getDimensions(const char* imagePath" not in decoder_h:
        failures.append("ImageToFramebufferDecoder.h: getDimensions must take a const char*")
    if "bool readItemContentsToStream(const char* itemHref" not in epub_h:
        failures.append("Epub.h: readItemContentsToStream needs an allocation-free const char* overload")
    return failures


def main() -> int:
    failures = check_contracts()
    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1
    print("  ok   contracts hold on the current source")

    # Real-mutation negative control on a temp copy: the production file is never written.
    for description, path, anchor, replacement in MUTATIONS:
        original = path.read_text(encoding="utf-8")
        if anchor not in original:
            print(f"FAIL: mutation anchor not found: {description}", file=sys.stderr)
            return 1
        mutated = original.replace(anchor, replacement, 1)
        if mutated == original:
            print(f"FAIL: mutation produced no change: {description}", file=sys.stderr)
            return 1
        with tempfile.TemporaryDirectory(prefix="image-chain-mutation-") as temp_dir:
            copy = pathlib.Path(temp_dir) / path.name
            copy.write_text(mutated, encoding="utf-8")
            mutated_failures = check_contracts({path: copy.read_text(encoding="utf-8")})
        if path.read_text(encoding="utf-8") != original:
            print(f"FAIL: the real source changed: {description}", file=sys.stderr)
            return 1
        if not mutated_failures:
            print(f"FAIL: mutation not detected: {description}", file=sys.stderr)
            return 1
        print(f"  ok   mutation detected ({len(mutated_failures)} contract(s)): {description}")

    print("IMAGE_PATH_CHAIN_OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
