#!/usr/bin/env python3
"""Image chain blockers: no throwing allocation, OOM separated from a bad image, no OOB.

Pins, per the sixth review:
  1. no throwing allocation on the image chain: the anchor id is a fixed buffer, ParsedText
     uses makeUniqueNoThrow, the lazy-extraction callback and the .pxc cache path take C
     strings (no std::string temporaries), and the decoder singletons use makeUniqueNoThrow;
  2. resource OOM is separated from a bad image: getDecoder / readItemContentsToStream /
     ZipFile::readFileToStream / getDimensions report OOM through an out-param, and a probe
     OOM fails the build while a bad image falls back to alt;
  3. the path builder streams the raw URI (no 1 KiB raw cap), and the terminator writes are
     guarded and use sizeof - 1 caps;
  4. the arena source-path length check cannot wrap (srcLen + 1).

The parser cannot be host-compiled (Expat + Epub + GfxRenderer + ZipFile), so the checks are
text contracts. Negative controls run them on a TEMP COPY of the mutated source; the real
production files are never written.
"""

import pathlib
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
PARSER = ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.cpp"
PARSER_H = ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.h"
FACTORY = ROOT / "lib" / "Epub" / "Epub" / "converters" / "ImageDecoderFactory.cpp"
FACTORY_H = ROOT / "lib" / "Epub" / "Epub" / "converters" / "ImageDecoderFactory.h"
DECODER_H = ROOT / "lib" / "Epub" / "Epub" / "converters" / "ImageToFramebufferDecoder.h"
PIXELCACHE_H = ROOT / "lib" / "Epub" / "Epub" / "converters" / "PixelCache.h"
EPUB_H = ROOT / "lib" / "Epub" / "Epub.h"
EPUB_C = ROOT / "lib" / "Epub" / "Epub.cpp"
ZIPFILE_H = ROOT / "lib" / "ZipFile" / "ZipFile.h"
IMAGEBLOCK_H = ROOT / "lib" / "Epub" / "Epub" / "blocks" / "ImageBlock.h"
IMAGEBLOCK_C = ROOT / "lib" / "Epub" / "Epub" / "blocks" / "ImageBlock.cpp"
PATHBUFFERS_H = ROOT / "lib" / "FsHelpers" / "PathBuffers.h"

# (description, file to copy+mutate, anchor, replacement)
MUTATIONS = [
    (
        "anchor id is an owning std::string again",
        PARSER_H,
        "  char pendingAnchorId[kMaxAnchorIdLen] = {};",
        "  std::string pendingAnchorId;",
    ),
    (
        "ParsedText allocation uses throwing new again",
        PARSER,
        "  currentTextBlock = makeUniqueNoThrow<ParsedText>(extraParagraphSpacing, hyphenationEnabled, focusReadingEnabled,",
        "  currentTextBlock.reset(new ParsedText(extraParagraphSpacing, hyphenationEnabled, focusReadingEnabled,",
    ),
    (
        "lazy extraction builds std::strings from C strings again",
        EPUB_H,
        "  bool extractItemToFile(const char* itemHref, const char* destPath) const;",
        "",
    ),
    (
        "the .pxc cache path is a std::string again",
        IMAGEBLOCK_C,
        "bool makeCachePath(const char* imagePath, char* out, const size_t outCap, size_t& outLen) {",
        "std::string makeCachePath(const char* imagePath) { return std::string(imagePath) + \".pxc\"; }\n"
        "bool makeCachePathUnused(const char* imagePath, char* out, const size_t outCap, size_t& outLen) {",
    ),
    (
        "probe OOM no longer fails the build",
        PARSER,
        "              } else if (probeOom) {",
        "              } else if (false) {",
    ),
    (
        "path terminator written without checking the resolve",
        PARSER,
        "          if (resolvedOk) pathA[pathALen] = '\\0';",
        "          pathA[pathALen] = '\\0';",
    ),
    (
        "source path length check wraps again",
        IMAGEBLOCK_C,
        "  if (srcLen >= PageElementArena::kBlockBytes) {",
        "  if (srcLen + 1 > PageElementArena::kBlockBytes) {",
    ),
    (
        "alt label dropped through a fixed buffer again",
        PARSER,
        "        self->characterData(userData, alt.data(), static_cast<int>(alt.size()));",
        "        self->characterData(userData, \"\", 0);",
    ),
]


def check_contracts(overrides: dict[pathlib.Path, str] | None = None) -> list[str]:
    overrides = overrides or {}

    def read(path: pathlib.Path) -> str:
        return overrides[path] if path in overrides else path.read_text(encoding="utf-8")

    parser = read(PARSER)
    parser_h = read(PARSER_H)
    factory = read(FACTORY)
    factory_h = read(FACTORY_H)
    decoder_h = read(DECODER_H)
    pixelcache_h = read(PIXELCACHE_H)
    epub_h = read(EPUB_H)
    epub_c = read(EPUB_C)
    zipfile_h = read(ZIPFILE_H)
    imageblock_h = read(IMAGEBLOCK_H)
    imageblock_c = read(IMAGEBLOCK_C)
    pathbuffers_h = read(PATHBUFFERS_H)

    failures: list[str] = []

    # Blocker 1: no throwing allocation on the image chain.
    for banned in ("jpegDecoder.reset(new ", "pngDecoder.reset(new "):
        if banned in factory:
            failures.append(f"ImageDecoderFactory.cpp: still uses {banned!r}")
    for needle in ("makeUniqueNoThrow<JpegToFramebufferConverter>()", "makeUniqueNoThrow<PngToFramebufferConverter>()"):
        if needle not in factory:
            failures.append(f"ImageDecoderFactory.cpp: missing {needle!r}")
    if "std::string pendingAnchorId" in parser_h:
        failures.append("ChapterHtmlSlimParser.h: the anchor id must be a fixed buffer, not std::string")
    if "char pendingAnchorId[kMaxAnchorIdLen]" not in parser_h:
        failures.append("ChapterHtmlSlimParser.h: missing the pendingAnchorId fixed buffer")
    if "new ParsedText" in parser:
        failures.append("ChapterHtmlSlimParser.cpp: ParsedText must use makeUniqueNoThrow")
    if "makeUniqueNoThrow<ParsedText>" not in parser:
        failures.append("ChapterHtmlSlimParser.cpp: missing makeUniqueNoThrow<ParsedText>")
    if "bool extractItemToFile(const char* itemHref, const char* destPath) const;" not in epub_h:
        failures.append("Epub.h: extractItemToFile needs an allocation-free const char* overload")
    if "bool Epub::extractItemToFile(const char* itemHref, const char* destPath) const" not in epub_c:
        failures.append("Epub.cpp: the const char* extractItemToFile must be defined")
    if "bool makeCachePath(const char* imagePath" not in imageblock_c or "std::string getCachePath" in imageblock_c:
        failures.append("ImageBlock.cpp: the .pxc path must be built into a fixed buffer")
    if "const char* cachePath = nullptr;" not in decoder_h or "std::string cachePath;" in decoder_h:
        failures.append("ImageToFramebufferDecoder.h: RenderConfig::cachePath must be a const char*")
    if "bool begin(const char* cachePath" not in pixelcache_h or "std::string cachePathStr" in pixelcache_h:
        failures.append("PixelCache.h: begin must take a const char* and store a fixed buffer")

    # Blocker 1b: long attribute strings must not be std::string.
    for banned in ("std::string classAttr", "std::string styleAttr", "std::string dirAttr"):
        if banned in parser:
            failures.append(f"ChapterHtmlSlimParser.cpp: {banned!r} still allocates")
    for needle in ("std::string_view classAttr", "std::string_view styleAttr", "std::string_view dirAttr"):
        if needle not in parser:
            failures.append(f"ChapterHtmlSlimParser.cpp: missing {needle!r}")

    # Blocker 2: OOM separated from a bad image.
    if "getDecoder(const char* imagePath, bool* outOfMemory" not in factory_h:
        failures.append("ImageDecoderFactory.h: getDecoder must report OOM through an out-param")
    if "bool* outOfMemory = nullptr) const;" not in epub_h:
        failures.append("Epub.h: readItemContentsToStream must report OOM through an out-param")
    if "getDimensions(const char* imagePath, ImageDimensions& dims, bool* outOfMemory" not in decoder_h:
        failures.append("ImageToFramebufferDecoder.h: getDimensions must report OOM through an out-param")
    if "bool* outOfMemory = nullptr);" not in zipfile_h:
        failures.append("ZipFile.h: readFileToStream must report OOM through an out-param")
    if "bool probeOom" not in parser or "else if (probeOom) {" not in parser:
        failures.append("ChapterHtmlSlimParser.cpp: the probe must separate OOM from a bad image")
    else:
        oom_start = parser.index("} else if (probeOom) {")
        oom_branch = parser[oom_start : parser.index("} else {", oom_start)]
        if "pageBuildFailed_ = true;" not in oom_branch:
            failures.append("ChapterHtmlSlimParser.cpp: a probe OOM must fail the build")
    if "Failed to get image dimensions" in parser:
        bad_start = parser.index("Failed to get image dimensions")
        bad_branch = parser[bad_start : parser.index("}", bad_start) + 1]
        if "pageBuildFailed_" in bad_branch:
            failures.append("ChapterHtmlSlimParser.cpp: a bad image must fall back, not fail the build")

    # Blocker 3: streaming resolve and guarded terminators.
    if "FsHelpers::resolveImagePath(" not in parser:
        failures.append("ChapterHtmlSlimParser.cpp: the raw URI must be resolved as a stream")
    if "if (resolvedOk) pathA[pathALen] = '\\0';" not in parser:
        failures.append("ChapterHtmlSlimParser.cpp: the resolved terminator write must be guarded")
    if "if (cachedOk) pathB[pathBLen] = '\\0';" not in parser:
        failures.append("ChapterHtmlSlimParser.cpp: the cached terminator write must be guarded")
    for needle in ("sizeof(pathA) - 1", "sizeof(pathB) - 1"):
        if needle not in parser:
            failures.append(f"ChapterHtmlSlimParser.cpp: missing terminator-reserving cap {needle!r}")
    if "inline bool resolveImagePath(" not in pathbuffers_h:
        failures.append("PathBuffers.h: resolveImagePath must exist")
    if "outLen = 0;" not in pathbuffers_h:
        failures.append("PathBuffers.h: a refused helper must reset outLen")

    # Blocker 4: the arena length check cannot wrap.
    if "srcLen >= PageElementArena::kBlockBytes" not in imageblock_c:
        failures.append("ImageBlock.cpp: the source path length check must compare srcLen, not srcLen + 1")
    if "srcLen + 1 > PageElementArena::kBlockBytes" in imageblock_c:
        failures.append("ImageBlock.cpp: srcLen + 1 wraps at UINT32_MAX")

    # Alt text is streamed, not dropped by a fixed buffer.
    if "self->characterData(userData, alt.data()," not in parser:
        failures.append("ChapterHtmlSlimParser.cpp: the alt label must be streamed, not buffered")
    if "Alt text too long" in parser:
        failures.append("ChapterHtmlSlimParser.cpp: the alt label must not be dropped by a fixed buffer")

    # The source href lives in the arena.
    if "char* srcPath = nullptr;" not in imageblock_h or "char srcPath[kMaxPathLen]" in imageblock_h:
        failures.append("ImageBlock.h: the source href must be arena-owned")
    if "arena.take(len + 1" not in imageblock_c:
        failures.append("ImageBlock.cpp: the source href must be copied into the page arena")

    return failures


def main() -> int:
    failures = check_contracts()
    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1
    print("  ok   contracts hold on the current source")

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
