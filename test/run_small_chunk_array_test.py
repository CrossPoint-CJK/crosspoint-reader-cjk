#!/usr/bin/env python3
"""SmallChunkArray: <=512 B blocks, byte-exact vs flat, clean failure under a budget."""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST_DIR = ROOT / "test" / "small_chunk_array"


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
    parsed = (ROOT / "lib" / "Epub" / "Epub" / "ParsedText.h").read_text(encoding="utf-8")
    if "using WordWidths = SmallChunkArray<uint16_t, 512>;" not in parsed:
        print("ParsedText.h: WordWidths must stay SmallChunkArray<uint16_t, 512>", file=sys.stderr)
        return 1
    with tempfile.TemporaryDirectory(prefix="chunk-array-") as temp_dir:
        binary = Path(temp_dir) / "ChunkArrayTest"
        build = subprocess.run(
            [
                compiler,
                "-std=c++20",
                "-O0",
                "-Wall",
                "-Wextra",
                "-Wno-mismatched-new-delete",
                f"-I{ROOT / 'lib' / 'EpdFont'}",
                str(TEST_DIR / "ChunkArrayTest.cpp"),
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
