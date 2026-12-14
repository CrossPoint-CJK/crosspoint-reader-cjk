#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

// A dense CJK page is one element per rendered line, so loading it used to cost hundreds
// of small allocations (object plus shared_ptr control block each). On the ESP32-C3 that
// fragments the heap until the largest free block is a few bytes and the next allocation
// aborts a -fno-exceptions build. This arena serves those elements from a chain of fixed
// 1 KiB blocks: no request is ever larger than one block, and running out of heap is a
// null return the caller can handle.
class PageElementArena {
 public:
  static constexpr std::size_t kBlockBytes = 1024;

  PageElementArena() = default;
  ~PageElementArena();
  PageElementArena(const PageElementArena&) = delete;
  PageElementArena& operator=(const PageElementArena&) = delete;

  // Returns aligned storage, or null when the heap cannot supply another block.
  void* take(std::size_t bytes, std::size_t alignment);

  std::size_t blockCount() const { return blockCount_; }

 private:
  struct Block {
    Block* next = nullptr;
    uint8_t* storage = nullptr;
    std::size_t used = 0;
  };

  bool addBlock();

  Block* current_ = nullptr;
  Block* head_ = nullptr;
  std::size_t blockCount_ = 0;
};
