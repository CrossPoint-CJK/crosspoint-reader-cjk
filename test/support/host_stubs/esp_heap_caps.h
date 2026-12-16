#pragma once

#include <cstddef>
#include <cstdlib>

// Host stand-in for the ESP-IDF heap capability queries used by the admission checks.
#define MALLOC_CAP_8BIT 0x0004

// Tests may shrink the simulated heap to reproduce on-device exhaustion.
inline size_t& hostLargestFreeBlock() {
  static size_t value = 1u << 20;
  return value;
}

inline size_t& hostFreeHeap() {
  static size_t value = 1u << 20;
  return value;
}

inline size_t heap_caps_get_largest_free_block(int) { return hostLargestFreeBlock(); }
inline size_t heap_caps_get_free_size(int) { return hostFreeHeap(); }

struct multi_heap_info_t {
  size_t total_free_bytes;
  size_t total_allocated_bytes;
  size_t largest_free_block;
  size_t minimum_free_bytes;
  size_t allocated_blocks;
  size_t free_blocks;
  size_t total_blocks;
};

inline size_t heap_caps_get_total_size(int) { return 1u << 20; }

inline void heap_caps_get_info(multi_heap_info_t* info, int) {
  info->total_free_bytes = hostFreeHeap();
  info->total_allocated_bytes = 0;
  info->largest_free_block = hostLargestFreeBlock();
  info->minimum_free_bytes = hostFreeHeap();
  info->allocated_blocks = 0;
  info->free_blocks = 0;
  info->total_blocks = 0;
}

inline size_t heap_caps_get_minimum_free_size(int) { return 1u << 20; }

// Raw block allocation used by the chunked word arena; the host build maps it to malloc
// so the arena's block-chain behaviour is exercised without the ESP-IDF heap.
inline bool& hostHeapMallocRefused() {
  static bool value = false;
  return value;
}

inline void* heap_caps_malloc(size_t size, int) {
  if (hostHeapMallocRefused()) return nullptr;
  return std::malloc(size ? size : 1);
}
inline void heap_caps_free(void* pointer) { std::free(pointer); }
