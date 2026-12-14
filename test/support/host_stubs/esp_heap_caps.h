#pragma once

#include <cstddef>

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

inline size_t heap_caps_get_total_size(int) { return 1u << 20; }

inline size_t heap_caps_get_minimum_free_size(int) { return 1u << 20; }
