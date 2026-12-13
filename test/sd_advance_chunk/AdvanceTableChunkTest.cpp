// Host test for the chunked advance-table scan extracted from SdCardFont.cpp.
#include <Utf8.h>

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>

#include "advance_scan_block.h"

namespace {
size_t allocations = 0;
size_t maxAllocation = 0;

constexpr size_t MAX_SEEN = 16384;
uint32_t seen[MAX_SEEN];
size_t seenCount = 0;

size_t flushCount = 0;
size_t flushCodepoints = 0;
size_t flushMax = 0;
}  // namespace

void* operator new(size_t size) {
  ++allocations;
  if (size > maxAllocation) maxAllocation = size;
  if (void* p = std::malloc(size ? size : 1)) return p;
  throw std::bad_alloc();
}
void* operator new[](size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

namespace {
void recordWindow(uint32_t* codepoints, uint32_t count) {
  ++flushCount;
  flushCodepoints += count;
  if (count > flushMax) flushMax = count;
  std::sort(codepoints, codepoints + count);
  for (uint32_t i = 0; i < count; i++) {
    const uint32_t cp = codepoints[i];
    if (std::find(seen, seen + seenCount, cp) == seen + seenCount) seen[seenCount++] = cp;
  }
}

struct Measurement {
  size_t allocations;
  size_t maxAllocation;
};

Measurement runScan(const std::string& text) {
  seenCount = 0;
  flushCount = 0;
  flushCodepoints = 0;
  flushMax = 0;
  allocations = 0;
  maxAllocation = 0;
  AdvanceTableScan scan;
  const auto flush = [](uint32_t* codepoints, uint32_t count) { recordWindow(codepoints, count); };
  scan.appendText(text.c_str(), flush);
  scan.finish(flush);
  return Measurement{allocations, maxAllocation};
}

std::string distinctText(uint32_t first, uint32_t count, uint32_t passes) {
  std::string text;
  for (uint32_t pass = 0; pass < passes; pass++) {
    for (uint32_t i = 0; i < count; i++) utf8AppendCodepoint(first + i, text);
  }
  return text;
}

void report(const char* label, const Measurement& m) {
  std::printf("%s flushes=%zu fetched=%zu union=%zu max_window=%zu allocs=%zu max_alloc=%zu\n", label, flushCount,
              flushCodepoints, seenCount, flushMax, m.allocations, m.maxAllocation);
}

bool coversRange(uint32_t first, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    if (std::find(seen, seen + seenCount, first + i) == seen + seenCount) return false;
  }
  return true;
}
}  // namespace

int main() {
  std::printf("window=%u struct_bytes=%zu\n", static_cast<unsigned>(ADVANCE_SCAN_WINDOW), sizeof(AdvanceTableScan));

  // One short string: everything stays in the window until finish().
  {
    auto m = runScan("中中A A一");
    report("single-window", m);
    assert(seenCount == 4 && flushCount == 1);
    assert(m.allocations == 0 && m.maxAllocation == 0);
  }

  // 3,000 repeats of one codepoint, then 20 brand-new ones: nothing may be lost.
  {
    std::string text;
    for (uint32_t i = 0; i < 3000; i++) utf8AppendCodepoint(0x4E2D, text);
    for (uint32_t i = 0; i < 20; i++) utf8AppendCodepoint(0x5000 + i, text);
    auto m = runScan(text);
    report("repeats-then-new", m);
    assert(coversRange(0x5000, 20) && seenCount == 21 && flushCount == 1);
    assert(m.allocations == 0 && m.maxAllocation == 0);
  }

  // 4,800 characters with six passes: repeats never stop the scan and cost no memory.
  {
    auto m = runScan(distinctText(0x4E00, 800, 6));
    report("repeat-x6", m);
    assert(coversRange(0x4E00, 800) && seenCount == 800 && flushMax <= ADVANCE_SCAN_WINDOW);
    assert(m.allocations == 0 && m.maxAllocation == 0);
  }

  // 10,000 distinct codepoints: the whole text is scanned, no cap, no early stop.
  {
    auto m = runScan(distinctText(0x4E00, 10000, 1));
    report("unique-10000", m);
    assert(coversRange(0x4E00, 10000) && seenCount == 10000);
    assert(flushCount == 10000 / ADVANCE_SCAN_WINDOW + 1);
    assert(flushCodepoints == 10000 && flushMax == ADVANCE_SCAN_WINDOW);
    assert(m.allocations == 0 && m.maxAllocation == 0);
  }

  // Space and hyphen are detected once, so the caller injects them a single time.
  {
    AdvanceTableScan scan;
    const auto flush = [](uint32_t*, uint32_t) {};
    scan.appendText("a-b", flush);
    scan.appendText(" c", flush);
    scan.finish(flush);
    assert(scan.sawHyphen && scan.sawSpace);
    std::printf("injection sawSpace=%d sawHyphen=%d\n", static_cast<int>(scan.sawSpace),
                static_cast<int>(scan.sawHyphen));
  }

  std::printf("ADVANCE_CHUNK_OK\n");
}
