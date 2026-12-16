// Host test: the hyphenation split must reserve every column and both arena halves before
// it mutates anything. The reviewer caught the old order: the token columns were inserted
// first and the width slot last, so a refused width block left offsets/lengths/continues
// one element longer than the widths (offsets=257 widths=256) and the layout then indexed
// past the end. Three runs over the same long word:
//   - healthy heap: the word splits into "prefix-" + remainder;
//   - arena block refused (the current 2 KiB block is full): the word stays whole;
//   - token growth refused (256 tokens, maxAlloc 1024): the word stays whole.
// A half-applied split would show up as a "prefix-" line word in the refused runs.
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <esp_heap_caps.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "ParsedText.h"
#include "hyphenation/Hyphenator.h"

static bool g_sdFont = false;
static std::vector<std::string> g_lineWords;

void* operator new(const size_t size) {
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

bool GfxRenderer::isSdCardFont(int) const { return g_sdFont; }
void GfxRenderer::resetSdCardFontAdvances(int) const {}
void GfxRenderer::ensureSdCardFontReady(int, const char*, const uint32_t*, uint32_t, bool, uint8_t) const {}
void GfxRenderer::ensureSdCardFontReady(int, WordSource, void*, uint32_t, bool, uint8_t) const {}
void GfxRenderer::ensureSdCardFontReady(int, const std::vector<std::string>&, bool, uint8_t) const {}
int GfxRenderer::getSpaceWidth(int, EpdFontFamily::Style) const { return 4; }
int GfxRenderer::getSpaceAdvance(int, uint32_t, uint32_t, EpdFontFamily::Style) const { return 4; }
int GfxRenderer::getKerning(int, uint32_t, uint32_t, EpdFontFamily::Style, int8_t) const { return 0; }
// 10 units per byte, so a 20-byte word is 200 wide and a 9-byte "prefix-" is 90.
int GfxRenderer::getTextAdvanceX(int, const char* text, EpdFontFamily::Style, int8_t, BidiUtils::BidiBaseDir) const {
  return static_cast<int>(10 * std::strlen(text));
}

// Record the words of every extracted line so the test can see whether a split happened.
TextBlock::TextBlock(const std::vector<std::string>&, const std::vector<int16_t>&,
                     const std::vector<EpdFontFamily::Style>&, const std::vector<uint8_t>&,
                     const std::vector<uint16_t>&, const BlockStyle&) {}
TextBlock::TextBlock(const TextBlockWords& words, const TextBlockXPos&, const TextBlockStyles&,
                     const TextBlockFocusBoundary&, const TextBlockFocusSuffixX&, const BlockStyle&) {
  for (size_t i = 0; i < words.size(); ++i) g_lineWords.emplace_back(words[i]);
}
bool TextBlock::render(const GfxRenderer&, int, int, int, const PageRenderCancellation*) const { return false; }
bool TextBlock::collectCodepoints(std::vector<uint32_t>&, size_t, const PageRenderCancellation*) const { return false; }
bool TextBlock::collectCodepoints(uint32_t*, size_t, size_t&, const PageRenderCancellation*) const { return false; }
bool TextBlock::serialize(HalFile&) const { return false; }
std::unique_ptr<TextBlock> TextBlock::deserialize(HalFile&) { return nullptr; }

// One breakpoint after 8 bytes with a visible hyphen, for any long-enough word.
std::vector<Hyphenator::BreakInfo> Hyphenator::breakOffsets(std::string_view word, bool, bool) {
  if (word.size() < 12) return {};
  return {{8, true}};
}

namespace BidiUtils {
bool startsWithRtl(const char*, int) { return false; }
bool applyBidiVisual(const char*, std::string&, int) { return false; }
bool computeVisualWordOrder(const SmallChunkArray<std::string_view, 512>&, bool, SmallChunkArray<uint16_t, 512>&) {
  return false;
}
}  // namespace BidiUtils

namespace {

constexpr const char* kLong = "abcdefghijklmnopqrst";  // 20 bytes, splits to "abcdefgh-"

std::vector<std::string> runLayout(const size_t wordCount, const bool starveHeap, const bool refuseArenaBlock) {
  g_lineWords.clear();
  hostLargestFreeBlock() = 1u << 20;
  hostFreeHeap() = 1u << 20;
  hostHeapMallocRefused() = false;

  ParsedText text(/*extraParagraphSpacing=*/false, /*hyphenationEnabled=*/true);
  for (size_t i = 0; i < wordCount; ++i) {
    text.addWord(i == 0 ? kLong : "abcdefghijklmnopqrst", EpdFontFamily::REGULAR);
  }

  if (starveHeap) {
    hostLargestFreeBlock() = 1024;
    hostFreeHeap() = 1024;
  }
  hostHeapMallocRefused() = refuseArenaBlock;

  GfxRenderer renderer;
  text.layoutAndExtractLines(renderer, /*fontId=*/0, /*viewportWidth=*/100, [](std::unique_ptr<TextBlock>) {});

  hostHeapMallocRefused() = false;
  hostLargestFreeBlock() = 1u << 20;
  hostFreeHeap() = 1u << 20;
  return std::vector<std::string>(g_lineWords);
}

bool firstWordIsSplit(const std::vector<std::string>& words) { return !words.empty() && words[0] == "abcdefgh-"; }

bool anySplit(const std::vector<std::string>& words) {
  for (const auto& word : words) {
    if (!word.empty() && word.back() == '-') return true;
  }
  return false;
}

}  // namespace

int main() {
  // Healthy heap: the split happens and the line starts with the hyphenated prefix.
  const auto healthy = runLayout(1, /*starveHeap=*/false, /*refuseArenaBlock=*/false);
  require(firstWordIsSplit(healthy), "healthy heap must split the long word into prefix-");

  // The current arena block is full (97 words x 21 B = 2037 of 2048) and the next block
  // cannot be taken: the split must be refused with the word left whole.
  const auto arenaRefused = runLayout(97, /*starveHeap=*/false, /*refuseArenaBlock=*/true);
  require(!anySplit(arenaRefused), "a refused arena block must not leave a hyphenated prefix");
  require(!arenaRefused.empty() && arenaRefused[0] == kLong, "the refused split must keep the whole word");

  // 256 tokens fill the token-vector blocks; maxAlloc 1024 refuses the growth of all six
  // columns, so the width slot must not be inserted either.
  const auto tokensRefused = runLayout(256, /*starveHeap=*/true, /*refuseArenaBlock=*/false);
  require(!anySplit(tokensRefused), "a refused token growth must not leave a hyphenated prefix");
  require(!tokensRefused.empty() && tokensRefused[0] == kLong, "the refused split must keep the whole word");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("HYPHENATION_ATOMIC_OK\n");
  return 0;
}
