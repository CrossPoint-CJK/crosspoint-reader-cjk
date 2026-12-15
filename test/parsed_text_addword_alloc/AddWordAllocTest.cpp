// Host test: addWord() must not allocate for ordinary words. NFC composition used to build
// two std::strings per word behind a guard that under-estimated the real request
// (device: request=64 maxAlloc=60 -> abort). Mark-free words now stay a view; marked words
// compose into a stack buffer.
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <Utf8.h>
#include <esp_heap_caps.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include "ParsedText.h"
#include "hyphenation/Hyphenator.h"

static bool g_sdFont = false;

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

bool GfxRenderer::isSdCardFont(int) const { return g_sdFont; }
void GfxRenderer::resetSdCardFontAdvances(int) const {}
void GfxRenderer::ensureSdCardFontReady(int, const char*, const uint32_t*, uint32_t, bool, uint8_t) const {}
void GfxRenderer::ensureSdCardFontReady(int, WordSource, void*, uint32_t, bool, uint8_t) const {}
void GfxRenderer::ensureSdCardFontReady(int, const std::vector<std::string>&, bool, uint8_t) const {}
int GfxRenderer::getSpaceWidth(int, EpdFontFamily::Style) const { return 4; }
int GfxRenderer::getSpaceAdvance(int, uint32_t, uint32_t, EpdFontFamily::Style) const { return 4; }
int GfxRenderer::getKerning(int, uint32_t, uint32_t, EpdFontFamily::Style, int8_t) const { return 0; }
int GfxRenderer::getTextAdvanceX(int, const char*, EpdFontFamily::Style, int8_t, BidiUtils::BidiBaseDir) const {
  return 10;
}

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

  // Direct checks on the stack composer.
  require(!utf8HasCombiningMark("plainword"), "ASCII has no combining mark");
  require(!utf8HasCombiningMark("caf\xC3\xA9"), "precomposed text has no combining mark");
  require(utf8HasCombiningMark("cafe\xCC\x81"), "U+0301 is a combining mark");
  char buf[32];
  const size_t composed = utf8ComposeNfcTo("cafe\xCC\x81", buf, sizeof(buf));
  require(composed == 5 && std::string_view(buf, composed) == "caf\xC3\xA9", "combining mark must compose to e-acute");
  require(utf8ComposeNfcTo("plain", buf, sizeof(buf)) == 5 && std::string_view(buf) == "plain",
          "mark-free text must pass through unchanged");
  char tiny[4];
  require(utf8ComposeNfcTo("plain", tiny, sizeof(tiny)) == 0, "an undersized buffer must be refused");

  // addWord must not allocate once the token blocks exist.
  ParsedText text(/*extraParagraphSpacing=*/false);
  for (size_t i = 0; i < 64; ++i) text.addWord("aa", EpdFontFamily::REGULAR);
  const size_t sizeBefore = text.size();

  // Long words matter: a short word fits std::string's SSO buffer, so the old code only
  // allocated for words past ~15 bytes (the device request=64 case).
  const std::string longPlain(40, 'a');
  const std::string longNfd = std::string(30, 'a') + "e\xCC\x81";  // 33 input bytes, 32 composed

  g_counting = true;
  g_allocations = 0;
  text.addWord(longPlain, EpdFontFamily::REGULAR);
  const size_t plainAllocations = g_allocations;
  text.addWord("caf\xC3\xA9", EpdFontFamily::REGULAR);  // precomposed, no marks
  const size_t precomposedAllocations = g_allocations - plainAllocations;
  text.addWord(longNfd, EpdFontFamily::REGULAR);  // NFD with combining acute
  const size_t composedAllocations = g_allocations - plainAllocations - precomposedAllocations;
  g_counting = false;

  std::printf("addWord allocations: plain=%zu precomposed=%zu composed=%zu\n", plainAllocations, precomposedAllocations,
              composedAllocations);
  require(plainAllocations == 0, "a mark-free word must not allocate in addWord");
  require(precomposedAllocations == 0, "a precomposed word must not allocate in addWord");
  require(composedAllocations == 0, "a marked word must compose on the stack without allocating");
  require(text.size() == sizeBefore + 3, "every word must still be stored");

  // The long NFD word was composed: 33 input bytes (30 a + e + U+0301) become 32.
  require(text.tokenLengthAt(text.size() - 1) == 32, "the stored word must be the precomposed 32-byte form");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("PARSED_TEXT_ADDWORD_ALLOC_OK\n");
  return 0;
}
