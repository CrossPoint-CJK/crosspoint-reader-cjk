#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

// The layout arena holds every word of the paragraph being laid out. As a flat vector it
// had to grow to tens of KB in one contiguous run, which a fragmented ESP32-C3 heap
// cannot supply (request=40957 maxAlloc=8692). This arena stores words in a chain of
// 4 KiB blocks instead: a word never straddles two blocks, and no single allocation is
// ever larger than one block.
class WordArena {
 public:
  // 2 KiB, not 4: on this device the largest free block sits around 3.1 KiB while several
  // KB are free in total, so a 4 KiB block request fails and every failure runs the
  // allocator's reclaim path (10k+ reclaims per session). 2 KiB fits that window.
  static constexpr size_t kBlockBytes = 2048;
  // 48 blocks cap the arena at 96 KiB, well above any section, and let view() resolve a
  // block in constant time instead of walking the chain for every word on the hot path.
  static constexpr size_t kMaxBlocks = 48;
  // One section may not exceed this much layout text. When the arena reaches the budget the
  // section has to end and the remaining markup becomes the next section; letting it grow to
  // the heap limit is what pushed free memory down to a few KB mid-page.
  static constexpr size_t kSectionBudgetBytes = 24 * 1024;
  static constexpr size_t kSectionBudgetBlocks = kSectionBudgetBytes / kBlockBytes;
  // Offset encoding: block index in the high 16 bits, byte offset inside the block in
  // the low 16. Blocks are 4 KiB, so the low half always fits.
  static constexpr uint32_t kBlockShift = 16;

  WordArena() = default;
  ~WordArena();
  WordArena(WordArena&& other) noexcept;
  WordArena& operator=(WordArena&& other) noexcept;
  WordArena(const WordArena&) = delete;
  WordArena& operator=(const WordArena&) = delete;

  // Appends `word` plus its NUL terminator and reports where it landed. Returns false
  // when the heap cannot supply another block; the arena keeps its previous contents.
  bool append(std::string_view word, uint32_t& outOffset);

  // True when `bytes` more characters plus a terminator can be appended right now: either
  // the current block still has room, or another block can be taken from the heap. Callers
  // use this to refuse a split before appending its first half.
  bool canAppend(size_t bytes) const;

  // Resolves a stored offset back to the bytes that were appended there.
  std::string_view view(uint32_t offset, size_t length) const;

  size_t totalBytes() const;     // logical bytes stored (words + terminators)
  size_t capacityBytes() const;  // bytes actually taken from the heap
  size_t blockCount() const;

  // True once the section budget is used up: callers must end the section, not keep going.
  bool isAtCapacity() const { return blockCount_ >= kSectionBudgetBlocks; }

  void clear();

 private:
  struct Block {
    Block* next = nullptr;
    uint8_t* data = nullptr;
    size_t used = 0;
  };

  bool addBlock();
  static uint32_t encode(size_t blockIndex, size_t within);

  Block* head_ = nullptr;
  Block* index_[kMaxBlocks] = {};
  Block* current_ = nullptr;
  size_t blockCount_ = 0;
  size_t totalBytes_ = 0;
};
