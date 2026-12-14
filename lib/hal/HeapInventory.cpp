#include "HeapInventory.h"

#include <Logging.h>
#include <esp_heap_caps.h>

namespace HeapInventory {
namespace {

std::size_t parsedTextBytes = 0;
std::size_t arenaBlocks = 0;
std::size_t pages = 0;
std::size_t advanceBytes = 0;
std::size_t pageBytes = 0;
bool lowHeapReported = false;

constexpr std::size_t kLowHeapThreshold = 4096;

}  // namespace

void addParsedTextBytes(const std::size_t delta) { parsedTextBytes += delta; }

void removeParsedTextBytes(const std::size_t bytes) {
  parsedTextBytes = bytes > parsedTextBytes ? 0 : parsedTextBytes - bytes;
}

void addArenaBlock() { ++arenaBlocks; }

void removeArenaBlock() {
  if (arenaBlocks > 0) --arenaBlocks;
}

void addPage() { ++pages; }

void removePage() {
  if (pages > 0) --pages;
}

void setAdvanceBytes(const std::size_t bytes) { advanceBytes = bytes; }

void addPageBytes(const std::size_t bytes) { pageBytes += bytes; }

void removePageBytes(const std::size_t bytes) { pageBytes = bytes > pageBytes ? 0 : pageBytes - bytes; }

Snapshot snapshot() {
  return {heap_caps_get_free_size(MALLOC_CAP_8BIT),
          heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
          parsedTextBytes,
          arenaBlocks,
          pages,
          advanceBytes,
          pageBytes,
          heap_caps_get_total_size(MALLOC_CAP_8BIT)};
}

void logPage(const std::size_t pageIndex) {
#ifdef ENABLE_SERIAL_LOG
  LOG_INF("MEM", "page=%u free=%u max=%u pages=%u pageBytes=%u glyphs=? prewarm=? arena=%u parsedText=%u advance=%u",
          static_cast<unsigned>(pageIndex), static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
          static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)), static_cast<unsigned>(pages),
          static_cast<unsigned>(pageBytes), static_cast<unsigned>(arenaBlocks * 1024),
          static_cast<unsigned>(parsedTextBytes), static_cast<unsigned>(advanceBytes));
#else
  (void)pageIndex;
#endif
}

void logIfLowHeap(const std::size_t freeBytes, [[maybe_unused]] const std::size_t largestBlock) {
  if (freeBytes >= kLowHeapThreshold) {
    lowHeapReported = false;
    return;
  }
  if (lowHeapReported) return;  // one line per episode, never a stream
  lowHeapReported = true;
  [[maybe_unused]] const std::size_t arena = arenaBlocks * 1024;
  LOG_ERR("MEM", "free=%u max=%u parsedText=%u blocks=%u sectionCache=? pages=%u glyphs=? advance=%u font=? arena=%u",
          static_cast<unsigned>(freeBytes), static_cast<unsigned>(largestBlock), static_cast<unsigned>(parsedTextBytes),
          static_cast<unsigned>(arenaBlocks), static_cast<unsigned>(pages), static_cast<unsigned>(advanceBytes),
          static_cast<unsigned>(arena));
}

}  // namespace HeapInventory
