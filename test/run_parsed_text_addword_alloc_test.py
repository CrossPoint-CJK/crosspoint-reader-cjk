#!/usr/bin/env python3
"""addWord() must not allocate for ordinary words.

NFC composition used to build two std::strings per word behind a guard that under-estimated
the request; a device run aborted with request=64 maxAlloc=60. This compiles the real
ParsedText with a counting allocator and asserts zero allocations for mark-free, precomposed
and NFD words.
"""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST_DIR = ROOT / "test" / "parsed_text_addword_alloc"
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
    TEST_DIR / "AddWordAllocTest.cpp",
    ROOT / "lib" / "Epub" / "Epub" / "ParsedText.cpp",
    ROOT / "lib" / "Epub" / "Epub" / "WordArena.cpp",
    ROOT / "lib" / "hal" / "HeapInventory.cpp",
    ROOT / "lib" / "Utf8" / "Utf8.cpp",
]


def check_contracts() -> list[str]:
    failures = []
    parsed = (ROOT / "lib" / "Epub" / "Epub" / "ParsedText.cpp").read_text(encoding="utf-8")
    for needle in ("utf8HasCombiningMark(inputWord)", "utf8ComposeNfcTo(inputWord, composedBuf, sizeof(composedBuf))"):
        if needle not in parsed:
            failures.append(f"ParsedText.cpp: addWord must use the stack composer ({needle})")
    for banned in ("std::string word = utf8ComposeNfc", "utf8ComposeNfc(std::string(inputWord))"):
        if banned in parsed:
            failures.append(f"ParsedText.cpp: addWord must not allocate per word ({banned})")
    return failures


def main() -> int:
    failures = check_contracts()
    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1

    compiler = next(
        (
            name
            for name in ("g++", "clang++", "c++")
            if subprocess.run(["sh", "-c", f"command -v {name}"], capture_output=True).returncode == 0
        ),
        None,
    )
    if compiler is None:
        print("No host C++ compiler found", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory(prefix="parsed-text-addword-alloc-") as temp_dir:
        binary = Path(temp_dir) / "AddWordAllocTest"
        command = [
            compiler,
            "-std=c++20",
            "-O0",
            "-Wall",
            "-Wextra",
            "-Wno-mismatched-new-delete",
            *[f"-I{path}" for path in INCLUDES],
            *[str(path) for path in SOURCES],
            "-o",
            str(binary),
        ]
        build = subprocess.run(command, cwd=ROOT, text=True, capture_output=True)
        sys.stdout.write(build.stdout)
        sys.stderr.write(build.stderr)
        if build.returncode != 0:
            return build.returncode
        run = subprocess.run([str(binary)], cwd=ROOT, text=True, capture_output=True)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        return run.returncode


if __name__ == "__main__":
    sys.exit(main())
