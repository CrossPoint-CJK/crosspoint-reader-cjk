#!/usr/bin/env python3

import pathlib
import shutil
import subprocess
import tempfile


root = pathlib.Path(__file__).resolve().parents[1]
source = root / "test" / "builtin_cjk_glyph_blit" / "BuiltinCjkGlyphBlitTest.cpp"
compiler = next((path for name in ("clang++", "g++", "c++") if (path := shutil.which(name))), None)

if compiler is None:
    raise SystemExit("No host C++ compiler found")

renderer = (root / "lib/GfxRenderer/GfxRenderer.cpp").read_text(encoding="utf-8")
start = renderer.index("void GfxRenderer::renderBuiltinCjkGlyph(")
end = renderer.index("\n}", start) + 2

with tempfile.TemporaryDirectory() as temp_dir:
    build = pathlib.Path(temp_dir)
    (build / "renderBuiltinCjkGlyph.inc").write_text(renderer[start:end], encoding="utf-8")
    binary = build / "BuiltinCjkGlyphBlitTest.exe"
    subprocess.run(
        [
            compiler,
            "-std=c++20",
            "-O2",
            "-Wall",
            "-Wextra",
            "-pedantic",
            f"-I{source.parent}",
            f"-I{build}",
            f"-I{root}",
            str(source),
            "-o",
            str(binary),
        ],
        check=True,
    )
    subprocess.run([str(binary)], check=True)

print("BUILTIN_CJK_GLYPH_BLIT_OK")
