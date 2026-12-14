#!/usr/bin/env python3
"""The token-growth admission must be wired into ParsedText, not only into its own math.

Two runs over identical CJK words: a healthy heap keeps every token with contiguous
offsets, the on-device heaps (692 B / 468 B / below the minimum growth) drop tokens
and allocate nothing on the refused branch. Reversing any guard condition in the
wiring breaks one of these assertions.
"""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST_DIR = ROOT / "test" / "parsed_text_token_growth"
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
    TEST_DIR / "TokenGrowthTest.cpp",
    ROOT / "lib" / "Epub" / "Epub" / "ParsedText.cpp",
    ROOT / "lib" / "Epub" / "Epub" / "WordArena.cpp",
    ROOT / "lib" / "hal" / "HeapInventory.cpp",
    ROOT / "lib" / "Utf8" / "Utf8.cpp",
]


def main() -> int:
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

    with tempfile.TemporaryDirectory(prefix="token-growth-wiring-") as temp_dir:
        binary = Path(temp_dir) / "TokenGrowthTest"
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
