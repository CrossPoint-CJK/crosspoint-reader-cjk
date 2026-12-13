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

constexpr size_t MAX_SEEN = ADVANCE_SCAN_MAX_CODEPOINTS + 64;
uint32_t seen[MAX_SEEN];
size_t seenCount = 0;

// Mirrors the bounded advance table: codepoints past ADVANCE_TABLE_LIMIT are not
// remembered, exactly like mergeIntoAdvanceTable dropping the sorted tail.
uint32_t table[ADVANCE_TABLE_LIMIT];
size_t tableCount = 0;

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
bool inSeen(uint32_t cp) { return std::find(seen, seen + seenCount, cp) != seen + seenCount; }
bool known(uint32_t cp) { return std::binary_search(table, table + tableCount, cp); }

void remember(uint32_t cp) {
  const auto it = std::lower_bound(table, table + tableCount, cp);
  if (it != table + tableCount && *it == cp) return;
  if (tableCount == ADVANCE_TABLE_LIMIT && it == table + tableCount) return;  // tail is dropped
  auto insertAt = static_cast<size_t>(it - table);
  const size_t limit = ADVANCE_TABLE_LIMIT;
  const size_t last = std::min(tableCount, limit - 1);
  for (size_t i = last; i > insertAt; i--) table[i] = table[i - 1];
  table[insertAt] = cp;
  tableCount = std::min(tableCount + 1, limit);
}

void recordWindow(uint32_t* codepoints, uint32_t count) {
  ++flushCount;
  flushCodepoints += count;
  if (count > flushMax) flushMax = count;
  std::sort(codepoints, codepoints + count);
  for (uint32_t i = 0; i < count; i++) {
    if (!inSeen(codepoints[i])) seen[seenCount++] = codepoints[i];
    remember(codepoints[i]);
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
  tableCount = 0;
  flushCount = 0;
  flushCodepoints = 0;
  flushMax = 0;
  allocations = 0;
  maxAllocation = 0;
  AdvanceTableScan scan;
  const auto flush = [](uint32_t* codepoints, uint32_t count) { recordWindow(codepoints, count); };
  scan.appendText(text.c_str(), flush, known);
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
  std::printf(
      "%s accepted=%u flushes=%zu fetched=%zu union=%zu table=%zu max_window=%zu allocs=%zu max_alloc=%zu hitCap=%d\n",
      label, m.accepted, flushCount, flushCodepoints, seenCount, tableCount, flushMax, m.allocations, m.maxAllocation,
      static_cast<int>(m.hitCap));
}

bool coversRange(uint32_t first, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    if (!inSeen(first + i)) return false;
  }
  return true;
}
}  // namespace

int main() {
  static_assert(sizeof(AdvanceTableScan) <= 1040);
  std::printf("window=%u struct_bytes=%zu cap=%u table_limit=%d\n", static_cast<unsigned>(ADVANCE_SCAN_WINDOW),
              sizeof(AdvanceTableScan), static_cast<unsigned>(ADVANCE_SCAN_MAX_CODEPOINTS), ADVANCE_TABLE_LIMIT);

  // One short string: everything stays in the window until finish().
  {
    auto m = runScan("中中A A一");
    report("single-window", m);
    assert(seenCount == 4 && flushCount == 1 && !m.hitCap && m.accepted == 4);
    assert(m.allocations == 0 && m.maxAllocation == 0);
  }

  // 3,000 repeats of one codepoint, then 20 brand-new ones: nothing may be lost.
  {
    std::string text;
    for (uint32_t i = 0; i < 3000; i++) utf8AppendCodepoint(0x4E2D, text);
    for (uint32_t i = 0; i < 20; i++) utf8AppendCodepoint(0x5000 + i, text);
    auto m = runScan(text);
    report("repeats-then-new", m);
    assert(coversRange(0x5000, 20) && seenCount == 21 && m.accepted == 21 && !m.hitCap);
    assert(m.allocations == 0 && m.maxAllocation == 0);
  }

  // Cross-window duplicates must neither drop codepoints nor trip the cap.
  {
    auto m = runScan(distinctText(0x4E00, 300, 3));
    report("repeat-x3", m);
    assert(coversRange(0x4E00, 300) && seenCount == 300 && flushMax <= ADVANCE_SCAN_WINDOW);
    assert(!m.hitCap && m.accepted == 300 && flushCount == 2);
    assert(m.allocations == 0 && m.maxAllocation == 0);
  }

  // 4,800 characters with six passes: repeats stop consuming the budget.
  {
    auto m = runScan(distinctText(0x4E00, 800, 6));
    report("repeat-x6", m);
    assert(coversRange(0x4E00, 800) && seenCount == 800 && flushMax <= ADVANCE_SCAN_WINDOW);
    // Repeats are recognised (table hit or still in the window), so only 800 are counted.
    assert(!m.hitCap && m.accepted == 800 && flushCount == 4 && tableCount == 768);
    assert(m.allocations == 0 && m.maxAllocation == 0);
  }

  // Hard cap on strictly distinct codepoints: stop at 4,096, fetch nothing past it.
  {
    auto m = runScan(distinctText(0x4E00, 4100, 1));
    report("unique-cap", m);
    assert(m.hitCap && m.accepted == ADVANCE_SCAN_MAX_CODEPOINTS);
    assert(coversRange(0x4E00, ADVANCE_SCAN_MAX_CODEPOINTS));
    assert(seenCount == ADVANCE_SCAN_MAX_CODEPOINTS && !inSeen(0x4E00 + 4096));
    assert(flushCount == ADVANCE_SCAN_MAX_CODEPOINTS / ADVANCE_SCAN_WINDOW);
    assert(flushCodepoints == ADVANCE_SCAN_MAX_CODEPOINTS && flushMax == ADVANCE_SCAN_WINDOW);
    assert(m.allocations == 0 && m.maxAllocation == 0);
  }

  // Space and hyphen are detected once, so the caller injects them a single time.
  {
    AdvanceTableScan scan;
    const auto flush = [](uint32_t*, uint32_t) {};
    const auto none = [](uint32_t) { return false; };
    scan.appendText("a-b", flush, none);
    scan.appendText(" c", flush, none);
    scan.finish(flush);
    assert(scan.sawHyphen && scan.sawSpace && !scan.hitCap);
    std::printf("injection sawSpace=%d sawHyphen=%d\n", static_cast<int>(scan.sawSpace),
                static_cast<int>(scan.sawHyphen));
  }

  std::printf("ADVANCE_CHUNK_OK\n");
}
