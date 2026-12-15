// Host test: the token-growth admission must be wired into the real ParsedText, not
// just into the guard's own arithmetic. Two runs over the same CJK words:
//   - healthy heap: every word becomes a token, offsets/lengths stay contiguous;
//   - MaxAlloc 468 B / 692 B (the on-device abort values): growth is refused, the
//     words are dropped with a counter, and the low-heap branch allocates nothing.
// Flipping the guard condition anywhere in the wiring makes one of these fail.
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

static size_t g_allocations = 0;
static bool g_counting = false;

void* operator new(const size_t size) {
  if (g_counting) ++g_allocations;
  void* pointer = std::malloc(size ? size : 1);
  if (!pointer) std::abort();
  return pointer;
}
void* operator new[](const size_t size) { return operator new(size); }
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

static std::string cjkWord(const size_t chars) {
  std::string word;
  for (size_t i = 0; i < chars; ++i) word += "\xe4\xb8\xad";  // U+4E2D
  return word;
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

// Link stubs: the prewarm step runs before any line is extracted, so the text
// block, hyphenation and bidi symbols only have to exist.
TextBlock::TextBlock(const std::vector<std::string>&, const std::vector<int16_t>&,
                     const std::vector<EpdFontFamily::Style>&, const std::vector<uint8_t>&,
                     const std::vector<uint16_t>&, const BlockStyle&) {}
TextBlock::TextBlock(const TextBlockWords&, const TextBlockXPos&, const TextBlockStyles&, const TextBlockFocusBoundary&,
                     const TextBlockFocusSuffixX&, const BlockStyle&) {}
bool TextBlock::render(const GfxRenderer&, int, int, int, const PageRenderCancellation*) const { return false; }
bool TextBlock::collectCodepoints(std::vector<uint32_t>&, size_t, const PageRenderCancellation*) const { return false; }
bool TextBlock::collectCodepoints(uint32_t*, size_t, size_t&, const PageRenderCancellation*) const { return false; }
bool TextBlock::serialize(HalFile&) const { return false; }
std::unique_ptr<TextBlock> TextBlock::deserialize(HalFile&) { return nullptr; }
std::vector<Hyphenator::BreakInfo> Hyphenator::breakOffsets(const std::string&, bool, bool) { return {}; }
namespace BidiUtils {
bool startsWithRtl(const char*, int) { return false; }
bool applyBidiVisual(const char*, std::string&, int) { return false; }
bool computeVisualWordOrder(const SmallChunkArray<std::string_view, 512>&, bool, SmallChunkArray<uint16_t, 512>&) {
  return false;
}
}  // namespace BidiUtils

int main() {
  constexpr size_t kWords = 40;

  // Healthy heap: identical token layout to the pre-guard behavior.
  hostLargestFreeBlock() = 1u << 20;
  hostFreeHeap() = 1u << 20;
  ParsedText healthy(false);
  for (size_t i = 0; i < kWords; ++i) healthy.addWord(cjkWord(3), EpdFontFamily::REGULAR);
  const size_t healthySize = healthy.size();
  require(healthySize > 0, "healthy heap must keep tokens");
  require(healthy.tokenCapacityDrops() == 0, "healthy heap must not drop tokens");
  // Every token is one 3-byte ideograph followed by its NUL: the arena stays packed.
  for (size_t i = 0; i < healthySize; ++i) {
    require(healthy.tokenLengthAt(i) == 3, "healthy token length must stay 3 bytes");
    require(healthy.tokenOffsetAt(i) == i * 4, "healthy token offsets must stay contiguous");
  }
  require(healthy.arenaSize() == healthySize * 4, "arena must hold exactly the tokens");

  // On-device abort heaps: growth is refused, nothing is written past the buffer.
  for (const size_t maxAlloc : {size_t{692}, size_t{468}, size_t{100}}) {
    hostLargestFreeBlock() = maxAlloc;
    hostFreeHeap() = maxAlloc;
    ParsedText starved(false);
    g_counting = true;
    g_allocations = 0;
    for (size_t i = 0; i < kWords; ++i) starved.addWord(cjkWord(3), EpdFontFamily::REGULAR);
    g_counting = false;
    require(starved.tokenCapacityDrops() > 0, "low heap must record dropped tokens");
    require(starved.size() < healthySize, "low heap must not keep every token");
    // Whatever survived is consistent: every offset points inside the arena.
    for (size_t i = 0; i < starved.size(); ++i) {
      require(starved.tokenOffsetAt(i) + starved.tokenLengthAt(i) <= starved.arenaSize(),
              "token must stay inside arena");
    }
    if (maxAlloc == 100) {
      // Below the smallest token-vector growth: the guard must be taken, not the allocator.
      require(g_allocations == 0, "refused growth must not allocate");
      require(starved.size() == 0, "nothing may be admitted below the minimum growth");
    }
    hostLargestFreeBlock() = 1u << 20;
    hostFreeHeap() = 1u << 20;
  }

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("TOKEN_GROWTH_WIRING_OK\n");
  return 0;
}
