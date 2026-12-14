#include "HeapTrace.h"

#include <Logging.h>
#include <esp_heap_caps.h>

namespace HeapTrace {
namespace {

constexpr size_t kLowHeapBytes = 4096;
bool summaryReported = false;

}  // namespace

void mark(const char* label) {
  LOG_INF("HEAP", "%s free=%u max=%u", label, static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
          static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
}

void summaryIfLow() {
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
}

}  // namespace HeapTrace
