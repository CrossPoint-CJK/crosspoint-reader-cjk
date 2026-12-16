#!/usr/bin/env python3

import pathlib
import shutil
import subprocess
import tempfile


root = pathlib.Path(__file__).resolve().parents[1]
source = root / "test" / "small_chunk_array" / "SmallChunkArrayResizeTest.cpp"
compiler = next((path for name in ("clang++", "g++", "c++") if (path := shutil.which(name))), None)
if compiler is None:
    raise SystemExit("No host C++ compiler found")

with tempfile.TemporaryDirectory() as temp_dir:
    binary = pathlib.Path(temp_dir) / "SmallChunkArrayResizeTest.exe"
    subprocess.run([compiler, "-std=c++20", "-O2", "-Wall", "-Wextra", "-pedantic", f"-I{root}", str(source), "-o",
                    str(binary)], check=True)
    subprocess.run([str(binary)], check=True)

header = (root / "lib" / "EpdFont" / "SmallChunkArray.h").read_text(encoding="utf-8")
if "if (count == 0) {\n    size_ = 0;" not in header:
    raise SystemExit("resize(0) does not shrink the array")
print("SMALL_CHUNK_ARRAY_RESIZE_OK")
