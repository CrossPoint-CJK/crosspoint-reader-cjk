#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

// A small random-access array served from fixed-size blocks. The prewarm working arrays
// (glyph mappings, read order, merge buffer) were flat and needed 1.3-1.7 KiB contiguous
// while the device's largest free block was 0.6-1.3 KiB, so every prewarm failed. With
// blocks of kBlockBytes no request is larger than one block, and running out of heap is a
// plain `false` the caller can turn into PREWARM_FAILED instead of an abort.
template <typename T, std::size_t kBlockBytes = 512>
class SmallChunkArray {
 public:
  static constexpr std::size_t kElementsPerBlock = kBlockBytes / sizeof(T);
  static_assert(kElementsPerBlock > 0, "block must hold at least one element");

  SmallChunkArray() = default;
  ~SmallChunkArray() {
    for (std::size_t i = 0; i < blockCount_; ++i) delete[] blocks_[i];
  }
  SmallChunkArray(const SmallChunkArray&) = delete;
  SmallChunkArray& operator=(const SmallChunkArray&) = delete;

  // Grows the array to `count` elements (zero-initialised new slots). Returns false when a
  // block could not be obtained; the already-added elements stay valid.
  bool resize(const std::size_t count);

  std::size_t size() const { return size_; }
  std::size_t blockCount() const { return blockCount_; }
  T& operator[](const std::size_t index) { return blockFor(index)[index % kElementsPerBlock]; }
  const T& operator[](const std::size_t index) const { return blockFor(index)[index % kElementsPerBlock]; }

 private:
  static constexpr std::size_t kMaxBlocks = 64;
  T* blockFor(const std::size_t index) const { return blocks_[index / kElementsPerBlock]; }

  T* blocks_[kMaxBlocks] = {};
  std::size_t blockCount_ = 0;
  std::size_t size_ = 0;
};

template <typename T, std::size_t kBlockBytes>
bool SmallChunkArray<T, kBlockBytes>::resize(const std::size_t count) {
  if (count == 0) return true;
  const std::size_t neededBlocks = (count + kElementsPerBlock - 1) / kElementsPerBlock;
  if (neededBlocks > kMaxBlocks) return false;
  while (blockCount_ < neededBlocks) {
    T* block = new (std::nothrow) T[kElementsPerBlock]();
    if (block == nullptr) return false;
    blocks_[blockCount_++] = block;
  }
  size_ = count;
  return true;
}
