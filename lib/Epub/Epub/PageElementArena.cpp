#include "PageElementArena.h"

#include <HeapInventory.h>

#include <new>

namespace {

std::size_t alignUp(const std::size_t value, const std::size_t alignment) {
  return alignment == 0 ? value : (value + alignment - 1) / alignment * alignment;
}

}  // namespace

PageElementArena::~PageElementArena() {
  Block* block = head_;
  while (block != nullptr) {
    Block* next = block->next;
    delete[] block->storage;
    delete block;
    HeapInventory::removeArenaBlock();
    block = next;
  }
}

bool PageElementArena::addBlock() {
  auto* block = new (std::nothrow) Block();
  if (block == nullptr) return false;
  block->storage = new (std::nothrow) uint8_t[kBlockBytes];
  if (block->storage == nullptr) {
    delete block;
    return false;
  }
  block->used = 0;
  ++blockCount_;
  HeapInventory::addArenaBlock();
  if (head_ == nullptr) {
    head_ = block;
  } else {
    current_->next = block;
  }
  current_ = block;
  return true;
}

void* PageElementArena::take(const std::size_t bytes, const std::size_t alignment) {
  if (bytes > kBlockBytes) return nullptr;  // never ask the heap for a large block
  if (current_ == nullptr) {
    if (!addBlock()) return nullptr;
  }
  std::size_t aligned = alignUp(current_->used, alignment);
  if (aligned > kBlockBytes || bytes > kBlockBytes - aligned) {
    if (!addBlock()) return nullptr;  // every block can fail cleanly
    aligned = 0;
  }
  current_->used = aligned + bytes;
  return current_->storage + aligned;
}
