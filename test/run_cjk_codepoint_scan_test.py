#!/usr/bin/env python3

import pathlib
import shutil
import subprocess
import tempfile


root = pathlib.Path(__file__).resolve().parents[1]
source = root / "test" / "cjk_codepoint_scan" / "CjkCodepointScanTest.cpp"
compiler = next((path for name in ("clang++", "g++", "c++") if (path := shutil.which(name))), None)

if compiler is None:
    raise SystemExit("No host C++ compiler found")

with tempfile.TemporaryDirectory() as temp_dir:
    binary = pathlib.Path(temp_dir) / "CjkCodepointScanTest.exe"
    subprocess.run(
        [
            compiler,
            "-std=c++20",
            "-O2",
            "-Wall",
            "-Wextra",
            "-pedantic",
            f"-I{root / 'lib/GfxRenderer'}",
            f"-I{root / 'lib/EpdFont'}",
            f"-I{root / 'lib/Utf8'}",
            f"-I{root / 'lib/InflateReader'}",
            f"-I{root / 'lib/uzlib/src'}",
            f"-I{root / 'test/cjk_codepoint_scan/stubs'}",
            f"-I{root / 'test/support/host_stubs'}",
            str(source),
            str(root / "lib/Utf8/Utf8.cpp"),
            str(root / "lib/GfxRenderer/FontCacheManager.cpp"),
            "-o",
            str(binary),
        ],
        check=True,
    )
    subprocess.run([str(binary)], check=True)

print("CJK_CODEPOINT_SCAN_OK")
