#!/usr/bin/env python3
"""The image path builders must be allocation-free.

The host test overrides every operator new to abort, so a single heap request in the path
builders would terminate it. It drives the real FsHelpers buffer helpers (the same ones the
parser calls): normal resolve, ".." collapse, an over-long path refused without truncation,
an empty src, the cached-name build, and the overflow refusals.
"""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST_DIR = ROOT / "test" / "image_path_build"
INCLUDES = [TEST_DIR, ROOT / "lib" / "FsHelpers"]
SOURCES = [TEST_DIR / "PathBuildTest.cpp"]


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

    with tempfile.TemporaryDirectory(prefix="image-path-build-") as temp_dir:
        binary = Path(temp_dir) / "PathBuildTest"
        command = [
            compiler,
            "-std=c++20",
            "-O0",
            "-Wall",
            "-Wextra",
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
