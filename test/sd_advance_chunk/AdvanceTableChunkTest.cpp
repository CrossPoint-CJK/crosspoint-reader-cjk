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

constexpr size_t MAX_SEEN = ADVANCE_SCAN_MAX_CODEPOINTS + 8;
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
bool alreadySeen(uint32_t cp) { return std::find(seen, seen + seenCount, cp) != seen + seenCount; }

void recordWindow(const uint32_t* codepoints, uint32_t count) {
  ++flushCount;
  flushCodepoints += count;
  if (count > flushMax) flushMax = count;
  for (uint32_t i = 0; i < count; i++) {
    if (!alreadySeen(codepoints[i])) seen[seenCount++] = codepoints[i];
  }
}

struct Measurement {
  size_t allocations;
  size_t maxAllocation;
  bool hitCap;
  uint32_t accepted;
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
  return Measurement{allocations, maxAllocation, scan.hitCap, scan.accepted};
}

std::string distinctText(uint32_t first, uint32_t count, uint32_t passes) {
  std::string text;
  for (uint32_t pass = 0; pass < passes; pass++) {
    for (uint32_t i = 0; i < count; i++) utf8AppendCodepoint(first + i, text);
  }
  return text;
}

void report(const char* label, const Measurement& m) {
  std::printf("%s accepted=%u flushes=%zu fetched=%zu union=%zu max_window=%zu allocs=%zu max_alloc=%zu hitCap=%d\n",
              label, m.accepted, flushCount, flushCodepoints, seenCount, flushMax, m.allocations, m.maxAllocation,
              static_cast<int>(m.hitCap));
}

bool coversRange(uint32_t first, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    if (!alreadySeen(first + i)) return false;
  }
  return true;
}
}  // namespace

int main() {
  static_assert(sizeof(AdvanceTableScan) <= 1040);
  std::printf("window=%u struct_bytes=%zu cap=%u\n", static_cast<unsigned>(ADVANCE_SCAN_WINDOW),
              sizeof(AdvanceTableScan), static_cast<unsigned>(ADVANCE_SCAN_MAX_CODEPOINTS));

  // One short string: everything stays in the window until finish().
  {
    auto m = runScan("中中A A一");
    report("single-window", m);
    assert(seenCount == 4 && flushCount == 1 && !m.hitCap && m.accepted == 4);
    assert(m.allocations == 0 && m.maxAllocation == 0);
  }

  // Cross-window duplicates must neither drop codepoints nor trip the cap.
  {
    auto m = runScan(distinctText(0x4E00, 300, 3));
    report("repeat-x3", m);
    assert(coversRange(0x4E00, 300) && seenCount == 300 && flushMax <= ADVANCE_SCAN_WINDOW);
    assert(!m.hitCap && m.accepted == 900 && flushCount == 4);
    assert(m.allocations == 0 && m.maxAllocation == 0);
  }

  // 4,800 characters with six passes: every distinct codepoint still arrives.
  {
    auto m = runScan(distinctText(0x4E00, 800, 6));
    report("repeat-x6", m);
    assert(coversRange(0x4E00, 800) && seenCount == 800 && flushMax <= ADVANCE_SCAN_WINDOW);
    assert(m.hitCap && m.accepted == ADVANCE_SCAN_MAX_CODEPOINTS && flushCount == 16);
    assert(m.allocations == 0 && m.maxAllocation == 0);
  }

  // Hard cap: strictly distinct codepoints stop at 4,096 and nothing past it is fetched.
  {
    auto m = runScan(distinctText(0x4E00, 4100, 1));
    report("above-cap", m);
    assert(m.hitCap && m.accepted == ADVANCE_SCAN_MAX_CODEPOINTS);
    assert(coversRange(0x4E00, ADVANCE_SCAN_MAX_CODEPOINTS));
    assert(seenCount == ADVANCE_SCAN_MAX_CODEPOINTS && !alreadySeen(0x4E00 + 4096));
    assert(flushCount == ADVANCE_SCAN_MAX_CODEPOINTS / ADVANCE_SCAN_WINDOW);
    assert(flushCodepoints == ADVANCE_SCAN_MAX_CODEPOINTS && flushMax == ADVANCE_SCAN_WINDOW);
    assert(m.allocations == 0 && m.maxAllocation == 0);
  }

  // Space and hyphen are detected once, so the caller injects them a single time.
  {
    AdvanceTableScan scan;
    const auto flush = [](uint32_t*, uint32_t) {};
    scan.appendText("a-b", flush);
    scan.appendText(" c", flush);
    scan.finish(flush);
    assert(scan.sawHyphen && scan.sawSpace && !scan.hitCap);
    std::printf("injection sawSpace=%d sawHyphen=%d\n", static_cast<int>(scan.sawSpace),
                static_cast<int>(scan.sawHyphen));
  }

  std::printf("ADVANCE_CHUNK_OK\n");
}
