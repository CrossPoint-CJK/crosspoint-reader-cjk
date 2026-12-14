#include "WordArena.h"

#include <HeapInventory.h>
#include <esp_heap_caps.h>

#include <new>

WordArena::~WordArena() {
  Block* block = head_;
  while (block != nullptr) {
    Block* next = block->next;
    delete[] block->data;
    delete block;
    block = next;
    HeapInventory::removeParsedTextBytes(kBlockBytes);
  }
}

WordArena::WordArena(WordArena&& other) noexcept
    : head_(other.head_), current_(other.current_), blockCount_(other.blockCount_), totalBytes_(other.totalBytes_) {
  other.head_ = nullptr;
  other.current_ = nullptr;
  other.blockCount_ = 0;
  other.totalBytes_ = 0;
}

WordArena& WordArena::operator=(WordArena&& other) noexcept {
  if (this == &other) return *this;
  clear();
  head_ = other.head_;
  current_ = other.current_;
  blockCount_ = other.blockCount_;
  totalBytes_ = other.totalBytes_;
  other.head_ = nullptr;
  other.current_ = nullptr;
  other.blockCount_ = 0;
  other.totalBytes_ = 0;
  return *this;
}

bool WordArena::addBlock() {
  auto* block = new (std::nothrow) Block();
  if (block == nullptr) return false;
  block->data = new (std::nothrow) uint8_t[kBlockBytes];
  if (block->data == nullptr) {
    delete block;
    return false;
  }
  if (blockCount_ >= kMaxBlocks) {
    delete[] block->data;
    delete block;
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
    delete[] block->data;
    delete block;
    block = next;
    HeapInventory::removeParsedTextBytes(kBlockBytes);
  }
  for (auto*& slot : index_) slot = nullptr;
  head_ = nullptr;
  current_ = nullptr;
  blockCount_ = 0;
  totalBytes_ = 0;
}
