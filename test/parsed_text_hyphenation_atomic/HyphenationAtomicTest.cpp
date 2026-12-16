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
static bool g_refuseWidthBlock = false;
static std::vector<std::string> g_lineWords;

// Pointed refusal: arm it in the breakpoint stub so the next 512 B SmallChunkArray block (the
// width block, reserved first by hyphenateWordAtIndex) is the one that fails.
static bool g_refuseNextBlock = false;
static int g_refusedBlocks = 0;
// 0-based index of a 512 B block to refuse, for targeting a specific layout table.
static int g_refuseAtBlock = -1;
static int g_blockIndex = 0;
static bool g_lineDropped = false;

// Heap starvation: a byte budget for allocations made while the layout runs. Real
// allocation failures through the production path, no size/index hooks.
static long g_heapBudgetBytes = -1;

// One-shot starvation: the first refused allocation ends the starvation so later stages can
// still run - otherwise a missing signal would be masked by further failures.
static bool starveRefuse(const size_t size) {
  if (g_heapBudgetBytes < 0) return false;
  if (static_cast<long>(size) > g_heapBudgetBytes) {
    g_heapBudgetBytes = -1;
    ++g_refusedBlocks;
    return true;
  }
  g_heapBudgetBytes -= static_cast<long>(size);
  return false;
}

// Fixture-only: refuse the TextBlock allocation extractLine performs, so the real
// extractLine returns false and the layout loop's failure signal can be exercised. No
// production code is involved.
static bool g_refuseTextBlockAllocation = false;
static int g_refusedTextBlocks = 0;

static bool refuseThisBlock() {
  const bool refuse = g_refuseNextBlock || g_blockIndex == g_refuseAtBlock;
  if (g_refuseNextBlock) g_refuseNextBlock = false;
  ++g_blockIndex;
  if (refuse) ++g_refusedBlocks;
  return refuse;
}

void* operator new(const size_t size) {
  if (starveRefuse(size)) return nullptr;
  if (size == 512 && refuseThisBlock()) return nullptr;
  void* pointer = std::malloc(size ? size : 1);
  if (!pointer) std::abort();
  return pointer;
}
void* operator new[](const size_t size) { return operator new(size); }
void* operator new(const size_t size, const std::nothrow_t&) noexcept {
  if (g_refuseTextBlockAllocation && size == sizeof(TextBlock)) {
    g_refuseTextBlockAllocation = false;
    ++g_refusedTextBlocks;
    return nullptr;
  }
  if (starveRefuse(size)) return nullptr;
  if (size == 512 && refuseThisBlock()) return nullptr;
  return std::malloc(size ? size : 1);
}
void* operator new[](const size_t size, const std::nothrow_t& tag) noexcept { return operator new(size, tag); }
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
  // The starvation budget targets the layout's own tables, not this stub's return value, so
  // its allocation must not be starved (a null vector buffer would fault in the copy).
  const long savedBudget = g_heapBudgetBytes;
  g_heapBudgetBytes = -1;
  std::vector<Hyphenator::BreakInfo> result;
  if (word.size() >= 12) {
    if (g_refuseWidthBlock) g_refuseNextBlock = true;  // the width reserve runs right after this
    result = {{8, true}};
  }
  g_heapBudgetBytes = savedBudget;
  return result;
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

std::vector<std::string> runLayout(const size_t wordCount, const bool starveHeap, const bool refuseArenaBlock,
                                   const bool refuseWidthBlock = false) {
  g_lineWords.clear();
  hostLargestFreeBlock() = 1u << 20;
  hostFreeHeap() = 1u << 20;
  hostHeapMallocRefused() = false;
  g_refuseNextBlock = false;
  g_refusedBlocks = 0;
  g_blockIndex = 0;
  g_lineDropped = false;
  g_refuseWidthBlock = refuseWidthBlock;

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
  g_lineDropped = text.lineDropped();

  hostHeapMallocRefused() = false;
  g_refuseWidthBlock = false;
  g_refuseAtBlock = -1;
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

  // The width block itself is refused: 256 widths fill the block exactly, so splitting the word
  // needs a 257th slot and the next 512 B block cannot be taken. The split must be abandoned
  // before any column is touched (no 256->257 half-write).
  const auto widthRefused = runLayout(256, /*starveHeap=*/false, /*refuseArenaBlock=*/false,
                                      /*refuseWidthBlock=*/true);
  require(g_refusedBlocks >= 1, "the pointed refusal never hit a width block");
  require(!anySplit(widthRefused), "a refused width block must not leave a hyphenated prefix");
  require(!widthRefused.empty() && widthRefused[0] == kLong, "the refused width block must keep the whole word");
  require(widthRefused.size() == 256, "a refused width block must not change the token count");
  require(!g_lineDropped || widthRefused.empty(), "a refused layout table must not leave a half-built line set");

  // Same boundary, healthy heap: the split succeeds, proving the refusal (not the word count)
  // is what changed the outcome.
  const auto widthAllowed = runLayout(256, /*starveHeap=*/false, /*refuseArenaBlock=*/false);
  require(anySplit(widthAllowed), "the same 256-word layout must split when the width block is available");

  // Heap starvation, two levels. Level 0 starves the very first layout table (the width
  // table); level 512 lets exactly one 512 B block through, so the width table fits and the
  // dp table (two blocks) fails. Both are real allocation failures on the production path.
  struct StarveCase {
    long budget;
    const char* what;
  };
  // The byte budget is consumed by every allocation, so a level does not name a specific
  // table; the index-based cases below are the ones calibrated to a named site.
  const StarveCase cases[] = {{0, "budget=0"}, {512, "budget=512"}};
  for (const auto& starve : cases) {
    g_lineWords.clear();
    g_refusedBlocks = 0;
    g_blockIndex = 0;
    ParsedText text(/*extraParagraphSpacing=*/false, /*hyphenationEnabled=*/false);
    for (int i = 0; i < 256; ++i) text.addWord(kLong, EpdFontFamily::REGULAR);
    GfxRenderer renderer;
    g_heapBudgetBytes = starve.budget;
    text.layoutAndExtractLines(renderer, /*fontId=*/0, /*viewportWidth=*/100, [](std::unique_ptr<TextBlock>) {});
    g_heapBudgetBytes = -1;
    std::printf("starve %s refused=%d dropped=%d lines=%zu\n", starve.what, g_refusedBlocks, text.lineDropped() ? 1 : 0,
                g_lineWords.size());
    require(text.lineDropped(), "a starved layout table must report the layout as failed");
    require(g_lineWords.empty(), "a starved layout table must not produce a page");
    require(g_refusedBlocks > 0, "the starvation must actually refuse an allocation");
  }

  // Targeted refusal of the dp/ans line-break tables (non-hyphenated path). Calibrated the
  // same way: indices 16..33 belong to these tables, 34 to the final break table.
  {
    g_lineWords.clear();
    g_refusedBlocks = 0;
    ParsedText text(/*extraParagraphSpacing=*/false, /*hyphenationEnabled=*/false);
    for (int i = 0; i < 256; ++i) text.addWord(kLong, EpdFontFamily::REGULAR);
    GfxRenderer renderer;
    g_refuseAtBlock = 16;
    g_blockIndex = 0;
    text.layoutAndExtractLines(renderer, /*fontId=*/0, /*viewportWidth=*/100, [](std::unique_ptr<TextBlock>) {});
    g_refuseAtBlock = -1;
    std::printf("targeted rejectBlock=16 refused=%d emittedWords=%zu tokensLeft=%zu lineDropped=%d\n", g_refusedBlocks,
                g_lineWords.size(), text.size(), text.lineDropped() ? 1 : 0);
    require(g_refusedBlocks == 1, "the targeted dp refusal must actually hit a block");
    require(text.lineDropped(), "a refused dp/ans table must report the layout as failed");
    require(g_lineWords.empty(), "a refused dp/ans table must not produce a page");
    require(text.size() > 0, "a refused dp/ans table must keep the tokens for a later pass");
  }

  // Targeted refusal of the final break index table (non-hyphenated path). The index is
  // calibrated by scanning block indices with 256 words and hyphenation off: 0 hits the
  // width table, 1..33 are tolerated scratch, and 34 is the break table - with the fix the
  // page is refused and the tokens are kept; without it a truncated 64-word page is emitted.
  {
    g_lineWords.clear();
    g_refusedBlocks = 0;
    ParsedText text(/*extraParagraphSpacing=*/false, /*hyphenationEnabled=*/false);
    for (int i = 0; i < 256; ++i) text.addWord(kLong, EpdFontFamily::REGULAR);
    GfxRenderer renderer;
    g_refuseAtBlock = 34;
    g_blockIndex = 0;
    text.layoutAndExtractLines(renderer, /*fontId=*/0, /*viewportWidth=*/100, [](std::unique_ptr<TextBlock>) {});
    g_refuseAtBlock = -1;
    std::printf("targeted rejectBlock=34 refused=%d emittedWords=%zu tokensLeft=%zu lineDropped=%d\n", g_refusedBlocks,
                g_lineWords.size(), text.size(), text.lineDropped() ? 1 : 0);
    require(g_refusedBlocks == 1, "the targeted refusal must actually hit a block");
    require(text.lineDropped(), "a refused final break table must report the layout as failed");
    require(g_lineWords.empty(), "a refused final break table must not produce a page");
    require(text.size() > 0, "a refused final break table must keep the tokens for a later pass");
  }

  // Targeted refusal of the hyphenated path's break table. Calibrated by scanning block
  // indices with 256 words and hyphenation on: 0 hits the width table, 5..10 are the
  // hyphenated break table's own blocks (with the fix no page is emitted; without it a
  // truncated 64-word page is), 11..21 are tolerated scratch, 22..28 are the next table.
  {
    g_lineWords.clear();
    g_refusedBlocks = 0;
    ParsedText text(/*extraParagraphSpacing=*/false, /*hyphenationEnabled=*/true);
    for (int i = 0; i < 256; ++i) text.addWord(kLong, EpdFontFamily::REGULAR);
    GfxRenderer renderer;
    g_refuseAtBlock = 6;
    g_blockIndex = 0;
    text.layoutAndExtractLines(renderer, /*fontId=*/0, /*viewportWidth=*/100, [](std::unique_ptr<TextBlock>) {});
    g_refuseAtBlock = -1;
    std::printf("targeted-hyphen rejectBlock=6 refused=%d emittedWords=%zu tokensLeft=%zu lineDropped=%d\n",
                g_refusedBlocks, g_lineWords.size(), text.size(), text.lineDropped() ? 1 : 0);
    require(g_refusedBlocks == 1, "the targeted hyphenated refusal must actually hit a block");
    require(text.lineDropped(), "a refused hyphenated break table must report the layout as failed");
    require(g_lineWords.empty(), "a refused hyphenated break table must not produce a page");
    require(text.size() > 0, "a refused hyphenated break table must keep the tokens for a later pass");
  }

  // 713 coverage: let the real extractLine fail by refusing the TextBlock it allocates.
  {
    g_lineWords.clear();
    g_refusedBlocks = 0;
    ParsedText text(/*extraParagraphSpacing=*/false, /*hyphenationEnabled=*/false);
    for (int i = 0; i < 256; ++i) text.addWord(kLong, EpdFontFamily::REGULAR);
    GfxRenderer renderer;
    g_refuseTextBlockAllocation = true;
    g_refusedTextBlocks = 0;
    text.layoutAndExtractLines(renderer, /*fontId=*/0, /*viewportWidth=*/100, [](std::unique_ptr<TextBlock>) {});
    g_refuseTextBlockAllocation = false;
    std::printf("targeted-extractline refusedTextBlocks=%d emittedWords=%zu tokensLeft=%zu lineDropped=%d\n",
                g_refusedTextBlocks, g_lineWords.size(), text.size(), text.lineDropped() ? 1 : 0);
    require(g_refusedTextBlocks == 1, "the fixture must actually refuse the TextBlock allocation");
    require(text.lineDropped(), "a refused extractLine must report the layout as failed");
    require(g_lineWords.empty(), "a refused extractLine must not produce a page");
    require(text.size() > 0, "a refused extractLine must keep the tokens for a later pass");
  }

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("HYPHENATION_ATOMIC_OK\n");
  return 0;
}
