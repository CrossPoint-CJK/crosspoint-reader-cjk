#include "WordArena.h"

#include <HeapInventory.h>
#include <esp_heap_caps.h>

#include <new>

WordArena::~WordArena() {
  Block* block = head_;
  while (block != nullptr) {
    Block* next = block->next;
    heap_caps_free(block->data);
    heap_caps_free(block);
    block = next;
    HeapInventory::removeParsedTextBytes(kBlockBytes);
  }
}

WordArena::WordArena(WordArena&& other) noexcept
    : head_(other.head_), current_(other.current_), blockCount_(other.blockCount_), totalBytes_(other.totalBytes_) {
  // The block index is what view() resolves offsets through; a move that left it behind
  // turned every later lookup into a null pointer, which the layout code dereferenced.
  for (size_t i = 0; i < kMaxBlocks; ++i) index_[i] = other.index_[i];
  other.head_ = nullptr;
  other.current_ = nullptr;
  other.blockCount_ = 0;
  other.totalBytes_ = 0;
  for (auto*& slot : other.index_) slot = nullptr;
}

WordArena& WordArena::operator=(WordArena&& other) noexcept {
  if (this == &other) return *this;
  clear();
  head_ = other.head_;
  current_ = other.current_;
  blockCount_ = other.blockCount_;
  totalBytes_ = other.totalBytes_;
  for (size_t i = 0; i < kMaxBlocks; ++i) index_[i] = other.index_[i];
  other.head_ = nullptr;
  other.current_ = nullptr;
  other.blockCount_ = 0;
  other.totalBytes_ = 0;
  for (auto*& slot : other.index_) slot = nullptr;
  return *this;
}

bool WordArena::addBlock() {
  // Raw heap calls on purpose: an arena block is not a C++ object, and routing it through
  // operator new would run the global allocator's reclaim path on every failure.
  auto* block = static_cast<Block*>(heap_caps_malloc(sizeof(Block), MALLOC_CAP_8BIT));
  if (block == nullptr) return false;
  block->next = nullptr;
  block->data = static_cast<uint8_t*>(heap_caps_malloc(kBlockBytes, MALLOC_CAP_8BIT));
  if (block->data == nullptr) {
    heap_caps_free(block);
    return false;
  }
  block->used = 0;
  if (blockCount_ >= kMaxBlocks) {
    heap_caps_free(block->data);
    heap_caps_free(block);
    return false;
  }
  index_[blockCount_] = block;
  ++blockCount_;
  HeapInventory::addParsedTextBytes(kBlockBytes);
  if (head_ == nullptr) {
    head_ = block;
  } else {
    current_->next = block;
  }
  current_ = block;
  return true;
}

uint32_t WordArena::encode(const size_t blockIndex, const size_t within) {
  return (static_cast<uint32_t>(blockIndex) << kBlockShift) | static_cast<uint32_t>(within & 0xFFFFu);
}

bool WordArena::append(const std::string_view word, uint32_t& outOffset) {
  const size_t needed = word.size() + 1;   // word plus its NUL
  if (needed > kBlockBytes) return false;  // never ask for more than one block
  if (current_ == nullptr || current_->used + needed > kBlockBytes) {
    // A word never straddles blocks: the tail of this block is simply unused.
    if (!addBlock()) return false;
  }
  const size_t blockIndex = blockCount_ - 1;
  const size_t within = current_->used;
  for (size_t i = 0; i < word.size(); ++i) current_->data[within + i] = static_cast<uint8_t>(word[i]);
  current_->data[within + word.size()] = '\0';
  current_->used += needed;
  totalBytes_ += needed;
  outOffset = encode(blockIndex, within);
  return true;
}

bool WordArena::canAppend(const size_t bytes) const {
  const size_t needed = bytes + 1;  // characters plus the NUL
  if (needed > kBlockBytes) return false;
  if (current_ != nullptr && current_->used + needed <= kBlockBytes) return true;
  if (blockCount_ >= kMaxBlocks) return false;
  // A new block costs one Block header plus its bytes; ask the heap before promising it.
  return heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= kBlockBytes + 64;
}

bool WordArena::reserve(const size_t bytes) {
  const size_t needed = bytes + 1;  // characters plus the NUL
  if (needed > kBlockBytes) return false;
  if (current_ != nullptr && current_->used + needed <= kBlockBytes) return true;
  if (blockCount_ >= kMaxBlocks) return false;
  return addBlock();
}

std::string_view WordArena::view(const uint32_t offset, const size_t length) const {
  const size_t blockIndex = offset >> kBlockShift;
  const size_t within = offset & 0xFFFFu;
  if (blockIndex >= blockCount_) return {};
  const Block* block = index_[blockIndex];
  if (block == nullptr || within > block->used || length > block->used - within) return {};
  return {reinterpret_cast<const char*>(block->data + within), length};
}

size_t WordArena::totalBytes() const { return totalBytes_; }

size_t WordArena::capacityBytes() const { return blockCount_ * kBlockBytes; }

size_t WordArena::blockCount() const { return blockCount_; }

void WordArena::clear() {
  Block* block = head_;
  while (block != nullptr) {
    Block* next = block->next;
    heap_caps_free(block->data);
    heap_caps_free(block);
    block = next;
    HeapInventory::removeParsedTextBytes(kBlockBytes);
  }
  for (auto*& slot : index_) slot = nullptr;
  head_ = nullptr;
  current_ = nullptr;
  blockCount_ = 0;
  totalBytes_ = 0;
}
