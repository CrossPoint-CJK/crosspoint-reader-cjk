#include <CjkCodepointScan.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <Logging.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <new>
#include <string>
#include <vector>

namespace {
size_t allocations = 0;
constexpr int SD_ID = -37;
constexpr int SD_ID_B = -38;
constexpr int SD_ID_C = -39;
constexpr int SD_ID_D = -40;
constexpr int SD_ID_SKIP = -41;
constexpr uint32_t LIMIT = SdCardFont::MAX_PAGE_GLYPHS;
static_assert(LIMIT == 512);
constexpr uint8_t REGULAR_BIT = 1;
constexpr uint8_t BOLD_BIT = 2;
int arrayCalls = 0;
int utf8Calls = 0;
int compressedCalls = 0;
int prewarmResult = 0;
uint8_t prewarmMask = 0;
uint32_t prewarmCount = 0;
std::map<const SdCardFont*, std::vector<uint32_t>> arrayCodepoints;
std::map<const SdCardFont*, std::string> utf8Text;
std::string compressedText;
}  // namespace

void* operator new(size_t size) {
  ++allocations;
  if (void* p = std::malloc(size ? size : 1)) return p;
  throw std::bad_alloc();
}
void* operator new[](size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

// Link the real scope/recordText path, replacing only the device backends.
SdCardFont::~SdCardFont() = default;
void SdCardFont::clearCache() {}
void SdCardFont::resetStats() {}
void SdCardFont::logStats(const char*) {}
void SdCardFont::logOverflowStats(int) {}
void SdCardFont::beginOverflowPage() {}
int SdCardFont::prewarm(const char* text, uint8_t mask, bool metadataOnly, CancellationCallback cancelled,
                        const void* context) {
  assert(!metadataOnly);
  ++utf8Calls;
  prewarmMask = mask;
  utf8Text[this] += text;
  if (cancelled && cancelled(context)) return PREWARM_CANCELLED;
  return prewarmResult;
}
int SdCardFont::prewarm(uint32_t* points, uint32_t count, uint32_t capacity, uint8_t mask, bool metadataOnly,
                        CancellationCallback cancelled, const void* context) {
  assert(capacity == LIMIT && !metadataOnly && count <= capacity);
  ++arrayCalls;
  prewarmMask = mask;
  prewarmCount = count;
  auto& recorded = arrayCodepoints[this];
  recorded.assign(points, points + count);
  std::sort(recorded.begin(), recorded.end());
  if (cancelled && cancelled(context)) return PREWARM_CANCELLED;
  return prewarmResult;
}
void FontDecompressor::clearCache() {}
void FontDecompressor::resetStats() {}
void FontDecompressor::logStats(const char*) {}
FontDecompressor::~FontDecompressor() = default;
InflateReader::~InflateReader() = default;
int FontDecompressor::prewarmCache(const EpdFontData*, const char* text) {
  ++compressedCalls;
  compressedText = text;
  return 0;
}
const EpdFontData* EpdFontFamily::getData(Style) const { return regular->data; }

namespace {

void checkScope(FontCacheManager& manager, const char* text, uint32_t expected) {
  const auto previousCalls = arrayCalls;
  prewarmResult = 0;
  size_t scanDelta = 0;
  {
    auto scope = manager.createPrewarmScope();
    const auto before = allocations;
    manager.recordText(text, SD_ID, EpdFontFamily::REGULAR);
    manager.recordText("一", SD_ID, EpdFontFamily::BOLD);
    scanDelta = allocations - before;
    assert(scope.endScanAndPrewarm());
  }
  assert(arrayCalls == previousCalls + 1 && utf8Calls == 0 && prewarmCount == expected && prewarmMask == 3);
  std::printf("SD scope unique=%u scan allocations=%zu\n", expected, scanDelta);
  assert(scanDelta == 0);
}

void checkScan(CjkCodepointScan& scan, const char* label, const char* text, uint32_t expected, uint32_t rejected) {
  const auto before = allocations;
  const auto dropped = scan.append(text, REGULAR_BIT);
  const auto delta = allocations - before;
  std::printf("%s unique=%u allocations=%zu dropped=%u\n", label, scan.count, delta, dropped);
  assert(scan.count == expected && dropped == rejected && delta == 0);
}
}  // namespace

int main() {
  CjkCodepointScan scan;
  checkScan(scan, "mixed", "中A，中文，AA", 4, 0);
  checkScan(scan, "next fragment", "文，B中𠀀", 6, 0);
  const uint32_t ordered[] = {0x4E2D, 'A', 0xFF0C, 0x6587, 'B', 0x20000};
  assert(std::equal(ordered, ordered + 6, scan.codepoints));

  scan.reset();
  checkScan(scan, "invalid", "\x80\xc0\x80\xed\xa0\x80\xffX", 2, 0);
  assert(scan.codepoints[0] == REPLACEMENT_GLYPH && scan.codepoints[1] == 'X');
  scan.reset();
  checkScan(scan, "truncated", "\xf0\x90\x80", 1, 0);
  assert(scan.codepoints[0] == REPLACEMENT_GLYPH);

  std::string page;
  for (uint32_t cp = 0x4E00; cp < 0x4E00 + LIMIT; ++cp) utf8AppendCodepoint(cp, page);
  scan.reset();
  checkScan(scan, "one", "一", 1, 0);
  scan.reset();
  checkScan(scan, "full", page.c_str(), LIMIT, 0);
  checkScan(scan, "overflow", "一AB一C", LIMIT, 3);
  for (uint32_t i = 0; i < LIMIT; ++i) assert(scan.codepoints[i] == 0x4E00 + i);

  SdCardFont font;
  SdCardFont secondFont;
  const EpdFontGroup group{};
  EpdFontData data{};
  data.groups = &group;
  const EpdFont compressed(&data);
  const std::map<int, EpdFontFamily> fonts{{7, EpdFontFamily(&compressed)}};
  const std::map<int, SdCardFont*> sdFonts{{SD_ID, &font}, {SD_ID_B, &secondFont}};
  FontCacheManager manager(fonts, sdFonts);
  FontDecompressor decompressor;
  manager.setFontDecompressor(&decompressor);

  prewarmResult = 0;
  checkScope(manager, "一", 1);
  checkScope(manager, page.c_str(), LIMIT);
  {
    auto scope = manager.createPrewarmScope();
    manager.recordText("一", SD_ID, EpdFontFamily::ITALIC);
    prewarmResult = SdCardFont::PREWARM_CANCELLED;
    assert(!scope.endScanAndPrewarm());
    prewarmResult = 0;
  }
  const auto previousArrayCalls = arrayCalls;
  {
    auto scope = manager.createPrewarmScope();
    manager.recordText("中", SD_ID, EpdFontFamily::REGULAR);
    scope.cancel();
  }
  assert(arrayCalls == previousArrayCalls);
  checkScope(manager, "一", 1);

  // Two SD fonts in one scope: each receives exactly its own codepoints.
  arrayCodepoints.clear();
  utf8Text.clear();
  arrayCalls = 0;
  utf8Calls = 0;
  {
    auto scope = manager.createPrewarmScope();
    manager.recordText("中中中", SD_ID, EpdFontFamily::REGULAR);
    manager.recordText("１２", SD_ID_B, EpdFontFamily::REGULAR);
    assert(scope.endScanAndPrewarm());
  }
  const auto& first = arrayCodepoints[&font];
  const auto& second = arrayCodepoints[&secondFont];
  const std::vector<uint32_t> expectedFirst{0x4E2D};
  std::printf("multi-SD A_cps=%zu B_text=%s array=%d utf8=%d\n", first.size(), utf8Text[&secondFont].c_str(),
              arrayCalls, utf8Calls);
  assert(arrayCalls == 1 && first == expectedFirst);
  assert(second.empty() && utf8Text[&font].empty() && utf8Text[&secondFont] == "\xef\xbc\x91\xef\xbc\x92");

  // SD prewarm failure must not skip the compressed font in the same scope.
  utf8Text.clear();
  compressedCalls = 0;
  compressedText.clear();
  prewarmResult = SdCardFont::PREWARM_FAILED;
  {
    auto scope = manager.createPrewarmScope();
    manager.recordText("AABB", 7, EpdFontFamily::ITALIC);
    manager.recordText("九十", SD_ID_B, EpdFontFamily::ITALIC);
    assert(!scope.endScanAndPrewarm());
  }
  assert(compressedCalls == 1);
  prewarmResult = 0;
  std::printf("compressed after SD failure calls=%d text=%s mask=0x%02X\n", compressedCalls, compressedText.c_str(),
              prewarmMask);
  assert(compressedText == "AABB");

  // Mixed scope that succeeds: SD array plus compressed text both prewarmed.
  compressedCalls = 0;
  arrayCalls = 0;
  {
    auto scope = manager.createPrewarmScope();
    manager.recordText("AA", 7, EpdFontFamily::ITALIC);
    manager.recordText("一", SD_ID, EpdFontFamily::BOLD);
    manager.recordText("BB", 7, EpdFontFamily::ITALIC);
    assert(scope.endScanAndPrewarm());
  }
  assert(arrayCalls == 1 && prewarmMask == BOLD_BIT && prewarmCount == 1 && compressedCalls == 1);
  std::printf("mixed scope array=%d compressed=%d text=%s\n", arrayCalls, compressedCalls, compressedText.c_str());
  assert(compressedText == "AABB");

  // A scan that skips more fonts than it can track must never overreport the total.
  const auto runWide = [&fonts](int skippedCount, int repeatedFonts, int repeats) -> std::string {
    std::array<SdCardFont, 24> wideFonts;
    std::map<int, SdCardFont*> sd{
        {SD_ID, &wideFonts[0]}, {SD_ID_B, &wideFonts[1]}, {SD_ID_C, &wideFonts[2]}, {SD_ID_D, &wideFonts[3]}};
    for (int i = 0; i < skippedCount; i++) sd[SD_ID_SKIP - i] = &wideFonts[4 + i];
    FontCacheManager wide(fonts, sd);
    FontDecompressor decompressor;
    wide.setFontDecompressor(&decompressor);
    arrayCodepoints.clear();
    utf8Text.clear();
    cjkScanLogLines() = 0;
    cjkScanLog().clear();
    {
      auto scope = wide.createPrewarmScope();
      wide.recordText("中", SD_ID, EpdFontFamily::REGULAR);
      wide.recordText("一", SD_ID_B, EpdFontFamily::REGULAR);
      wide.recordText("丁", SD_ID_C, EpdFontFamily::REGULAR);
      wide.recordText("七", SD_ID_D, EpdFontFamily::REGULAR);
      for (int i = 0; i < skippedCount; i++) wide.recordText("字", SD_ID_SKIP - i, EpdFontFamily::REGULAR);
      for (int r = 0; r < repeats; r++) {
        for (int i = 0; i < repeatedFonts; i++) {
          wide.recordText("字", SD_ID_SKIP - (skippedCount - 1 - i), EpdFontFamily::REGULAR);
        }
      }
      assert(scope.endScanAndPrewarm());
    }
    assert(cjkScanLogLines() == 1);
    assert(arrayCodepoints[&wideFonts[0]].size() == 1);
    assert(utf8Text[&wideFonts[1]] == "一" && utf8Text[&wideFonts[2]] == "丁" && utf8Text[&wideFonts[3]] == "七");
    return cjkScanLog();
  };

  // Exactly MAX_TRACKED distinct skipped fonts, some recorded five times: exact 16.
  const auto exactLog = runWide(CjkScanTextGroups::MAX_TRACKED, 4, 5);
  std::printf("skipped-exact: %s", exactLog.c_str());
  assert(exactLog.find("skipped 16 font(s)") != std::string::npos);
  assert(exactLog.find("skipped 16+") == std::string::npos);
  assert(exactLog.find(" (+more)") != std::string::npos);

  // Two more distinct fonts than MAX_TRACKED, repeated five times each: the total
  // becomes a lower bound, never the inflated 26 the old accumulator produced.
  const auto boundLog = runWide(CjkScanTextGroups::MAX_TRACKED + 2, 3, 5);
  std::printf("skipped-bound: %s", boundLog.c_str());
  assert(boundLog.find("skipped 16+ font(s)") != std::string::npos);
  for (int inflated = 17; inflated <= 40; inflated++) {
    assert(boundLog.find("skipped " + std::to_string(inflated)) == std::string::npos);
  }
  assert(boundLog.find(" (+more)") != std::string::npos);
}
