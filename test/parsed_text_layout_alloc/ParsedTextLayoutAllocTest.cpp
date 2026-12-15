// Host test: the SD-font prewarm step of paragraph layout must not allocate per
// word (the device aborted in std::vector<std::string> at ~8 KB free heap).
//
// Evidence is the difference between two full layoutAndExtractLines() runs over
// the same paragraph: one where the stub reports an SD font (prewarm runs) and
// one where it does not (prewarm is skipped). Counting covers the whole call, so
// a per-word container built inside layout is inside the measurement.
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
static size_t g_largestBlock = 0;

void* operator new(const size_t size) {
  if (g_counting) {
    ++g_allocations;
    g_bytes += size;
    if (size > g_largestBlock) g_largestBlock = size;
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
constexpr size_t MAX_DIFF = 8;
constexpr size_t MAX_BYTE_DIFF = 4096;

bool g_sdFont = true;
uint32_t g_codepoints[MAX_CODEPOINTS];
size_t g_codepointCount = 0;
uint32_t g_receivedWords = 0;
bool g_receivedIncludeHyphen = false;
bool g_vectorOverloadUsed = false;

void emit(const uint32_t cp) {
  for (size_t i = 0; i < g_codepointCount; ++i) {
    if (g_codepoints[i] == cp) return;
  }
  if (g_codepointCount < MAX_CODEPOINTS) g_codepoints[g_codepointCount++] = cp;
}

uint32_t nextCodepoint(const unsigned char** p) {
  uint32_t cp = **p;
  if (cp < 0x80) {
    ++*p;
    return cp;
  }
  const int extra = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : 1;
  cp &= 0xFF >> (extra + 1);
  for (int i = 0; i < extra && (*p)[1]; ++i) cp = (cp << 6) | (*++*p & 0x3F);
  ++*p;
  return cp;
}

void recordCodepoints(const char* text) {
  const auto* p = reinterpret_cast<const unsigned char*>(text);
  while (*p) emit(nextCodepoint(&p));
}

// Independent expectation: decode the paragraph text the test itself fed in.
std::vector<uint32_t> textCodepoints(const std::vector<std::string>& words) {
  std::vector<uint32_t> unique;
  for (const auto& word : words) {
    const auto* p = reinterpret_cast<const unsigned char*>(word.c_str());
    while (*p) {
      const uint32_t cp = nextCodepoint(&p);
      if (std::find(unique.begin(), unique.end(), cp) == unique.end()) unique.push_back(cp);
    }
  }
  std::sort(unique.begin(), unique.end());
  return unique;
}

std::string encodeCodepoint(const uint32_t cp) {
  std::string out;
  if (cp < 0x80) {
    out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    out += static_cast<char>(0xC0 | (cp >> 6));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    out += static_cast<char>(0xE0 | (cp >> 12));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
  return out;
}

std::string cjkWord(const size_t index, const size_t chars) {
  std::string word;
  for (size_t i = 0; i < chars; ++i) word += encodeCodepoint(0x4E00 + ((index * 7 + i * 13) % 2000));
  return word;
}

std::string latinWord(const size_t index) {
  std::string word = "word";
  for (size_t i = 0; i < 20; ++i) word += static_cast<char>('a' + (index + i) % 26);
  return word;
}

// Long Arabic token: every word is pure RTL and too long for std::string SSO.
std::string arabicWord(const size_t index) {
  std::string word;
  for (size_t i = 0; i < 18; ++i) word += encodeCodepoint(0x0627 + (index + i) % 8);
  return word;
}

struct Run {
  size_t allocations = 0;
  size_t allocatedBytes = 0;
  size_t largestBlock = 0;
  size_t tokens = 0;
  uint32_t receivedWords = 0;
  bool receivedIncludeHyphen = false;
  bool vectorOverloadUsed = false;
  std::vector<uint32_t> codepoints;
};

Run runLayout(const std::vector<std::string>& words, const bool sdFont, const bool hyphenation) {
  ParsedText text(false, hyphenation);
  for (const auto& word : words) text.addWord(word, EpdFontFamily::REGULAR);

  g_sdFont = sdFont;
  g_receivedWords = 0;
  g_receivedIncludeHyphen = false;
  g_vectorOverloadUsed = false;
  g_codepointCount = 0;
  g_allocations = 0;
  g_bytes = 0;
  g_largestBlock = 0;

  GfxRenderer renderer;
  size_t blocks = 0;
  g_counting = true;
  text.layoutAndExtractLines(
      renderer, /*fontId=*/1, 60000, [&blocks](std::shared_ptr<TextBlock>) { ++blocks; },
      /*includeLastLine=*/false);
  g_counting = false;
  if (blocks != 0) {
    std::puts("FAIL: test must stop after the prewarm step");
    std::exit(1);
  }

  Run run;
  run.allocations = g_allocations;
  run.allocatedBytes = g_bytes;
  run.largestBlock = g_largestBlock;
  run.tokens = text.size();
  run.receivedWords = g_receivedWords;
  run.receivedIncludeHyphen = g_receivedIncludeHyphen;
  run.vectorOverloadUsed = g_vectorOverloadUsed;
  run.codepoints.assign(g_codepoints, g_codepoints + g_codepointCount);
  std::sort(run.codepoints.begin(), run.codepoints.end());
  return run;
}

void require(const bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
  }
}

struct Delta {
  size_t allocations;
  size_t bytes;
  size_t largestBlockGrowth;  // 0 means the prewarm added no bigger block
};

Delta prewarmDelta(const std::vector<std::string>& words, const bool hyphenation, Run* sdRun) {
  const Run withoutSd = runLayout(words, /*sdFont=*/false, hyphenation);
  const Run withSd = runLayout(words, /*sdFont=*/true, hyphenation);
  if (sdRun) *sdRun = withSd;
  require(withSd.allocations >= withoutSd.allocations, "SD prewarm must not free allocations");
  require(withSd.allocatedBytes >= withoutSd.allocatedBytes, "SD prewarm must not release memory");
  return {withSd.allocations - withoutSd.allocations, withSd.allocatedBytes - withoutSd.allocatedBytes,
          withSd.largestBlock > withoutSd.largestBlock ? withSd.largestBlock - withoutSd.largestBlock : 0};
}

}  // namespace

bool GfxRenderer::isSdCardFont(int) const { return g_sdFont; }
void GfxRenderer::resetSdCardFontAdvances(int) const {}

void GfxRenderer::ensureSdCardFontReady(int, const WordSource source, void* ctx, const uint32_t wordCount,
                                        const bool includeHyphen, uint8_t) const {
  if (source == nullptr) return;
  g_receivedWords = wordCount;
  g_receivedIncludeHyphen = includeHyphen;
  g_codepointCount = 0;
  for (uint32_t i = 0; i < wordCount; ++i) {
    const char* word = source(ctx, i);
    if (word == nullptr) return;
    recordCodepoints(word);
  }
}

void GfxRenderer::ensureSdCardFontReady(int, const char* wordArena, const uint32_t* wordOffsets, uint32_t wordCount,
                                        bool includeHyphen, uint8_t) const {
  g_receivedWords = wordCount;
  g_receivedIncludeHyphen = includeHyphen;
  g_codepointCount = 0;
  for (uint32_t i = 0; i < wordCount; ++i) recordCodepoints(wordArena + wordOffsets[i]);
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
  const size_t sizes[2] = {100, 500};
  Delta cjk[2] = {{0, 0, 0}, {0, 0, 0}};

  for (size_t run = 0; run < 2; ++run) {
    std::vector<std::string> words;
    for (size_t i = 0; i < sizes[run]; ++i) words.push_back(cjkWord(i, 1));
    Run sdRun;
    cjk[run] = prewarmDelta(words, /*hyphenation=*/false, &sdRun);
    std::printf("cjk N=%zu: allocation delta=%zu, byte delta=%zu, largest-block growth=%zu (tokens=%zu)\n", sizes[run],
                cjk[run].allocations, cjk[run].bytes, cjk[run].largestBlockGrowth, sdRun.tokens);
    require(cjk[run].allocations <= MAX_DIFF, "prewarm allocation delta must stay small");
    require(cjk[run].bytes <= MAX_BYTE_DIFF, "prewarm byte delta must stay small");
    require(cjk[run].largestBlockGrowth == 0, "prewarm must not ask for a bigger block");
    require(sdRun.receivedWords == sizes[run], "prewarm received every token");
    require(!sdRun.vectorOverloadUsed, "layout must use the zero-copy overload");
  }
  require(cjk[0].allocations == cjk[1].allocations && cjk[0].bytes == cjk[1].bytes &&
              cjk[0].largestBlockGrowth == cjk[1].largestBlockGrowth,
          "prewarm cost must be the same constant at N=100 and N=500");
  std::printf("cjk: identical delta at N=100 and N=500 (allocation %zu, bytes %zu, block growth %zu; limits %zu/%zu)\n",
              cjk[0].allocations, cjk[0].bytes, cjk[0].largestBlockGrowth, MAX_DIFF, MAX_BYTE_DIFF);

  // Latin words defeat std::string SSO, so a returning per-word container shows up.
  for (size_t run = 0; run < 2; ++run) {
    std::vector<std::string> words;
    for (size_t i = 0; i < sizes[run]; ++i) words.push_back(latinWord(i));
    const Delta latin = prewarmDelta(words, /*hyphenation=*/false, nullptr);
    std::printf("latin N=%zu: allocation delta=%zu, byte delta=%zu, largest-block growth=%zu\n", sizes[run],
                latin.allocations, latin.bytes, latin.largestBlockGrowth);
    require(latin.allocations <= MAX_DIFF && latin.bytes <= MAX_BYTE_DIFF && latin.largestBlockGrowth == 0,
            "Latin prewarm must stay constant");
  }

  // Codepoint equivalence against the paragraph text itself, with punctuation,
  // an explicit space-only token, and both hyphenation settings.
  std::vector<std::string> mixed;
  for (size_t i = 0; i < 40; ++i) mixed.push_back(cjkWord(i, 3));
  mixed.push_back(encodeCodepoint(0x3002));  // ideographic full stop
  mixed.push_back(encodeCodepoint(0x3001));  // ideographic comma
  mixed.push_back(encodeCodepoint(0xFF01));  // fullwidth exclamation mark
  mixed.push_back(" ");                      // explicit space token
  mixed.push_back(latinWord(7));
  const std::vector<uint32_t> expected = textCodepoints(mixed);
  for (const bool hyphenation : {false, true}) {
    Run sdRun;
    prewarmDelta(mixed, hyphenation, &sdRun);
    require(sdRun.codepoints == expected, "prewarm codepoint set must equal the paragraph text");
    require(sdRun.receivedIncludeHyphen == hyphenation, "includeHyphen must follow the layout setting");
    require(sdRun.receivedWords == sdRun.tokens, "prewarm received every token");
    std::printf("mixed hyphenation=%s: codepoints=%zu expected=%zu includeHyphen=%s tokens=%zu\n",
                hyphenation ? "on" : "off", sdRun.codepoints.size(), expected.size(),
                sdRun.receivedIncludeHyphen ? "true" : "false", sdRun.tokens);
  }

  // RTL paragraphs exercise ParsedText's own path here. The per-word shaping
  // itself lives in GfxRenderer::appendShapedRtlTokens(), which this harness
  // replaces, so these numbers do NOT cover it and no zero-allocation claim is
  // made for RTL: that function still copies one token at a time.
  for (size_t run = 0; run < 2; ++run) {
    std::vector<std::string> words;
    for (size_t i = 0; i < sizes[run]; ++i) words.push_back(arabicWord(i));
    const Delta rtl = prewarmDelta(words, /*hyphenation=*/false, nullptr);
    std::printf("rtl N=%zu: layout-side allocation delta=%zu (shaping is stubbed out)\n", sizes[run], rtl.allocations);
    require(rtl.allocations == 0 && rtl.largestBlockGrowth == 0, "ParsedText's own RTL path must not allocate");
  }
  std::puts("NOTE: RTL shaping (GfxRenderer::appendShapedRtlTokens) still allocates per RTL word; not changed here.");

  std::puts("PARSED_TEXT_LAYOUT_ALLOC_OK");
  return 0;
}
