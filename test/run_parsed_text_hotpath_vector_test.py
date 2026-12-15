#!/usr/bin/env python3
"""ParsedText must have no flat std::vector storage left on its layout path.

Every line/paragraph container lives in SmallChunkArray 512 B blocks, and TextBlock
gained a chunked-column constructor that flattens the same way as its vector overload.
This scan pins those types, the chunked TextBlock/BidiUtils boundary, and the tiny
SmallChunkArray object layout (an inline 64-pointer table made sizeof(ParsedText) a
2928 B allocation), and rejects any std::vector variable declaration in ParsedText.
"""

from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


PARSED_H = read("lib/Epub/Epub/ParsedText.h")
PARSED_CPP = read("lib/Epub/Epub/ParsedText.cpp")
TEXTBLOCK_H = read("lib/Epub/Epub/blocks/TextBlock.h")
TEXTBLOCK_CPP = read("lib/Epub/Epub/blocks/TextBlock.cpp")
BIDI_H = read("lib/MiniBidi/BidiUtils.h")
BIDI_CPP = read("lib/MiniBidi/BidiUtils.cpp")
CHUNK_H = read("lib/EpdFont/SmallChunkArray.h")

CONTRACTS = [
    (PARSED_H, "TextBlockWords reorderedWordsScratch;"),
    (PARSED_H, "TextBlockStyles reorderedStylesScratch;"),
    (PARSED_H, "SmallChunkArray<uint16_t, 512> reorderedWidthsScratch;"),
    (PARSED_H, "SmallChunkArray<uint8_t, 512> reorderedContinuesScratch;"),
    (PARSED_H, "SmallChunkArray<uint8_t, 512> reorderedNoSpaceBeforeScratch;"),
    (PARSED_H, "SmallChunkArray<uint8_t, 512> reorderedFocusSuffixScratch;"),
    (PARSED_H, "SmallChunkArray<uint16_t, 512> visualOrderScratch;"),
    (PARSED_H, "static_assert(sizeof(ParsedText) <= 512"),
    (PARSED_CPP, "TextBlockWords lineWords;"),
    (PARSED_CPP, "SmallChunkArray<char, 512> lineTextPool;"),
    (PARSED_CPP, "char sanitized[MAX_WORD_SIZE + 2];"),
    (PARSED_CPP, "char prefixBuf[MAX_WORD_SIZE + 2];"),
    (PARSED_CPP, "TextBlockXPos lineXPos;"),
    (PARSED_CPP, "TextBlockWords outWords;"),
    (PARSED_CPP, "TextBlockFocusBoundary outBoundaries;"),
    (TEXTBLOCK_H, "using TextBlockWords = SmallChunkArray<std::string_view, 512>;"),
    (TEXTBLOCK_H, "using TextBlockXPos = SmallChunkArray<int16_t, 512>;"),
    (TEXTBLOCK_H, "using TextBlockStyles = SmallChunkArray<EpdFontFamily::Style, 512>;"),
    (TEXTBLOCK_H, "using TextBlockFocusBoundary = SmallChunkArray<uint8_t, 512>;"),
    (TEXTBLOCK_H, "using TextBlockFocusSuffixX = SmallChunkArray<uint16_t, 512>;"),
    (TEXTBLOCK_H, "explicit TextBlock(const std::vector<std::string>& words"),
    (TEXTBLOCK_H, "explicit TextBlock(const TextBlockWords& words"),
    (TEXTBLOCK_CPP, "flatten(words, wordXpos, wordStyles, focusBoundary, focusSuffixX);"),
    (BIDI_H, "bool computeVisualWordOrder(const SmallChunkArray<std::string_view, 512>& words"),
    (BIDI_H, "SmallChunkArray<uint16_t, 512>& visualOrder);"),
    (BIDI_CPP, "bool computeVisualWordOrder(const SmallChunkArray<std::string_view, 512>& words"),
    (CHUNK_H, "T** table_ = nullptr;"),
    (read("lib/Epub/Epub/hyphenation/Hyphenator.h"), "breakOffsets(std::string_view word, bool includeFallback"),
    (read("lib/Epub/Epub/hyphenation/HyphenationCommon.h"), "collectCodepoints(std::string_view word)"),
]

failures: list[str] = []
for text, needle in CONTRACTS:
    if needle not in text:
        failures.append(f"missing contract: {needle}")

for banned in ("ownedLineTextScratch", "std::string cleaned(word)", "std::string sanitized(word)"):
    if banned in PARSED_H or banned in PARSED_CPP:
        failures.append(f"hot-path string/pool must stay stack/block-chained: {banned}")

for name, text in (("ParsedText.h", PARSED_H), ("ParsedText.cpp", PARSED_CPP)):
    declared = re.findall(r"std::vector<[^>]*>\s+(\w+)\s*;", text)
    if declared:
        failures.append(f"{name}: flat std::vector declaration(s) must stay chunked: {declared}")

if "blocks_[" in CHUNK_H or "blocks_[kMaxBlocks]" in CHUNK_H:
    failures.append("SmallChunkArray must keep its block pointer table off the object (heap table)")

if failures:
    for failure in failures:
        print(f"FAIL: {failure}", file=sys.stderr)
    sys.exit(1)

print("PARSED_TEXT_HOTPATH_VECTOR_OK")
