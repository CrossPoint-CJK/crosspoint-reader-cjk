// Host test: paragraph layout must not ask the heap for a single block larger than
// 512 B, even for a paragraph long enough to need several break-index and DP-table
// blocks. Every allocation made during layoutAndExtractLines is measured through the
// global operator new; a 1 KiB block size (or a flat std::vector growing past 512 B)
// makes the maxRequest assertion fail.
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <esp_heap_caps.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

#include "ParsedText.h"
#include "hyphenation/Hyphenator.h"

static bool g_sdFont = false;
static bool g_vectorOverloadUsed = false;

static size_t g_maxRequest = 0;
static bool g_counting = false;

void* operator new(const size_t size) {
  if (g_counting && size > g_maxRequest) g_maxRequest = size;
  void* pointer = std::malloc(size ? size : 1);
  if (!pointer) std::abort();
  return pointer;
}
void* operator new[](const size_t size) { return operator new(size); }
void* operator new(const size_t size, const std::nothrow_t&) noexcept {
  if (g_counting && size > g_maxRequest) g_maxRequest = size;
  return std::malloc(size ? size : 1);
}
void* operator new[](const size_t size, const std::nothrow_t&) noexcept {
  if (g_counting && size > g_maxRequest) g_maxRequest = size;
  return std::malloc(size ? size : 1);
}
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, size_t) noexcept { std::free(pointer); }

static int failures = 0;

static void require(const bool condition, const char* message) {
  if (condition) return;
  std::printf("FAIL: %s\n", message);
  ++failures;
}

bool GfxRenderer::isSdCardFont(int) const { return g_sdFont; }
void GfxRenderer::resetSdCardFontAdvances(int) const {}

void GfxRenderer::ensureSdCardFontReady(int, const char*, const uint32_t*, uint32_t, bool, uint8_t) const {}
void GfxRenderer::ensureSdCardFontReady(int, WordSource, void*, uint32_t, bool, uint8_t) const {}

void GfxRenderer::ensureSdCardFontReady(int, const std::vector<std::string>&, bool, uint8_t) const {
  g_vectorOverloadUsed = true;
}

int GfxRenderer::getSpaceWidth(int, EpdFontFamily::Style) const { return 4; }
int GfxRenderer::getSpaceAdvance(int, uint32_t, uint32_t, EpdFontFamily::Style) const { return 4; }
int GfxRenderer::getKerning(int, uint32_t, uint32_t, EpdFontFamily::Style, int8_t) const { return 0; }
int GfxRenderer::getTextAdvanceX(int, const char*, EpdFontFamily::Style, int8_t, BidiUtils::BidiBaseDir) const {
  return 10;
}

// Link stubs: the layout boundary is ParsedText's own allocations; the TextBlock stub
// keeps isValid true so every extracted line reaches processLine without an arena.
TextBlock::TextBlock(const std::vector<std::string>&, const std::vector<int16_t>&,
                     const std::vector<EpdFontFamily::Style>&, const std::vector<uint8_t>&,
                     const std::vector<uint16_t>&, const BlockStyle&) {}
bool TextBlock::render(const GfxRenderer&, int, int, int, const PageRenderCancellation*) const { return false; }
bool TextBlock::collectCodepoints(std::vector<uint32_t>&, size_t, const PageRenderCancellation*) const { return false; }
bool TextBlock::collectCodepoints(uint32_t*, size_t, size_t&, const PageRenderCancellation*) const { return false; }
bool TextBlock::serialize(HalFile&) const { return false; }
std::unique_ptr<TextBlock> TextBlock::deserialize(HalFile&) { return nullptr; }
std::vector<Hyphenator::BreakInfo> Hyphenator::breakOffsets(const std::string&, bool, bool) { return {}; }
namespace BidiUtils {
bool startsWithRtl(const char*, int) { return false; }
bool applyBidiVisual(const char*, std::string&, int) { return false; }
bool computeVisualWordOrder(const std::vector<std::string>&, bool, std::vector<uint16_t>&) { return false; }
}  // namespace BidiUtils

int main() {
  hostLargestFreeBlock() = 1u << 20;
  hostFreeHeap() = 1u << 20;

  GfxRenderer renderer;
  constexpr size_t kWords = 500;
  ParsedText text(/*extraParagraphSpacing=*/false);
  for (size_t i = 0; i < kWords; ++i) text.addWord("aa", EpdFontFamily::REGULAR);
  require(text.tokenCapacityDrops() == 0, "tokens must fit before layout");

  size_t lines = 0;
  g_maxRequest = 0;
  g_counting = true;
  // 80 px at 10 px per word + 4 px space = 6 words per line -> 84 break indices.
  text.layoutAndExtractLines(
      renderer, /*fontId=*/1, /*viewportWidth=*/80, [&lines](std::shared_ptr<TextBlock>) { ++lines; },
      /*includeLastLine=*/true);
  g_counting = false;

  std::printf("layout lines=%zu maxRequest=%zu drops=%u remaining=%zu\n", lines, g_maxRequest,
              text.tokenCapacityDrops(), text.size());
  require(lines > 64, "a 500-word paragraph must produce more than one 512 B break-index block");
  require(text.tokenCapacityDrops() == 0, "layout must not drop tokens on a healthy heap");
  require(text.size() == 0, "every laid-out word must be consumed");
  require(g_maxRequest <= 512, "no layout allocation may exceed one 512 B block");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("PARSED_TEXT_LAYOUT_BUDGET_OK\n");
  return 0;
}
