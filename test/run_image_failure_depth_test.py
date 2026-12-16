#!/usr/bin/env python3
"""Image placement failures must keep the XML depth contract and fail the build.

startElement consumes exactly one depth level per element and endElement always decrements
it. The image failure paths used to return straight out, skipping the increment, so the
depth went negative and later elements matched the wrong close tag while the section still
committed a cache that silently lacked the image. Each path now sets pageBuildFailed_ (the
build fails instead of caching) and runs the same skip bookkeeping. Page allocation is
nothrow, and the image paths are fixed inline buffers so the deserialize path never grows a
throwing std::string.

Reversal: changing any failure path back to a bare return drops the depth bookkeeping and
fails the depth assertions below.
"""

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PARSER = (ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.cpp").read_text(encoding="utf-8")
PARSER_H = (ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.h").read_text(encoding="utf-8")
SECTION = (ROOT / "lib" / "Epub" / "Epub" / "Section.cpp").read_text(encoding="utf-8")
IMAGE_BLOCK_H = (ROOT / "lib" / "Epub" / "Epub" / "blocks" / "ImageBlock.h").read_text(encoding="utf-8")
IMAGE_BLOCK_C = (ROOT / "lib" / "Epub" / "Epub" / "blocks" / "ImageBlock.cpp").read_text(encoding="utf-8")
DECODER_H = (ROOT / "lib" / "Epub" / "Epub" / "converters" / "ImageToFramebufferDecoder.h").read_text(
    encoding="utf-8"
)
PAGE_H = (ROOT / "lib" / "Epub" / "Epub" / "Page.h").read_text(encoding="utf-8")

failures: list[str] = []


def failure_block(needle: str) -> str:
    start = PARSER.index(needle)
    end = PARSER.index("return;", start)
    return PARSER[start:end]


# #1 Every image failure path keeps the depth contract and marks the build failed.
for needle in (
    "if (blockMemory == nullptr) {",
    "if (imageMemory == nullptr) {",
    "if (!self->currentPage->elements.push_back(pageImage)) {",
    "if (imageBlock == nullptr) {",
):
    try:
        block = failure_block(needle)
    except ValueError:
        failures.append(f"ChapterHtmlSlimParser.cpp: image failure path {needle!r} is gone")
        continue
    if "self->depth += 1;" not in block:
        failures.append(f"ChapterHtmlSlimParser.cpp: {needle!r} must consume one XML depth level")
    if "self->skipUntilDepth = self->depth;" not in block:
        failures.append(f"ChapterHtmlSlimParser.cpp: {needle!r} must set skipUntilDepth")
    if "pageBuildFailed_ = true;" not in block:
        failures.append(f"ChapterHtmlSlimParser.cpp: {needle!r} must fail the build")

# The image page-allocation failures keep the depth contract too (newPage fails the build).
for needle in ('if (!self->newPage("image page break")) {', 'if (!self->newPage("image page")) {'):
    try:
        block = failure_block(needle)
    except ValueError:
        failures.append(f"ChapterHtmlSlimParser.cpp: {needle!r} is gone")
        continue
    if "self->depth += 1;" not in block or "self->skipUntilDepth = self->depth;" not in block:
        failures.append(f"ChapterHtmlSlimParser.cpp: {needle!r} must consume one XML depth level")

if "ParseErrorReason::ImageOom" not in PARSER:
    failures.append("ChapterHtmlSlimParser.cpp: an unplaced image must report ImageOom")
if "ImageOom" not in PARSER_H:
    failures.append("ChapterHtmlSlimParser.h: the enum must declare ImageOom")
if "case ChapterHtmlSlimParser::ParseErrorReason::ImageOom:" not in SECTION:
    failures.append("Section.cpp: ImageOom must map to a fail site")
# The failure is checked after XML_ParseBuffer on every step, so a page that failed mid-buffer
# and one that failed on the final (done) buffer both return Error, not Done.
parse_step = PARSER[PARSER.index("ChapterHtmlSlimParser::ParseStatus ChapterHtmlSlimParser::parseStep") :]
parse_buffer = parse_step.index("XML_ParseBuffer(xmlParser_")
page_failed = parse_step.index("if (pageBuildFailed_) {")
return_done = parse_step.index("return done ? ParseStatus::Done")
if not (parse_buffer < page_failed < return_done):
    failures.append("ChapterHtmlSlimParser.cpp: pageBuildFailed_ must be checked on every parse step")

# #2 Page allocation is nothrow and its failure reaches the build state.
for banned in ("currentPage.reset(new Page())", "currentPage.reset(new (std::nothrow) Page())"):
    if banned in PARSER:
        failures.append(f"ChapterHtmlSlimParser.cpp: bare page allocation remains ({banned})")
if "currentPage = makeUniqueNoThrow<Page>();" not in PARSER:
    failures.append("ChapterHtmlSlimParser.cpp: newPage must use makeUniqueNoThrow")
if "bool ChapterHtmlSlimParser::newPage(const char* what)" not in PARSER:
    failures.append("ChapterHtmlSlimParser.cpp: newPage must be defined")
if "pageBuildFailed_ = true;" not in PARSER[PARSER.index("bool ChapterHtmlSlimParser::newPage") :][:600]:
    failures.append("ChapterHtmlSlimParser.cpp: newPage must fail the build on allocation failure")

# #3 The image paths are fixed, fail-able storage: no throwing string growth on load.
for needle in ("static constexpr size_t kMaxPathLen", "char imagePath[kMaxPathLen]", "char srcPath[kMaxPathLen]"):
    if needle not in IMAGE_BLOCK_H:
        failures.append(f"ImageBlock.h: missing {needle!r}")
if "std::string imagePath" in IMAGE_BLOCK_H or "std::string srcPath" in IMAGE_BLOCK_H:
    failures.append("ImageBlock.h: the paths must not be std::string (throwing growth)")
deserialize = IMAGE_BLOCK_C[IMAGE_BLOCK_C.index("bool ImageBlock::deserializeInto") :]
if "resize(" in deserialize:
    failures.append("ImageBlock.cpp: deserializeInto must not resize a std::string")
if "decodeToFramebuffer(const char* imagePath" not in DECODER_H:
    failures.append("ImageToFramebufferDecoder.h: decodeToFramebuffer must take a const char* path")
if "static_assert(sizeof(ImageBlock) <= PageElementArena::kBlockBytes" not in PAGE_H:
    failures.append("Page.h: ImageBlock must fit one page-arena block (static_assert)")

if failures:
    for failure in failures:
        print(f"FAIL: {failure}", file=sys.stderr)
    sys.exit(1)

print("IMAGE_FAILURE_DEPTH_OK")
