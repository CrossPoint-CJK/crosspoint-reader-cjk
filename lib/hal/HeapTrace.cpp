#include "HeapTrace.h"

#include <Logging.h>
#include <esp_heap_caps.h>

namespace HeapTrace {
namespace {

constexpr size_t kLowHeapBytes = 4096;
unsigned pageNumber = 0;
size_t pageLowFree = static_cast<size_t>(-1);
size_t pageLowMax = static_cast<size_t>(-1);
size_t pageBiggestRequest = 0;
bool summaryReported = false;

}  // namespace

void mark(const char* label) {
#ifdef ENABLE_SERIAL_LOG
  // Block counts separate "one big chunk" from "hundreds of small chunks" without a
  // per-block walk (the public API exposes counts, not a histogram).
  multi_heap_info_t info{};
  heap_caps_get_info(&info, MALLOC_CAP_8BIT);
  LOG_INF("HEAP", "%s free=%u max=%u alloc_blocks=%u free_blocks=%u", label,
          static_cast<unsigned>(info.total_free_bytes), static_cast<unsigned>(info.largest_free_block),
          static_cast<unsigned>(info.allocated_blocks), static_cast<unsigned>(info.free_blocks));
#else
  (void)label;
#endif
}

void summaryIfLow() {
#ifdef ENABLE_SERIAL_LOG
  const size_t freeBytes = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  if (freeBytes >= kLowHeapBytes) {
    summaryReported = false;
    return;
  }
  if (summaryReported) return;
  summaryReported = true;
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  const size_t minEver = heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT);
  // A per-block size histogram is not exposed by the public heap API on this SDK, so a
  // coarse summary is what the log can honestly carry: totals plus the largest block.
  LOG_ERR("HEAP", "low free=%u max=%u minEver=%u total=%u", static_cast<unsigned>(freeBytes),
          static_cast<unsigned>(largest), static_cast<unsigned>(minEver),
          static_cast<unsigned>(heap_caps_get_total_size(MALLOC_CAP_8BIT)));
#else
  (void)freeBytes;
  (void)summaryReported;
#endif
}

void resetPage(const unsigned page) {
  pageNumber = page;
  pageLowFree = static_cast<size_t>(-1);
  pageLowMax = static_cast<size_t>(-1);
  pageBiggestRequest = 0;
}

void stage(const char* name) {
#ifdef ENABLE_SERIAL_LOG
  const size_t freeBytes = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  const size_t maxBytes = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (freeBytes < pageLowFree) pageLowFree = freeBytes;
  if (maxBytes < pageLowMax) pageLowMax = maxBytes;
  LOG_INF("PEAK", "stage=%s free=%u max=%u", name, static_cast<unsigned>(freeBytes), static_cast<unsigned>(maxBytes));
#else
  (void)name;
#endif
}

void noteRequest(const size_t bytes) {
  if (bytes > pageBiggestRequest) pageBiggestRequest = bytes;
}

void endPage() {
#ifdef ENABLE_SERIAL_LOG
  LOG_INF("PEAK", "page=%u low_free=%u low_max=%u biggest_req=%u", pageNumber, static_cast<unsigned>(pageLowFree),
          static_cast<unsigned>(pageLowMax), static_cast<unsigned>(pageBiggestRequest));
#endif
}

}  // namespace HeapTrace
