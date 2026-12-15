#!/usr/bin/env python3
"""Glyph bitmap accessor: identity without a resolver, deferred with one."""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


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
    with tempfile.TemporaryDirectory(prefix="bitmap-accessor-") as temp_dir:
        binary = Path(temp_dir) / "BitmapAccessorTest"
        build = subprocess.run(
            [
                compiler,
                "-std=c++20",
                "-O0",
                "-Wall",
                "-Wextra",
                "-Wno-non-c-typedef-for-linkage",
                f"-I{ROOT / 'lib' / 'EpdFont'}",
                str(ROOT / "test" / "bitmap_accessor" / "BitmapAccessorTest.cpp"),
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
