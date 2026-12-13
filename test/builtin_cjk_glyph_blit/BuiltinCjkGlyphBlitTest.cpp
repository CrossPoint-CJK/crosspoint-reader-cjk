#include <array>
#include <cassert>
#include <cstdio>

#include "lib/GfxRenderer/BuiltinCjkGlyphBlit.h"
#include "lib/GfxRenderer/cjk_ui_font_12_regular.h"

using namespace CjkUiFont12Regular;

constexpr int WIDTH = CJK_UI_FONT_WIDTH;
constexpr int HEIGHT = CJK_UI_FONT_HEIGHT;
constexpr int START_X = 7;
constexpr int BASELINE_Y = 40;
using Frame = std::array<uint8_t, WIDTH * HEIGHT>;

struct TestFont {
  const uint8_t* (*glyph)(uint32_t);
  uint8_t (*width)(uint32_t);
  uint8_t size = WIDTH;
  uint8_t baseline = CJK_UI_FONT_BASELINE;
  uint8_t bytesPerRow = CJK_UI_FONT_BYTES_PER_ROW;
  uint8_t bytesPerChar = CJK_UI_FONT_BYTES_PER_CHAR;
};

struct GfxRenderer {
  TestFont font;
  mutable Frame frame{};

  TestFont getBuiltinCjkFont(uint8_t, bool) const { return font; }

  void drawPixel(int x, int y, bool state) const {
    x -= START_X;
    y -= BASELINE_Y - CJK_UI_FONT_BASELINE;
    assert(x >= 0 && x < WIDTH && y >= 0 && y < HEIGHT);
    assert(state && !frame[y * WIDTH + x]);
    frame[y * WIDTH + x] = 1;
  }

  void renderBuiltinCjkGlyph(uint32_t cp, int* x, int y, bool pixelState, uint8_t size, bool bold) const;
};

#include "renderBuiltinCjkGlyph.inc"

Frame reference(const uint8_t* bitmap) {
  Frame expected{};
  for (int y = 0; y < HEIGHT; ++y) {
    for (int x = 0; x < WIDTH; ++x) {
      expected[y * WIDTH + x] = (bitmap[y * CJK_UI_FONT_BYTES_PER_ROW + x / 8] >> (7 - x % 8)) & 1;
    }
  }
  return expected;
}

void check(const char* label, const TestFont& font, uint32_t expectedHash) {
  constexpr uint32_t CP = 0x4E2D;
  const GfxRenderer renderer{font};
  const uint8_t* bitmap = font.glyph(CP);
  const int advance = font.width(CP);
  assert(bitmap && advance > 0);
  int x = START_X;
  byteReads = wordReads = 0;
  renderer.renderBuiltinCjkGlyph(CP, &x, BASELINE_Y, true, 12, false);
  assert(x == START_X + advance);
  assert(renderer.frame == reference(bitmap));
  uint32_t hash = 2166136261u;
  for (uint8_t pixel : renderer.frame) hash = (hash ^ pixel) * 16777619u;
  std::printf("12pt %s: flash reads=%d (byte=%d, word=%d), hash=%08x, advance=%d\n", label, byteReads + wordReads,
              byteReads, wordReads, hash, x - START_X);
  assert(hash == expectedHash);
  assert(byteReads >= CJK_UI_FONT_BYTES_PER_CHAR && byteReads + wordReads <= 200);
}

int main() {
  // FNV-1a fixtures captured from renderBuiltinCjkGlyph before the row-wise change.
  check("U+4E2D", {getCjkUiGlyph, getCjkUiGlyphWidth}, 0x6ff0f89fu);
  static constexpr uint8_t blank[CJK_UI_FONT_BYTES_PER_CHAR]{};
  check("blank", {[](uint32_t) { return blank; }, [](uint32_t) -> uint8_t { return 17; }}, 0x0aafff15u);
}
