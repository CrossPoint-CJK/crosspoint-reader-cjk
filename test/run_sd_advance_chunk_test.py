#!/usr/bin/env python3
"""Host test for the chunked advance-table scan in SdCardFont.cpp.

The scan block is extracted from the real firmware source, so the compiled code
is the one the device runs; the SD backend is replaced by a recording stub.
"""

import pathlib
import re
import shutil
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
source = root / "lib" / "EpdFont" / "SdCardFont.cpp"
test_source = root / "test" / "sd_advance_chunk" / "AdvanceTableChunkTest.cpp"
compiler = next((path for name in ("clang++", "g++", "c++") if (path := shutil.which(name))), None)

BEGIN = "// --- advance table scan ---"
END = "// --- end advance table scan ---"


def extract_scan_block() -> str:
    text = source.read_text(encoding="utf-8")
    start = text.index(BEGIN)
    stop = text.index(END, start)
    return text[start + len(BEGIN) : stop]


def check_wiring() -> None:
    text = source.read_text(encoding="utf-8")
    match = re.search(r"int SdCardFont::buildAdvanceTableRange\([^\{]+\{(?P<body>.*?)\n\}\n", text, re.S)
    if not match:
        raise SystemExit("buildAdvanceTableRange not found")
    body = match.group("body")
    required = [
        "AdvanceTableScan scan;",
        "scan.appendText(asCStr(*it), flush);",
        "scan.finish(flush);",
        "uint32_t tail[2];",
        "saturationLogged = true;",
        "ADVANCE_CACHE_LIMIT",
    ]
    for needle in required:
        if needle not in body:
            raise SystemExit(f"buildAdvanceTableRange missing: {needle}")
    if '"buildAdvanceTable: advance table saturated (%u codepoints per style), rest stays on-demand"' not in body:
        raise SystemExit("saturation log missing from buildAdvanceTableRange")
    if "new (std::nothrow) uint32_t[" in body:
        raise SystemExit("buildAdvanceTableRange still allocates one contiguous codepoint buffer")
    if "ADVANCE_SCAN_MAX_CODEPOINTS" in text:
        raise SystemExit("the scan-wide 4096 cap must be gone")
    if body.count("includeSpace && !scan.sawSpace") != 1 or body.count("includeHyphen && !scan.sawHyphen") != 1:
        raise SystemExit("space/hyphen must be injected exactly once, after the scan")


if compiler is None:
    raise SystemExit("No host C++ compiler found")

if not test_source.is_file():
    raise SystemExit(f"missing test source: {test_source}")

check_wiring()

with tempfile.TemporaryDirectory() as temp_dir:
    temp = pathlib.Path(temp_dir)
    block = temp / "advance_scan_block.h"
    block.write_text(
        "#pragma once\n#include <Utf8.h>\n#include <cstdint>\n" + extract_scan_block(), encoding="utf-8"
    )
    binary = temp / "AdvanceTableChunkTest.exe"
    subprocess.run(
        [
            compiler,
            "-std=c++20",
            "-O2",
            "-Wall",
            "-Wextra",
            "-pedantic",
            f"-I{temp}",
            f"-I{root / 'lib/Utf8'}",
            str(test_source),
            str(root / "lib/Utf8/Utf8.cpp"),
            "-o",
            str(binary),
        ],
        check=True,
    )
    subprocess.run([str(binary)], check=True)

print("ADVANCE_TABLE_CHUNK_OK")
