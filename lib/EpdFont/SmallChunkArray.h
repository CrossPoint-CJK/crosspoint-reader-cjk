#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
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
  SmallChunkArray(SmallChunkArray&& other) noexcept { moveFrom(other); }
  SmallChunkArray& operator=(SmallChunkArray&& other) noexcept {
    if (this != &other) {
      reset();
      moveFrom(other);
    }
    return *this;
  }

  // Grows the array to `count` elements (zero-initialised new slots). Returns false when a
  // block could not be obtained; the already-added elements stay valid.
  bool resize(const std::size_t count);

  // Inserts `value` before `index`, shifting the tail up by one slot. Returns false when
  // a new block is needed and cannot be taken; the array is then unchanged.
  bool insert(const std::size_t index, const T& value) {
    if (index > size_) return false;
    if (!resize(size_ + 1)) return false;
    for (std::size_t i = size_ - 1; i > index; --i) (*this)[i] = (*this)[i - 1];
    (*this)[index] = value;
    return true;
  }

  // True when one more element fits into the blocks already held, i.e. appending needs
  // no allocation at all.
  bool canAppendOne() const { return size_ < blockCount_ * kElementsPerBlock; }

  // Slots held across all blocks taken so far.
  std::size_t capacity() const { return blockCount_ * kElementsPerBlock; }
  bool empty() const { return size_ == 0; }

  // Drops every element but keeps the blocks (reset() frees them).
  void clear() { size_ = 0; }

  // Takes blocks until `count` elements fit, without changing size().
  bool reserve(const std::size_t count) {
    const std::size_t neededBlocks = (count + kElementsPerBlock - 1) / kElementsPerBlock;
    if (neededBlocks > kMaxBlocks) return false;
    while (blockCount_ < neededBlocks) {
      T* block = new (std::nothrow) T[kElementsPerBlock]();
      if (block == nullptr) return false;
      blocks_[blockCount_++] = block;
    }
    return true;
  }

  // Appends one element; false when a block was needed and could not be taken.
  bool push_back(const T& value) {
    if (!resize(size_ + 1)) return false;
    (*this)[size_ - 1] = value;
    return true;
  }

  // Removes the first `count` elements, shifting the rest down; blocks are kept.
  void eraseFront(const std::size_t count) {
    if (count == 0) return;
    if (count >= size_) {
      size_ = 0;
      return;
    }
    for (std::size_t i = count; i < size_; ++i) (*this)[i - count] = (*this)[i];
    size_ -= count;
  }

  // Random-access iterator so std::sort (and friends) work on a block-chained array
  // unchanged: elements inside a block are contiguous, so dereferencing resolves through
  // the block table by index.
  template <bool kConst>
  class Iterator {
   public:
    using iterator_category = std::random_access_iterator_tag;
    using value_type = T;
    using difference_type = std::ptrdiff_t;
    using pointer = std::conditional_t<kConst, const T*, T*>;
    using reference = std::conditional_t<kConst, const T&, T&>;
    using Owner = std::conditional_t<kConst, const SmallChunkArray, SmallChunkArray>;

    Iterator(Owner* owner, std::size_t index) : owner_(owner), index_(index) {}
    reference operator*() const { return (*owner_)[index_]; }
    pointer operator->() const { return &(*owner_)[index_]; }
    reference operator[](const difference_type n) const { return (*owner_)[static_cast<std::size_t>(index_ + n)]; }
    Iterator& operator++() {
      ++index_;
      return *this;
    }
    Iterator operator++(int) {
      Iterator copy = *this;
      ++index_;
      return copy;
    }
    Iterator& operator--() {
      --index_;
      return *this;
    }
    Iterator operator--(int) {
      Iterator copy = *this;
      --index_;
      return copy;
    }
    Iterator& operator+=(const difference_type n) {
      index_ += static_cast<std::size_t>(n);
      return *this;
    }
    Iterator& operator-=(const difference_type n) {
      index_ -= static_cast<std::size_t>(n);
      return *this;
    }
    Iterator operator+(const difference_type n) const { return Iterator(owner_, index_ + n); }
    Iterator operator-(const difference_type n) const { return Iterator(owner_, index_ - n); }
    difference_type operator-(const Iterator& other) const {
      return static_cast<difference_type>(index_) - static_cast<difference_type>(other.index_);
    }
    bool operator==(const Iterator& other) const { return index_ == other.index_; }
    bool operator!=(const Iterator& other) const { return index_ != other.index_; }
    bool operator<(const Iterator& other) const { return index_ < other.index_; }
    bool operator>(const Iterator& other) const { return index_ > other.index_; }
    bool operator<=(const Iterator& other) const { return index_ <= other.index_; }
    bool operator>=(const Iterator& other) const { return index_ >= other.index_; }
    std::size_t index() const { return index_; }

   private:
    Owner* owner_;
    std::size_t index_;
  };

  using iterator = Iterator<false>;
  using const_iterator = Iterator<true>;

  iterator begin() { return iterator(this, 0); }
  iterator end() { return iterator(this, size_); }
  const_iterator begin() const { return const_iterator(this, 0); }
  const_iterator end() const { return const_iterator(this, size_); }

  // Frees every block and returns to the empty state.
  void reset() {
    for (std::size_t i = 0; i < blockCount_; ++i) delete[] blocks_[i];
    for (std::size_t i = 0; i < kMaxBlocks; ++i) blocks_[i] = nullptr;
    blockCount_ = 0;
    size_ = 0;
  }

  std::size_t size() const { return size_; }
  std::size_t blockCount() const { return blockCount_; }
  T& operator[](const std::size_t index) { return blockFor(index)[index % kElementsPerBlock]; }
  const T& operator[](const std::size_t index) const { return blockFor(index)[index % kElementsPerBlock]; }

 private:
  static constexpr std::size_t kMaxBlocks = 64;

  void moveFrom(SmallChunkArray& other) noexcept {
    for (std::size_t i = 0; i < kMaxBlocks; ++i) {
      blocks_[i] = (i < other.blockCount_) ? other.blocks_[i] : nullptr;
    }
    blockCount_ = other.blockCount_;
    size_ = other.size_;
    for (std::size_t i = 0; i < kMaxBlocks; ++i) other.blocks_[i] = nullptr;
    other.blockCount_ = 0;
    other.size_ = 0;
  }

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
