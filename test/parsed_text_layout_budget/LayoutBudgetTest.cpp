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
// The layout path must allocate TextBlock directly (one object per line). A make_shared
// regression shows up as a _Sp_counted_ptr_inplace allocation slightly larger than the
// object; counting both shapes makes the reversal explicit.
static size_t g_textBlockDirect = 0;
static size_t g_textBlockInplace = 0;
// Word-sized string buffers: a std::string strip/merge allocates rawWordLength + 1.
static size_t g_stringProbeBytes = 0;
static size_t g_stringAllocations = 0;

static void recordLayoutAllocation(const size_t size) {
  if (!g_counting) return;
  if (size > g_maxRequest) g_maxRequest = size;
  if (size == sizeof(TextBlock)) {
    ++g_textBlockDirect;
  } else if (size > sizeof(TextBlock) && size <= sizeof(TextBlock) + 64) {
    ++g_textBlockInplace;
  }
  if (g_stringProbeBytes != 0 && size >= g_stringProbeBytes + 1 && size <= g_stringProbeBytes + 8) {
    ++g_stringAllocations;
  }
}

void* operator new(const size_t size) {
  recordLayoutAllocation(size);
  void* pointer = std::malloc(size ? size : 1);
  if (!pointer) std::abort();
  return pointer;
}
void* operator new[](const size_t size) { return operator new(size); }
void* operator new(const size_t size, const std::nothrow_t&) noexcept {
  recordLayoutAllocation(size);
  return std::malloc(size ? size : 1);
}
void* operator new[](const size_t size, const std::nothrow_t&) noexcept {
  recordLayoutAllocation(size);
  return std::malloc(size ? size : 1);
}
void* operator new(const size_t size, const std::align_val_t alignment) {
  recordLayoutAllocation(size);
  const size_t align = static_cast<size_t>(alignment);
  void* pointer = std::aligned_alloc(align, ((size + align - 1) / align) * align);
  if (!pointer) std::abort();
  return pointer;
}
void* operator new(const size_t size, const std::align_val_t alignment, const std::nothrow_t&) noexcept {
  recordLayoutAllocation(size);
  const size_t align = static_cast<size_t>(alignment);
  return std::aligned_alloc(align, ((size + align - 1) / align) * align);
}
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, const std::align_val_t) noexcept { std::free(pointer); }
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
TextBlock::TextBlock(const TextBlockWords&, const TextBlockXPos&, const TextBlockStyles&, const TextBlockFocusBoundary&,
                     const TextBlockFocusSuffixX&, const BlockStyle&) {}
bool TextBlock::render(const GfxRenderer&, int, int, int, const PageRenderCancellation*) const { return false; }
bool TextBlock::collectCodepoints(std::vector<uint32_t>&, size_t, const PageRenderCancellation*) const { return false; }
bool TextBlock::collectCodepoints(uint32_t*, size_t, size_t&, const PageRenderCancellation*) const { return false; }
bool TextBlock::serialize(HalFile&) const { return false; }
std::unique_ptr<TextBlock> TextBlock::deserialize(HalFile&) { return nullptr; }
std::vector<Hyphenator::BreakInfo> Hyphenator::breakOffsets(std::string_view, bool, bool) { return {}; }
namespace BidiUtils {
bool startsWithRtl(const char*, int) { return false; }
bool applyBidiVisual(const char*, std::string&, int) { return false; }
bool computeVisualWordOrder(const SmallChunkArray<std::string_view, 512>&, bool, SmallChunkArray<uint16_t, 512>&) {
  return false;
}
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
  g_textBlockDirect = 0;
  g_textBlockInplace = 0;
  g_counting = true;
  // 80 px at 10 px per word + 4 px space = 6 words per line -> 84 break indices.
  text.layoutAndExtractLines(
      renderer, /*fontId=*/1, /*viewportWidth=*/80, [&lines](std::unique_ptr<TextBlock>) { ++lines; },
      /*includeLastLine=*/true);
  g_counting = false;

  std::printf("layout lines=%zu maxRequest=%zu drops=%u remaining=%zu\n", lines, g_maxRequest,
              text.tokenCapacityDrops(), text.size());
  require(lines > 64, "a 500-word paragraph must produce more than one 512 B break-index block");
  require(text.tokenCapacityDrops() == 0, "layout must not drop tokens on a healthy heap");
  require(text.size() == 0, "every laid-out word must be consumed");
  require(g_maxRequest <= 512, "no layout allocation may exceed one 512 B block");
  require(g_textBlockInplace == 0, "layout must not allocate a shared_ptr control block for TextBlock");
  require(g_textBlockDirect == lines, "every extracted line must allocate exactly one direct TextBlock");

  // Focus-reading slow path: every word splits into a bold prefix plus focus suffix, then
  // extractLine merges them back through the chunked output columns.
  {
    ParsedText focusText(/*extraParagraphSpacing=*/false, /*hyphenationEnabled=*/false,
                         /*focusReadingEnabled=*/true);
    for (size_t i = 0; i < 300; ++i) focusText.addWord("hello", EpdFontFamily::REGULAR);
    size_t focusLines = 0;
    g_maxRequest = 0;
    g_counting = true;
    focusText.layoutAndExtractLines(
        renderer, /*fontId=*/1, /*viewportWidth=*/80, [&focusLines](std::unique_ptr<TextBlock>) { ++focusLines; },
        /*includeLastLine=*/true);
    g_counting = false;
    std::printf("focus layout lines=%zu maxRequest=%zu drops=%u\n", focusLines, g_maxRequest,
                focusText.tokenCapacityDrops());
    require(focusLines > 20, "focus paragraph must lay out its merged lines");
    require(focusText.tokenCapacityDrops() == 0, "focus layout must not drop tokens on a healthy heap");
    require(g_maxRequest <= 512, "focus layout allocation may exceed one 512 B block");
  }

  // Soft-hyphen words take the owned-text path; no flat vector may appear there either.
  {
    ParsedText shText(/*extraParagraphSpacing=*/false);
    for (size_t i = 0; i < 100; ++i) shText.addWord("hel\xC2\xADlo", EpdFontFamily::REGULAR);
    size_t shLines = 0;
    g_maxRequest = 0;
    g_counting = true;
    shText.layoutAndExtractLines(
        renderer, /*fontId=*/1, /*viewportWidth=*/80, [&shLines](std::unique_ptr<TextBlock>) { ++shLines; },
        /*includeLastLine=*/true);
    g_counting = false;
    std::printf("soft-hyphen layout lines=%zu maxRequest=%zu drops=%u\n", shLines, g_maxRequest,
                shText.tokenCapacityDrops());
    require(shLines > 10, "soft-hyphen paragraph must lay out its lines");
    require(shText.tokenCapacityDrops() == 0, "soft-hyphen layout must not drop tokens on a healthy heap");
    require(g_maxRequest <= 512, "soft-hyphen layout allocation may exceed one 512 B block");
  }

  // Soft-hyphen stripping and focus merging must not allocate a word-sized std::string:
  // 40 chars with 8 soft hyphens is a 56-byte raw word, so a string buffer would be 57 B.
  {
    std::string shWord;
    for (size_t i = 0; i < 40; ++i) {
      shWord.push_back('a');
      if (i % 5 == 4 && i != 39) shWord += "\xC2\xAD";
    }
    ParsedText shText(/*extraParagraphSpacing=*/false);
    for (size_t i = 0; i < 40; ++i) shText.addWord(shWord, EpdFontFamily::REGULAR);
    size_t shLines = 0;
    g_maxRequest = 0;
    g_stringProbeBytes = shWord.size();
    g_stringAllocations = 0;
    g_counting = true;
    shText.layoutAndExtractLines(
        renderer, /*fontId=*/1, /*viewportWidth=*/80, [&shLines](std::unique_ptr<TextBlock>) { ++shLines; },
        /*includeLastLine=*/true);
    g_counting = false;
    g_stringProbeBytes = 0;
    std::printf("long soft-hyphen layout lines=%zu maxRequest=%zu stringAllocs=%zu drops=%u\n", shLines, g_maxRequest,
                g_stringAllocations, shText.tokenCapacityDrops());
    require(shLines > 5, "long soft-hyphen paragraph must lay out its lines");
    require(shText.tokenCapacityDrops() == 0, "long soft-hyphen layout must not drop tokens");
    require(g_stringAllocations == 0, "layout must not allocate a word-sized string buffer");
  }

  // Negative control: the counter must see a shared_ptr control block, otherwise the
  // "no control block" assertion above could pass even if the layout used make_shared.
  g_textBlockInplace = 0;
  g_counting = true;
  {
    auto probe = std::make_shared<TextBlock>(TextBlockWords{}, TextBlockXPos{}, TextBlockStyles{},
                                             TextBlockFocusBoundary{}, TextBlockFocusSuffixX{}, BlockStyle{});
    (void)probe;
  }
  g_counting = false;
  require(g_textBlockInplace == 1, "the shared_ptr control-block counter must fire on make_shared");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("PARSED_TEXT_LAYOUT_BUDGET_OK\n");
  return 0;
}
