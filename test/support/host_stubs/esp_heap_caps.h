#pragma once

#include <cstddef>

// Host stub: tests run with a "healthy" heap so growth guards admit every request.
#ifndef MALLOC_CAP_8BIT
#define MALLOC_CAP_8BIT 0
#endif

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
