#pragma once

#include <cstddef>
#include <cstdint>

// One-line heap inventory for diagnosing "free is fine but maxAlloc is tiny": it reports
// who is holding the memory, not just how much is left. Producers update the counters
// they know exactly; anything not tracked prints '?' instead of a guess.
namespace HeapInventory {

void addParsedTextBytes(std::size_t delta);
void removeParsedTextBytes(std::size_t bytes);
void addArenaBlock();
void removeArenaBlock();
void addPage();
void removePage();
void setAdvanceBytes(std::size_t bytes);
void addPageBytes(std::size_t bytes);
void removePageBytes(std::size_t bytes);

// One [MEM] line per rendered page (ENABLE_SERIAL_LOG only), so the reading-phase
// footprint is visible page by page instead of only when the heap is already dying.
void logPage(std::size_t pageIndex);

struct Snapshot {
  std::size_t freeBytes;
  std::size_t largestBlock;
  std::size_t parsedTextBytes;
  std::size_t arenaBlocks;
  std::size_t pages;
  std::size_t advanceBytes;
  std::size_t pageBytes;
  std::size_t totalBytes;
};

Snapshot snapshot();

// Emits the single [MEM] line. Rate limited: at most one line per `free < 4096` episode.
void logIfLowHeap(const std::size_t freeBytes, const std::size_t largestBlock);

}  // namespace HeapInventory
