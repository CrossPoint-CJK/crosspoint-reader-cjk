#pragma once

#include <cstddef>

// Host stub: tests run with a "healthy" heap so growth guards admit every request.
#ifndef MALLOC_CAP_8BIT
#define MALLOC_CAP_8BIT 0
#endif

inline size_t heap_caps_get_largest_free_block(int) { return 1u << 20; }
inline size_t heap_caps_get_free_size(int) { return 1u << 20; }
