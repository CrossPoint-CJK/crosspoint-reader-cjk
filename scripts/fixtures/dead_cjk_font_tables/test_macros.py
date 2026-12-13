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
