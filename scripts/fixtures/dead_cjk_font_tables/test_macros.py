"""Exercise the dead-table checker against a miniature font and different consumers."""

import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


CHECKER = Path(__file__).resolve().parents[2] / "check_dead_cjk_font_tables.py"
HEADER = """\
namespace CjkUiFont20 {
static constexpr uint8_t CJK_UI_FONT_HEIGHT = 20;
static const uint8_t CJK_UI_GLYPHS[] PROGMEM = {0x01, 0x02};
static const uint8_t CJK_UI_GLYPH_WIDTHS[] PROGMEM = {2};
inline const uint8_t* getCjkUiGlyph(uint32_t cp) {
    return &CJK_UI_GLYPHS[cp];
}
inline uint8_t getCjkUiGlyphWidth(uint32_t cp) {
    return CJK_UI_GLYPH_WIDTHS[cp];
}
}
"""
CONSTANTS = """
#define REGISTER_FONT(Tag, Font) Font::CJK_UI_FONT_HEIGHT  // Font::getCjkUiGlyph
REGISTER_FONT(Tag, CjkUiFont20)
"""
VIEW = r"""
#define DEFINE_CJK_VIEW(TAG, NS)                     \
  struct TAG {};                                     \
  template <>                                        \
  BuiltinCjkFontView makeBuiltinCjkFontView<TAG>() { \
    return {NS::getCjkUiGlyph,                       \
            NS::getCjkUiGlyphWidth,                  \
            NS::CJK_UI_FONT_HEIGHT};                 \
  }
DEFINE_CJK_VIEW(Tag, CjkUiFont20)
"""


def check_reports() -> None:
    repo = CHECKER.parents[1]
    legacy = Path("lib/GfxRenderer/cjk_ui_font_20.h")
    expected_dead = [
        f"DEAD {legacy.as_posix()}: CJK_UI_GLYPH_WIDTHS (1010 bytes)",
        f"DEAD {legacy.as_posix()}: CJK_UI_GLYPHS (60600 bytes)",
    ]
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "scripts").mkdir()
        checker = shutil.copy(CHECKER, root / "scripts")
        (root / legacy.parent).mkdir(parents=True)
        for path in (repo / legacy.parent).glob("cjk_ui_font_*.h"):
            shutil.copy(path, root / legacy.parent)
        shutil.copy(repo / legacy.parent / "GfxRenderer.cpp", root / legacy.parent)
        (root / legacy).write_bytes(subprocess.check_output(["git", "show", f"8aefe37a:{legacy.as_posix()}"], cwd=repo))
        for label, target, rc, total in (("8aefe37a", checker, 1, 798750), ("current", CHECKER, 0, 737140)):
            result = subprocess.run([sys.executable, target, "--report"], capture_output=True, text=True)
            print(f"{label} --report: rc={result.returncode}\n{result.stdout.rstrip()}")
            lines = result.stdout.splitlines()
            if result.returncode != rc or not lines or lines[-1] != f"Total: {total} bytes":
                raise AssertionError(f"Expected rc={rc} and {total} bytes: {result.stderr}")
            dead = [line for line in lines if line.startswith("DEAD ")]
            if dead != (expected_dead if rc else []):
                raise AssertionError(f"Unexpected dead tables: {dead}")
            if f"{legacy.as_posix()}: CJK_UI_CODEPOINTS (2020 bytes)" not in lines:
                raise AssertionError("Missing retained 20px codepoints")


def main() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        fonts = root / "lib" / "GfxRenderer"
        fonts.mkdir(parents=True)
        (fonts / "cjk_ui_font_20.h").write_text(HEADER, encoding="utf-8")
        (root / "scripts").mkdir()
        checker = shutil.copy(CHECKER, root / "scripts")
        (root / "src").mkdir()
        source = root / "src" / "consumer.cpp"
        bitmap = "CJK_UI_GLYPHS (2 bytes)"
        widths = "CJK_UI_GLYPH_WIDTHS (1 bytes)"
        for name, code, rc, messages in (
            ("constants only", CONSTANTS, 1, [bitmap, widths]),
            ("bitmap only", VIEW.replace("NS::getCjkUiGlyphWidth,", ""), 1, [widths]),
            ("full view", VIEW, 0, ["All 2"]),
            ("missing definition", "UNKNOWN_VIEW(Tag, CjkUiFont20)", 1, ["Missing #define for UNKNOWN_VIEW"]),
        ):
            source.write_text(code, encoding="utf-8")
            result = subprocess.run([sys.executable, checker], capture_output=True, text=True)
            output = result.stdout + result.stderr
            print(f"{name}: rc={result.returncode}\n{output.rstrip()}")
            if result.returncode != rc or not all(message in output for message in messages):
                raise AssertionError(f"{name}: expected rc={rc} and {messages}")
            if name == "bitmap only" and bitmap in output:
                raise AssertionError("A referenced bitmap was flagged as dead")


if __name__ == "__main__":
    main()
    check_reports()
