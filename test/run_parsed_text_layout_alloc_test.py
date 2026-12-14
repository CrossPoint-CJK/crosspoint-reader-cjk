#!/usr/bin/env python3
"""Guard the SD-font prewarm step of paragraph layout against per-word allocation."""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST_DIR = ROOT / "test" / "parsed_text_layout_alloc"
STUBS = ROOT / "test" / "support" / "host_stubs"
INCLUDES = [
    TEST_DIR,
    STUBS,
    ROOT / "lib" / "Epub" / "Epub",
    ROOT / "lib" / "Epub",
    ROOT / "lib" / "EpdFont",
    ROOT / "lib" / "GfxRenderer",
    ROOT / "lib" / "Utf8",
    ROOT / "lib" / "MiniBidi",
    ROOT / "lib" / "hal",
    ROOT / "lib",
]
SOURCES = [
    TEST_DIR / "ParsedTextLayoutAllocTest.cpp",
    ROOT / "lib" / "Epub" / "Epub" / "ParsedText.cpp",
    ROOT / "lib" / "Epub" / "Epub" / "WordArena.cpp",
    ROOT / "lib" / "hal" / "HeapInventory.cpp",
    ROOT / "lib" / "Utf8" / "Utf8.cpp",
]
CONTRACTS = [
    (ROOT / "lib" / "GfxRenderer" / "GfxRenderer.h",
     "void ensureSdCardFontReady(int fontId, const char* wordArena, const uint32_t* wordOffsets, uint32_t wordCount,"),
    (ROOT / "lib" / "EpdFont" / "SdCardFont.h",
     "int buildAdvanceTable(const char* wordArena, const uint32_t* wordOffsets, uint32_t wordCount, bool includeHyphen,"),
    (ROOT / "lib" / "Epub" / "Epub" / "ParsedText.cpp",
     "renderer.ensureSdCardFontReady(fontId, &ParsedText::wordAt, const_cast<ParsedText*>(this),"),
    # Pins the known per-token shaping cost this task does not change.
    (ROOT / "lib" / "GfxRenderer" / "GfxRenderer.cpp", "token.assign(start, p - start);"),
]


def present_contracts() -> list[str]:
    failures = []
    for path, needle in CONTRACTS:
        if needle not in path.read_text(encoding="utf-8"):
            failures.append(f"missing contract in {path.relative_to(ROOT)}: {needle}")
    parsed = (ROOT / "lib" / "Epub" / "Epub" / "ParsedText.cpp").read_text(encoding="utf-8")
    if "std::vector<std::string> sdCardWords;" in parsed:
        failures.append("ParsedText still builds a per-word vector<string> for the SD prewarm")
    return failures


def compile_and_run(binary: Path, compiler: str) -> int:
    command = [compiler, # -O0 keeps the allocation counting honest: at -O2 the compiler may elide
    # the vector<std::string> construction the test uses as the "before" cost.
    "-std=c++20", "-O0", "-Wall", "-Wextra", "-Wno-mismatched-new-delete", *[f"-I{path}" for path in INCLUDES],
               *[str(path) for path in SOURCES], "-o", str(binary)]
    build = subprocess.run(command, cwd=ROOT, text=True, capture_output=True)
    sys.stdout.write(build.stdout)
    sys.stderr.write(build.stderr)
    if build.returncode != 0:
        return build.returncode
    run = subprocess.run([str(binary)], cwd=ROOT, text=True, capture_output=True)
    sys.stdout.write(run.stdout)
    sys.stderr.write(run.stderr)
    return run.returncode


def main() -> int:
    failures = present_contracts()
    if failures:
        for failure in failures:
            print(failure, file=sys.stderr)
        return 1

    compiler = next((name for name in ("g++", "clang++", "c++") if subprocess.run(
        ["sh", "-c", f"command -v {name}"], capture_output=True).returncode == 0), None)
    if compiler is None:
        print("No host C++ compiler found; run the PlatformIO firmware build instead", file=sys.stderr)
        return 1
    with tempfile.TemporaryDirectory(prefix="parsed-text-layout-alloc-") as temp_dir:
        return compile_and_run(Path(temp_dir) / "ParsedTextLayoutAllocTest", compiler)


if __name__ == "__main__":
    raise SystemExit(main())
