#!/usr/bin/env python3

import pathlib
import shutil
import subprocess
import tempfile


root = pathlib.Path(__file__).resolve().parents[1]
source = root / "test" / "sd_font_registry_layout" / "SdFontRegistryLayoutTest.cpp"
compiler = next((path for name in ("clang++", "g++", "c++") if (path := shutil.which(name))), None)

if compiler is None:
    raise SystemExit("No host C++ compiler found")

with tempfile.TemporaryDirectory() as temp_dir:
    binary = pathlib.Path(temp_dir) / "SdFontRegistryLayoutTest.exe"
    subprocess.run(
        [compiler, "-std=c++20", "-O2", "-Wall", "-Wextra", "-pedantic", f"-I{root}", str(source), "-o",
         str(binary)],
        check=True,
    )
    subprocess.run([str(binary)], check=True)

registry = (root / "lib" / "EpdFont" / "SdCardFontRegistry.h").read_text(encoding="utf-8")
if "std::string path;" in registry:
    raise SystemExit("SdCardFontFileInfo still stores a full path string")
if "filePath(const SdCardFontFileInfo&" not in registry:
    raise SystemExit("registry does not rebuild the path on demand")

print("SD_FONT_REGISTRY_LAYOUT_OK")
