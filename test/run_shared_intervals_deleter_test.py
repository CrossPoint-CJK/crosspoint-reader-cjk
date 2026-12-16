#!/usr/bin/env python3

import pathlib
import shutil
import subprocess
import tempfile


root = pathlib.Path(__file__).resolve().parents[1]
source = root / "test" / "shared_intervals" / "SharedIntervalsDeleterTest.cpp"
impl = root / "lib" / "EpdFont" / "SharedIntervals.cpp"
compiler = next((path for name in ("clang++", "g++", "c++") if (path := shutil.which(name))), None)
if compiler is None:
    raise SystemExit("No host C++ compiler found")

with tempfile.TemporaryDirectory() as temp_dir:
    binary = pathlib.Path(temp_dir) / "SharedIntervalsDeleterTest.exe"
    subprocess.run([compiler, "-std=c++20", "-O2", "-Wall", "-Wextra", "-pedantic", f"-I{root}", str(source),
                    str(impl), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)

source_text = impl.read_text(encoding="utf-8")
if "slot->deleter(slot->bytes);" not in source_text:
    raise SystemExit("release does not call the stored deleter")
if "delete[] slot->bytes;" in source_text:
    raise SystemExit("release still deletes the buffer as uint8_t[]")
header = (root / "lib" / "EpdFont" / "SharedIntervals.h").read_text(encoding="utf-8")
if "void (*deleter)(void*)" not in header:
    raise SystemExit("adopt does not accept a typed deleter")
if "void (*deleter)(void*) = nullptr" in header:
    raise SystemExit("adopt still has a default deleter that can silently delete as uint8_t[]")
if "slot->deleter = deleter;" not in source_text:
    raise SystemExit("adopt does not store the caller's deleter verbatim")
print("SHARED_INTERVALS_DELETER_OK")
