#pragma once

#include <cstddef>

// Minimal host HalFile for TextBlock's serialize/deserialize link surface (unused here).
class HalFile {
 public:
  size_t read(void*, size_t) { return 0; }
  size_t write(const void*, size_t) { return 0; }
};
