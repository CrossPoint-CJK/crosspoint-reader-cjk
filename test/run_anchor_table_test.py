#!/usr/bin/env python3
"""AnchorTable: insertion order, byte-identical names, block-backed storage."""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCES = [
    ROOT / "test" / "anchor_table" / "AnchorTableTest.cpp",
    ROOT / "lib" / "Epub" / "Epub" / "WordArena.cpp",
    ROOT / "lib" / "hal" / "HeapInventory.cpp",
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
    with tempfile.TemporaryDirectory(prefix="anchor-table-") as temp_dir:
        binary = Path(temp_dir) / "AnchorTableTest"
        build = subprocess.run(
            [
                compiler,
                "-std=c++20",
                "-O0",
                "-Wall",
                "-Wextra",
                f"-I{ROOT / 'lib' / 'Epub' / 'Epub'}",
                f"-I{ROOT / 'lib' / 'EpdFont'}",
                f"-I{ROOT / 'lib' / 'hal'}",
                f"-I{ROOT / 'test' / 'support' / 'host_stubs'}",
                *[str(path) for path in SOURCES],
                "-o",
                str(binary),
            ],
            cwd=ROOT,
            text=True,
            capture_output=True,
        )
        sys.stderr.write(build.stderr)
        if build.returncode != 0:
            return build.returncode
        run = subprocess.run([str(binary)], cwd=ROOT, text=True, capture_output=True)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        return run.returncode


if __name__ == "__main__":
    sys.exit(main())
