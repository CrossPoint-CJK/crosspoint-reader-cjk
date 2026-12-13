// Host test: ParsedText::layoutAndExtractLines must prefetch SD-font advances
// without one heap allocation per word (device abort in std::vector<std::string>).
#include <GfxRenderer.h>
#include <HalStorage.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>

#include "ParsedText.h"
#include "hyphenation/Hyphenator.h"

static bool g_counting = false;
static size_t g_allocations = 0;
static size_t g_bytes = 0;

void* operator new(const size_t size) {
  if (g_counting) {
    ++g_allocations;
    g_bytes += size;
  }
  void* pointer = std::malloc(size ? size : 1);
  if (!pointer) throw std::bad_alloc();
  return pointer;
}
void* operator new[](const size_t size) { return operator new(size); }
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, size_t) noexcept { std::free(pointer); }

namespace {

constexpr size_t MAX_CODEPOINTS = 16384;
uint32_t g_codepoints[MAX_CODEPOINTS];
size_t g_codepointCount = 0;
uint32_t g_receivedWords = 0;
size_t g_prefetchAllocations = 0;
size_t g_prefetchBytes = 0;
bool g_vectorOverloadUsed = false;

void emit(const uint32_t cp) {
  for (size_t i = 0; i < g_codepointCount; ++i) {
    if (g_codepoints[i] == cp) return;
  }
  if (g_codepointCount < MAX_CODEPOINTS) g_codepoints[g_codepointCount++] = cp;
}

void recordCodepoints(const char* text) {
  const auto* p = reinterpret_cast<const unsigned char*>(text);
  while (*p) {
    uint32_t cp = *p;
    const int extra = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
    cp &= 0xFF >> (extra + 1);
    for (int i = 0; i < extra; ++i) {
      if (!p[1]) break;
      cp = (cp << 6) | (*++p & 0x3F);
    }
    ++p;
    emit(cp);
  }
}

std::string cjkWord(const size_t index, const size_t chars) {
  std::string word;
  for (size_t i = 0; i < chars; ++i) {
    const uint32_t cp = 0x4E00 + ((index * 7 + i * 13) % 2000);
    word += static_cast<char>(0xE0 | (cp >> 12));
    word += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    word += static_cast<char>(0x80 | (cp & 0x3F));
  }
  return word;
}

std::vector<uint32_t> textCodepoints(const std::vector<std::string>& words) {
  std::vector<uint32_t> unique;
  for (const auto& word : words) {
    const auto* p = reinterpret_cast<const unsigned char*>(word.c_str());
    while (*p) {
      uint32_t cp = *p;
      const int extra = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
      cp &= 0xFF >> (extra + 1);
      for (int i = 0; i < extra; ++i) {
        if (!p[1]) break;
        cp = (cp << 6) | (*++p & 0x3F);
      }
      ++p;
      if (std::find(unique.begin(), unique.end(), cp) == unique.end()) unique.push_back(cp);
    }
  }
  return unique;
}

std::string latinWord(const size_t index) {
  std::string word = "word";
  for (size_t i = 0; i < 20; ++i) word += static_cast<char>('a' + (index + i) % 26);
  return word;  // 24 bytes: defeats std::string SSO, like real Latin words in a page.
}

// Builds the paragraph, then measures the SD prewarm step alone.
volatile size_t g_sink = 0;

struct Measurement {
  size_t tokens;
  size_t prefetchAllocations;
  size_t prefetchBytes;
  std::vector<uint32_t> codepoints;
};

Measurement measure(const std::vector<std::string>& words) {
  ParsedText text(false, /*hyphenationEnabled=*/false);
  for (const auto& word : words) text.addWord(word, EpdFontFamily::REGULAR);

  g_receivedWords = 0;
  g_codepointCount = 0;
  g_vectorOverloadUsed = false;
  GfxRenderer renderer;
  size_t blocks = 0;
  text.layoutAndExtractLines(
      renderer, /*fontId=*/1, 60000, [&blocks](std::shared_ptr<TextBlock>) { ++blocks; }, /*includeLastLine=*/false);
  if (blocks != 0) {
    std::puts("FAIL: test must stop after the prewarm step");
    std::exit(1);
  }
  std::vector<uint32_t> seen(g_codepoints, g_codepoints + g_codepointCount);
  return {text.size(), g_prefetchAllocations, g_prefetchBytes, seen};
}

// Cost of the removed code: one std::vector<std::string> sized like the paragraph.
size_t measureRemovedPath(const std::vector<std::string>& words) {
  g_counting = true;
  g_allocations = 0;
  g_bytes = 0;
  {
    std::vector<std::string> copies;
    copies.reserve(words.size());
    for (const auto& word : words) copies.emplace_back(word);
    size_t checksum = 0;
    for (const auto& copy : copies) checksum += copy.size();
    // The stored pointer makes the vector materialize: an elided allocation
    // would otherwise hide the per-word cost this test measures.
    g_sink = reinterpret_cast<size_t>(copies.data()) + checksum;
    g_counting = false;
    return g_allocations + g_bytes;
  }
}

void require(const bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
  }
}

}  // namespace

bool GfxRenderer::isSdCardFont(int) const { return true; }
void GfxRenderer::resetSdCardFontAdvances(int) const {}

void GfxRenderer::ensureSdCardFontReady(int, const char* wordArena, const uint32_t* wordOffsets,
                                        const uint32_t wordCount, bool, uint8_t) const {
  g_receivedWords = wordCount;
  g_codepointCount = 0;
  g_allocations = 0;
  g_bytes = 0;
  g_counting = true;
  for (uint32_t i = 0; i < wordCount; ++i) recordCodepoints(wordArena + wordOffsets[i]);
  g_counting = false;
  g_prefetchAllocations = g_allocations;
  g_prefetchBytes = g_bytes;
}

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
// block and hyphenation symbols only have to exist.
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
  const size_t sizes[2] = {100, 500};
  size_t latinPrefetch[2] = {0, 0};

  for (size_t run = 0; run < 2; ++run) {
    std::vector<std::string> latin;
    for (size_t i = 0; i < sizes[run]; ++i) latin.push_back(latinWord(i));
    const size_t removed = measureRemovedPath(latin);
    const Measurement measured = measure(latin);
    require(measured.tokens == sizes[run], "Latin paragraph keeps one token per word");
    require(g_vectorOverloadUsed == false, "layout must use the zero-copy overload");
    require(measured.prefetchAllocations == 0, "Latin prewarm must not allocate");
    require(removed >= measured.tokens, "removed vector<string> path allocated per word");
    std::printf("latin N=%zu: prewarm allocations=%zu bytes=%zu | removed path allocations+bytes=%zu\n", sizes[run],
                measured.prefetchAllocations, measured.prefetchBytes, removed);
    latinPrefetch[run] = measured.prefetchAllocations;
  }

  for (size_t run = 0; run < 2; ++run) {
    std::vector<std::string> cjk;
    for (size_t i = 0; i < sizes[run]; ++i) cjk.push_back(cjkWord(i, 1));
    const Measurement measured = measure(cjk);
    require(measured.tokens == sizes[run], "CJK paragraph emits one token per ideograph");
    require(measured.prefetchAllocations == 0, "CJK prewarm must not allocate");
    require(g_vectorOverloadUsed == false, "layout must use the zero-copy overload");
    std::vector<uint32_t> expected = textCodepoints(cjk);
    std::vector<uint32_t> received = measured.codepoints;
    std::sort(expected.begin(), expected.end());
    std::sort(received.begin(), received.end());
    require(received == expected, "prewarm codepoint set matches the paragraph text");
    std::printf("cjk N=%zu: tokens=%zu codepoints=%zu prewarm allocations=%zu\n", sizes[run], measured.tokens,
                measured.codepoints.size(), measured.prefetchAllocations);
  }

  require(latinPrefetch[0] == latinPrefetch[1], "prewarm cost must not depend on word count");
  std::puts("PARSED_TEXT_LAYOUT_ALLOC_OK");
  return 0;
}
