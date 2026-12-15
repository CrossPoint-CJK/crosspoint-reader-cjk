#!/usr/bin/env python3
"""Paragraph layout must not make any single heap request larger than 512 B.

A 500-word paragraph needs 84 break indices and DP tables long enough to span several
blocks. The host test measures every allocation inside layoutAndExtractLines; a 1 KiB
chunk size or a flat vector growing past 512 B fails the maxRequest assertion.
"""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST_DIR = ROOT / "test" / "parsed_text_layout_budget"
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
    TEST_DIR / "LayoutBudgetTest.cpp",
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

    with tempfile.TemporaryDirectory(prefix="parsed-text-layout-budget-") as temp_dir:
        binary = Path(temp_dir) / "LayoutBudgetTest"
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
