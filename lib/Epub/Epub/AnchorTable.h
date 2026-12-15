#pragma once

#include <cstdint>
#include <string_view>

#include "SmallChunkArray.h"
#include "WordArena.h"

// Anchor names used to be one std::string each inside a vector, so a chapter with a few
// hundred anchors cost a few hundred heap allocations that stayed resident for the whole
// build. Here the names live in a block-chained text arena and only a small offset table
// grows, which keeps every request at or below one block.
class AnchorTable {
 public:
  bool add(std::string_view name, uint16_t page) {
    if (name.empty()) return false;
    uint32_t offset = 0;
    if (!text_.append(name, offset)) return false;
    Entry entry{offset, static_cast<uint16_t>(name.size()), page};
    if (!entries_.push_back(entry)) return false;
    return true;
  }

  std::size_t size() const { return entries_.size(); }
  bool empty() const { return entries_.empty(); }
  std::string_view name(const std::size_t index) const {
    return text_.view(entries_[index].offset, entries_[index].length);
  }
  uint16_t page(const std::size_t index) const { return entries_[index].page; }

  void clear() {
    entries_.clear();
    text_.clear();
  }

 private:
  struct Entry {
    uint32_t offset;
    uint16_t length;
    uint16_t page;
  };

  WordArena text_;
  SmallChunkArray<Entry, 512> entries_;
};
