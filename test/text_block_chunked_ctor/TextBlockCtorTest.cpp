// Host parity test: the chunked-column TextBlock constructor must flatten into the same
// arena bytes as the std::vector constructor for every word, style, xpos, focus boundary
// and suffix offset, and both must render identically. Mismatched column sizes must still
// invalidate the block on the chunked path.
#include <GfxRenderer.h>
#include <HalStorage.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "blocks/TextBlock.h"

namespace {
int failures = 0;

void require(const bool condition, const char* message) {
  if (condition) return;
  std::printf("FAIL: %s\n", message);
  ++failures;
}

struct DrawCall {
  std::string text;
  int x = 0;
  int y = 0;
  int style = 0;
  int tracking = 0;
};

std::vector<DrawCall> g_draws;
}  // namespace

bool GfxRenderer::isFontCacheScanning() const { return false; }
int GfxRenderer::getFontAscenderSize(int) const { return 10; }
void GfxRenderer::drawLine(int, int, int, int, int, bool) const {}
int GfxRenderer::getTextWidth(int, const char* text, EpdFontFamily::Style, BidiUtils::BidiBaseDir) const {
  return static_cast<int>(std::strlen(text)) * 10;
}
bool GfxRenderer::drawText(int, int x, int y, const char* text, bool, EpdFontFamily::Style style,
                           BidiUtils::BidiBaseDir, bool (*)(const void*), const void*, int8_t tracking) const {
  g_draws.push_back({text, x, y, static_cast<int>(style), tracking});
  return true;
}
int GfxRenderer::getTextAdvanceX(int, const char* text, EpdFontFamily::Style, int8_t tracking,
                                 BidiUtils::BidiBaseDir) const {
  return static_cast<int>(std::strlen(text)) * 10 + tracking * 2;
}
namespace BidiUtils {
int detectParagraphLevel(const char*, int fallbackLevel, int) { return fallbackLevel; }
}  // namespace BidiUtils

namespace {

void compareBlocks(const TextBlock& a, const TextBlock& b, const char* label) {
  require(a.valid() && b.valid(), label);
  require(a.wordCount() == b.wordCount(), label);
  const uint16_t n = a.wordCount();
  for (uint16_t i = 0; i < b.wordCount() && i < n; ++i) {
    require(std::string_view(a.wordText(i)) == std::string_view(b.wordText(i)), label);
    require(a.wordTextLen(i) == b.wordTextLen(i), label);
    require(a.wordXpos(i) == b.wordXpos(i), label);
    require(a.wordStyle(i) == b.wordStyle(i), label);
    require(a.focusBoundary(i) == b.focusBoundary(i), label);
    require(a.focusSuffixX(i) == b.focusSuffixX(i), label);
  }
}

void compareRender(const TextBlock& a, const TextBlock& b) {
  GfxRenderer renderer;
  g_draws.clear();
  require(a.render(renderer, 1, 0, 0), "vector block must render");
  const auto aDraws = g_draws;
  g_draws.clear();
  require(b.render(renderer, 1, 0, 0), "chunked block must render");
  const auto bDraws = g_draws;
  require(aDraws.size() == bDraws.size(), "both renders must issue the same draw calls");
  for (size_t i = 0; i < aDraws.size() && i < bDraws.size(); ++i) {
    require(aDraws[i].text == bDraws[i].text, "draw text must match");
    require(aDraws[i].x == bDraws[i].x && aDraws[i].y == bDraws[i].y, "draw position must match");
    require(aDraws[i].style == bDraws[i].style, "draw style must match");
    require(aDraws[i].tracking == bDraws[i].tracking, "draw tracking must match");
  }
}

void checkPlainLine() {
  std::vector<std::string> words = {"hello", " ", "world", "caf\xc3\xa9", std::string("long-"), ""};
  std::vector<int16_t> xpos = {0, 32, 40, 90, 120, 150};
  std::vector<EpdFontFamily::Style> styles = {EpdFontFamily::REGULAR,   EpdFontFamily::REGULAR,
                                              EpdFontFamily::BOLD,      EpdFontFamily::ITALIC,
                                              EpdFontFamily::UNDERLINE, EpdFontFamily::STRIKETHROUGH};
  BlockStyle blockStyle;

  TextBlock vectorBlock(words, xpos, styles, std::vector<uint8_t>{}, std::vector<uint16_t>{}, blockStyle);

  TextBlockWords chunkWords;
  TextBlockXPos chunkXpos;
  TextBlockStyles chunkStyles;
  for (size_t i = 0; i < words.size(); ++i) {
    require(chunkWords.push_back(words[i]), "chunk word push must succeed");
    require(chunkXpos.push_back(xpos[i]), "chunk xpos push must succeed");
    require(chunkStyles.push_back(styles[i]), "chunk style push must succeed");
  }
  TextBlock chunkBlock(chunkWords, chunkXpos, chunkStyles, TextBlockFocusBoundary{}, TextBlockFocusSuffixX{},
                       blockStyle);

  compareBlocks(vectorBlock, chunkBlock, "plain line must match between vector and chunked ctors");
  compareRender(vectorBlock, chunkBlock);
  require(chunkBlock.residentBytes() == vectorBlock.residentBytes(), "arena size must match");
}

void checkFocusLine() {
  std::vector<std::string> words = {"**bold**", "suffix", "next", "tail"};
  std::vector<int16_t> xpos = {0, 40, 80, 110};
  std::vector<EpdFontFamily::Style> styles = {EpdFontFamily::BOLD, EpdFontFamily::REGULAR, EpdFontFamily::REGULAR,
                                              EpdFontFamily::BOLD};
  std::vector<uint8_t> boundaries = {6, 0, 0, 2};
  std::vector<uint16_t> suffixX = {0, 0, 0, 5};
  BlockStyle blockStyle;
  blockStyle.characterSpacing = 1;

  TextBlock vectorBlock(words, xpos, styles, boundaries, suffixX, blockStyle);

  TextBlockWords chunkWords;
  TextBlockXPos chunkXpos;
  TextBlockStyles chunkStyles;
  TextBlockFocusBoundary chunkBoundaries;
  TextBlockFocusSuffixX chunkSuffixX;
  for (size_t i = 0; i < words.size(); ++i) {
    require(chunkWords.push_back(words[i]), "focus word push must succeed");
    require(chunkXpos.push_back(xpos[i]), "focus xpos push must succeed");
    require(chunkStyles.push_back(styles[i]), "focus style push must succeed");
    require(chunkBoundaries.push_back(boundaries[i]), "focus boundary push must succeed");
    require(chunkSuffixX.push_back(suffixX[i]), "focus suffix push must succeed");
  }
  TextBlock chunkBlock(chunkWords, chunkXpos, chunkStyles, chunkBoundaries, chunkSuffixX, blockStyle);

  compareBlocks(vectorBlock, chunkBlock, "focus line must match between vector and chunked ctors");
  compareRender(vectorBlock, chunkBlock);
}

void checkMismatchRejected() {
  TextBlockWords words;
  TextBlockXPos xpos;
  TextBlockStyles styles;
  require(words.push_back("only"), "word");
  require(xpos.push_back(0), "xpos");
  // styles left short: the chunked ctor must reject like the vector one.
  TextBlock block(words, xpos, styles, TextBlockFocusBoundary{}, TextBlockFocusSuffixX{}, BlockStyle{});
  require(!block.valid(), "chunked ctor must invalidate a size mismatch");

  TextBlockWords focusWords;
  TextBlockFocusBoundary boundary;
  TextBlockStyles s2;
  TextBlockFocusSuffixX suffix;
  require(focusWords.push_back("w"), "focus word");
  require(s2.push_back(EpdFontFamily::REGULAR), "focus style");
  require(boundary.push_back(1), "focus boundary");
  // suffixX left short while boundary is present: must be rejected.
  TextBlock focusBlock(focusWords, xpos, s2, boundary, suffix, BlockStyle{});
  require(!focusBlock.valid(), "chunked ctor must reject mismatched focus columns");
}

}  // namespace

int main() {
  checkPlainLine();
  checkFocusLine();
  checkMismatchRejected();
  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("TEXT_BLOCK_CHUNKED_CTOR_OK\n");
  return 0;
}
