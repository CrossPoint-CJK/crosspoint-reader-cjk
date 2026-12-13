#include <CjkCodepointScan.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <new>
#include <string>

namespace {
size_t allocations = 0;
constexpr int SD_ID = -37;
constexpr uint32_t LIMIT = SdCardFont::MAX_PAGE_GLYPHS;
static_assert(LIMIT == 512);
uint32_t prewarmCount = 0;
uint8_t prewarmMask = 0;
int calls = 0;
int compressedCalls = 0;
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
int SdCardFont::prewarm(const char*, uint8_t, bool, CancellationCallback, const void*) { std::abort(); }
int SdCardFont::prewarm(uint32_t* points, uint32_t count, uint32_t capacity, uint8_t mask, bool metadataOnly,
                        CancellationCallback cancelled, const void* context) {
  assert(capacity == LIMIT && !metadataOnly && count <= capacity);
  assert(points[0] == 0x4E00);
  ++calls;
  prewarmCount = count;
  prewarmMask = mask;
  return cancelled && cancelled(context) ? PREWARM_CANCELLED : 0;
}
void FontDecompressor::clearCache() {}
void FontDecompressor::resetStats() {}
void FontDecompressor::logStats(const char*) {}
FontDecompressor::~FontDecompressor() = default;
InflateReader::~InflateReader() = default;
int FontDecompressor::prewarmCache(const EpdFontData*, const char* text) {
  assert(std::strcmp(text, "AABB") == 0);
  ++compressedCalls;
  return 0;
}
const EpdFontData* EpdFontFamily::getData(Style style) const {
  assert(style == ITALIC);
  return regular->data;
}

namespace {
void checkScope(FontCacheManager& manager, const char* text, uint32_t expected) {
  const auto before = allocations;
  const auto previousCalls = calls;
  {
    auto scope = manager.createPrewarmScope();
    manager.recordText(text, SD_ID, EpdFontFamily::REGULAR);
    manager.recordText("一", SD_ID, EpdFontFamily::BOLD);
    assert(scope.endScanAndPrewarm());
  }
  assert(calls == previousCalls + 1 && prewarmCount == expected && prewarmMask == 3);
  const auto delta = allocations - before;
  std::printf("SD scope unique=%u allocations=%zu\n", expected, delta);
  assert(delta == 0);
}

void checkScan(CjkCodepointScan& scan, const char* label, const char* text, uint32_t expected, uint32_t rejected) {
  const auto before = allocations;
  const auto dropped = scan.append(text, SD_ID, EpdFontFamily::REGULAR);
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

  scan.count = 0;
  checkScan(scan, "invalid", "\x80\xc0\x80\xed\xa0\x80\xffX", 2, 0);
  assert(scan.codepoints[0] == REPLACEMENT_GLYPH && scan.codepoints[1] == 'X');
  scan.count = 0;
  checkScan(scan, "truncated", "\xf0\x90\x80", 1, 0);
  assert(scan.codepoints[0] == REPLACEMENT_GLYPH);

  std::string page;
  for (uint32_t cp = 0x4E00; cp < 0x4E00 + LIMIT; ++cp) utf8AppendCodepoint(cp, page);
  scan.count = 0;
  checkScan(scan, "one", "一", 1, 0);
  scan.count = 0;
  checkScan(scan, "full", page.c_str(), LIMIT, 0);
  checkScan(scan, "overflow", "一AB一C", LIMIT, 3);
  for (uint32_t i = 0; i < LIMIT; ++i) assert(scan.codepoints[i] == 0x4E00 + i);

  SdCardFont font;
  const EpdFontGroup group{};
  EpdFontData data{};
  data.groups = &group;
  const EpdFont compressed(&data);
  const std::map<int, EpdFontFamily> fonts{{7, EpdFontFamily(&compressed)}};
  const std::map<int, SdCardFont*> sdFonts{{SD_ID, &font}};
  FontCacheManager manager(fonts, sdFonts);
  checkScope(manager, "一", 1);
  checkScope(manager, page.c_str(), LIMIT);
  {
    auto scope = manager.createPrewarmScope();
    manager.recordText("一", SD_ID, EpdFontFamily::ITALIC);
    assert(!scope.endScanAndPrewarm([](const void*) { return true; }));
  }
  const auto previousCalls = calls;
  {
    auto scope = manager.createPrewarmScope();
    manager.recordText("中", SD_ID, EpdFontFamily::REGULAR);
    scope.cancel();
  }
  assert(calls == previousCalls);
  checkScope(manager, "一", 1);

  FontDecompressor decompressor;
  manager.setFontDecompressor(&decompressor);
  {
    auto scope = manager.createPrewarmScope();
    manager.recordText("AA", 7, EpdFontFamily::ITALIC);
    manager.recordText("一", SD_ID, EpdFontFamily::BOLD);
    manager.recordText("BB", 7, EpdFontFamily::ITALIC);
    assert(scope.endScanAndPrewarm());
  }
  assert(prewarmMask == 2 && prewarmCount == 1 && compressedCalls == 1);
}
