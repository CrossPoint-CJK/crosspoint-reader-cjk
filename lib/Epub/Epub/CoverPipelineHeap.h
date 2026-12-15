#pragma once

#include <cstddef>

// Heap admission for the Home cover pipeline. The JPG decoder needs its own state plus
// working rows at once; attempting below that only fragments the heap, and because the
// thumbnail stays missing Home retries the whole thing on every entry. Deciding here,
// before any file work, keeps the failure cheap and lets the caller mark the book.
namespace cover_pipeline {

// The decoder needs the requested bytes free; exactly enough is enough.
constexpr bool heapAllowsDecode(const std::size_t freeHeap, const std::size_t requiredBytes) {
  return freeHeap >= requiredBytes;
}

// The cover snapshot is one contiguous region; it must fit in the largest free block.
constexpr bool heapAllowsCoverBuffer(const std::size_t largestFreeBlock, const std::size_t neededBytes) {
  return largestFreeBlock >= neededBytes;
}

}  // namespace cover_pipeline
