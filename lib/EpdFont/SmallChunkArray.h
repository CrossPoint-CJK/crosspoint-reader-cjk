#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <new>

// A small random-access array served from fixed-size blocks. The prewarm working arrays
// (glyph mappings, read order, merge buffer) were flat and needed 1.3-1.7 KiB contiguous
// while the device's largest free block was 0.6-1.3 KiB, so every prewarm failed. With
// blocks of kBlockBytes no request is larger than one block, and running out of heap is a
// plain `false` the caller can turn into PREWARM_FAILED instead of an abort.
// The block-pointer table lives on the heap (grown 8..64 slots, max 512 B in a request)
// so the object itself is three words: ParsedText holds a dozen of these arrays and an
// inline 64-pointer table made sizeof(ParsedText) alone a 2928 B allocation.
template <typename T, std::size_t kBlockBytes = 512>
class SmallChunkArray {
 public:
  static constexpr std::size_t kElementsPerBlock = kBlockBytes / sizeof(T);
  static_assert(kElementsPerBlock > 0, "block must hold at least one element");

  SmallChunkArray() = default;
  ~SmallChunkArray() { reset(); }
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
      if (!ensureTableSlot()) return false;
      T* block = new (std::nothrow) T[kElementsPerBlock]();
      if (block == nullptr) return false;
      table_[blockCount_++] = block;
    }
    return true;
  }

  // Exchanges storage with another array without freeing or copying blocks.
  void swap(SmallChunkArray& other) noexcept {
    T** const table = table_;
    table_ = other.table_;
    other.table_ = table;
    const std::uint8_t slots = tableSlots_;
    tableSlots_ = other.tableSlots_;
    other.tableSlots_ = slots;
    const std::uint16_t blocks = blockCount_;
    blockCount_ = other.blockCount_;
    other.blockCount_ = blocks;
    const std::uint32_t count = size_;
    size_ = other.size_;
    other.size_ = count;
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

  // Frees every block and the pointer table, returning to the empty state.
  void reset() {
    for (std::size_t i = 0; i < blockCount_; ++i) delete[] table_[i];
    delete[] table_;
    table_ = nullptr;
    tableSlots_ = 0;
    blockCount_ = 0;
    size_ = 0;
  }

  std::size_t size() const { return size_; }
  std::size_t blockCount() const { return blockCount_; }
  T& operator[](const std::size_t index) {
    assert(index < size_ && table_ != nullptr);
    return blockFor(index)[index % kElementsPerBlock];
  }
  const T& operator[](const std::size_t index) const {
    assert(index < size_ && table_ != nullptr);
    return blockFor(index)[index % kElementsPerBlock];
  }

 private:
  static constexpr std::size_t kMaxBlocks = 64;
  static constexpr std::size_t kInitialTableSlots = 8;

  // Takes a free slot in the pointer table, growing it (8, 16, 32, 64 pointers) if full.
  bool ensureTableSlot() {
    if (blockCount_ < tableSlots_) return true;
    if (tableSlots_ >= kMaxBlocks) return false;
    const std::size_t newSlots =
        tableSlots_ == 0 ? kInitialTableSlots : std::min<std::size_t>(kMaxBlocks, tableSlots_ * 2);
    T** next = new (std::nothrow) T*[newSlots]();
    if (next == nullptr) return false;
    for (std::size_t i = 0; i < blockCount_; ++i) next[i] = table_[i];
    delete[] table_;
    table_ = next;
    tableSlots_ = static_cast<std::uint8_t>(newSlots);
    return true;
  }

  void moveFrom(SmallChunkArray& other) noexcept {
    table_ = other.table_;
    tableSlots_ = other.tableSlots_;
    blockCount_ = other.blockCount_;
    size_ = other.size_;
    other.table_ = nullptr;
    other.tableSlots_ = 0;
    other.blockCount_ = 0;
    other.size_ = 0;
  }

  T* blockFor(const std::size_t index) const { return table_[index / kElementsPerBlock]; }

 public:
  // Base address of one block, for consumers that can prove a run stays inside it.
  const T* blockData(const std::size_t blockIndex) const {
    return blockIndex < blockCount_ ? table_[blockIndex] : nullptr;
  }

 private:
  T** table_ = nullptr;
  std::uint32_t size_ = 0;
  std::uint16_t blockCount_ = 0;
  std::uint8_t tableSlots_ = 0;  // slots allocated in table_ (0, 8, 16, 32, 64)
};

template <typename T, std::size_t kBlockBytes>
bool SmallChunkArray<T, kBlockBytes>::resize(const std::size_t count) {
  if (count == 0) {
    size_ = 0;  // shrink to empty; blocks stay for reuse (clear() semantics)
    return true;
  }
  if (!reserve(count)) return false;
  size_ = static_cast<std::uint32_t>(count);
  return true;
}
