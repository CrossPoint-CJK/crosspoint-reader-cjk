#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

// In-memory HalFile/FsFile so the host test can drive Page::deserialize byte by byte.
class HalFile {
 public:
  std::vector<uint8_t> bytes;
  size_t pos = 0;

  size_t read(void* dst, size_t len) {
    const size_t remaining = bytes.size() - pos;
    const size_t take = len < remaining ? len : remaining;
    if (take > 0) {
      std::memcpy(dst, bytes.data() + pos, take);
      pos += take;
    }
    return take;
  }

  size_t write(const void* src, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(src);
    bytes.insert(bytes.end(), p, p + len);
    return len;
  }

  size_t size() const { return bytes.size(); }
};

using FsFile = HalFile;
