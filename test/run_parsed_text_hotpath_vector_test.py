#!/usr/bin/env python3
"""ParsedText's hot path must not grow flat std::vector buffers.

The device heap cannot supply a >512 B contiguous block while laying out a dense
paragraph, so every paragraph- or line-sized container in ParsedText is either a
SmallChunkArray (512 B blocks) or a flat vector whose single reserve() is admitted
through heapAllowsGrowth() before TextBlock/BidiUtils consume it. This script scans
the real sources: an unlisted std::vector declaration, a missing admission, or a
chunked type that silently reverted to std::vector fails the check.
"""

from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
HEADER = (ROOT / "lib" / "Epub" / "Epub" / "ParsedText.h").read_text(encoding="utf-8")
SOURCE = (ROOT / "lib" / "Epub" / "Epub" / "ParsedText.cpp").read_text(encoding="utf-8")

# Flat vectors allowed only at the TextBlock / BidiUtils boundary, where their reserve()
# must be preceded by a heapAllowsGrowth() admission.
FLAT_ALLOWLIST = {
    "reorderedWordsScratch",
    "reorderedStylesScratch",
    "visualOrderScratch",
    "lineWords",
    "lineWordStyles",
    "lineXPos",
    "outWords",
    "outXPos",
    "outStyles",
    "outBoundaries",
    "outSuffixX",
}

# Paragraph- and line-sized containers that must stay block-chained.
CHUNKED_CONTRACTS = [
    (HEADER, "using LineBreaks = SmallChunkArray<size_t, 512>;"),
    (HEADER, "SmallChunkArray<uint16_t, 512> reorderedWidthsScratch;"),
    (HEADER, "SmallChunkArray<uint8_t, 512> reorderedContinuesScratch;"),
    (HEADER, "SmallChunkArray<uint8_t, 512> reorderedNoSpaceBeforeScratch;"),
    (HEADER, "SmallChunkArray<uint8_t, 512> reorderedFocusSuffixScratch;"),
    (SOURCE, "SmallChunkArray<int, 512> dp;"),
    (SOURCE, "SmallChunkArray<size_t, 512> ans;"),
    (SOURCE, "SmallChunkArray<uint32_t, 512> newOffsets;"),
]

failures: list[str] = []

for text, needle in CHUNKED_CONTRACTS:
    if needle not in text:
        failures.append(f"missing chunked contract: {needle}")

decl_re = re.compile(r"std::vector<[^>]*>\s+(\w+)\s*;")
declared = set(decl_re.findall(HEADER)) | set(decl_re.findall(SOURCE))
extra = declared - FLAT_ALLOWLIST
if extra:
    failures.append(f"unexpected flat std::vector declaration(s) in ParsedText: {sorted(extra)}")
missing = FLAT_ALLOWLIST - declared
if missing:
    failures.append(f"expected boundary std::vector no longer declared: {sorted(missing)}")

source_lines = SOURCE.splitlines()
for name in sorted(declared & FLAT_ALLOWLIST):
    reserve_lines = [i for i, line in enumerate(source_lines) if f"{name}.reserve(" in line]
    if not reserve_lines:
        failures.append(f"{name}: no reserve() found in ParsedText.cpp")
        continue
    for index in reserve_lines:
        window = "\n".join(source_lines[max(0, index - 20) : index + 1])
        if "heapAllowsGrowth(" not in window:
            failures.append(f"{name}: reserve() at ParsedText.cpp:{index + 1} has no heapAllowsGrowth() admission")

# The paragraph-sized DP/break-index tables must never be declared as flat vectors again.
for banned in ("lineBreakIndices", "dp", "ans", "newOffsets"):
    if re.search(rf"std::vector<[^>]*>\s+{banned}\s*;", HEADER + SOURCE):
        failures.append(f"{banned} must stay a SmallChunkArray, not std::vector")

if failures:
    for failure in failures:
        print(f"FAIL: {failure}", file=sys.stderr)
    sys.exit(1)

print("PARSED_TEXT_HOTPATH_VECTOR_OK")
