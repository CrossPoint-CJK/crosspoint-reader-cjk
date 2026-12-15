// The prewarm working arrays must never ask for a block larger than 512 B, must match the
// flat array byte for byte across block boundaries, and must fail cleanly when the heap
// cannot supply another block.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <vector>

#include "SmallChunkArray.h"

namespace {

std::size_t g_maxRequest = 0;
std::size_t g_budget = static_cast<std::size_t>(-1);
std::size_t g_maxSingle = static_cast<std::size_t>(-1);  // simulated largest-free-block
std::size_t g_used = 0;
int failures = 0;
// SmallChunkArray allocates its pointer table (8 slots) on first use; host pointer size.
constexpr std::size_t kTableBytes = 8 * sizeof(void*);

void require(const bool condition, const char* message) {
  if (condition) return;
  std::printf("FAIL: %s\n", message);
  ++failures;
}

struct Entry {
  std::uint32_t codepoint;
  std::int32_t index;
  std::uint16_t style;
};

}  // namespace

void* operator new(const std::size_t size) {
  if (size > g_maxRequest) g_maxRequest = size;
  if (size > g_maxSingle) return nullptr;
  if (g_used + size > g_budget) return nullptr;
  g_used += size;
  return std::malloc(size ? size : 1);
}
void* operator new[](const std::size_t size) { return operator new(size); }
void* operator new(const std::size_t size, const std::nothrow_t&) noexcept { return operator new(size); }
void* operator new[](const std::size_t size, const std::nothrow_t&) noexcept { return operator new(size); }
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }

namespace {

void checkMatchesFlat() {
  constexpr std::size_t kCount = 400;  // spans several 512 B blocks at 12 B per entry
  std::vector<Entry> flat(kCount);
  SmallChunkArray<Entry, 512> chunked;
  g_maxRequest = 0;
  require(chunked.resize(kCount), "chunked array must grow");
  require(g_maxRequest <= 512, "no chunk request may exceed 512 B");
  require(chunked.blockCount() > 1, "400 entries must span several blocks");

  for (std::size_t i = 0; i < kCount; ++i) {
    flat[i] = {static_cast<std::uint32_t>(0x4E00 + i), static_cast<std::int32_t>(i * 3),
               static_cast<std::uint16_t>(i % 4)};
    chunked[i] = flat[i];
  }
  for (std::size_t i = 0; i < kCount; ++i) {
    require(chunked[i].codepoint == flat[i].codepoint, "codepoint must match the flat array");
    require(chunked[i].index == flat[i].index, "index must match the flat array");
    require(chunked[i].style == flat[i].style, "style must match the flat array");
  }
  // Cross-block boundary: last entry of block 0 and first entry of block 1.
  const std::size_t perBlock = SmallChunkArray<Entry, 512>::kElementsPerBlock;
  require(chunked[perBlock - 1].index == flat[perBlock - 1].index, "block-boundary read must be exact");
  require(chunked[perBlock].index == flat[perBlock].index, "next-block read must be exact");
}

void checkSortMatchesVector() {
  constexpr std::size_t kCount = 300;
  std::vector<Entry> flat(kCount);
  SmallChunkArray<Entry, 512> chunked;
  require(chunked.resize(kCount), "chunked array must grow for sort");
  for (std::size_t i = 0; i < kCount; ++i) {
    // Deterministic but scrambled so the sort has real work and crosses block borders.
    const std::uint32_t key = static_cast<std::uint32_t>((i * 97 + 13) % 211);
    flat[i] = {key, static_cast<std::int32_t>(i), static_cast<std::uint16_t>(i % 3)};
    chunked[i] = flat[i];
  }
  const auto less = [](const Entry& a, const Entry& b) { return a.codepoint < b.codepoint; };
  std::sort(flat.begin(), flat.end(), less);
  std::sort(chunked.begin(), chunked.end(), less);
  for (std::size_t i = 0; i < kCount; ++i) {
    require(chunked[i].codepoint == flat[i].codepoint, "sorted codepoint must match the vector");
    require(chunked[i].index == flat[i].index, "sorted index must match the vector");
    require(chunked[i].style == flat[i].style, "sorted style must match the vector");
  }
  require(chunked.end() - chunked.begin() == static_cast<std::ptrdiff_t>(kCount), "iterator distance must match size");
  require(&*chunked.begin() == &chunked[0], "begin must point at element 0");
}

void checkCleanFailure() {
  SmallChunkArray<Entry, 512> chunked;
  g_used = 0;
  g_budget = SmallChunkArray<Entry, 512>::kElementsPerBlock * sizeof(Entry) + kTableBytes;  // one block + table
  require(chunked.resize(10), "one block must be obtainable");
  const bool grew = chunked.resize(400);
  g_budget = static_cast<std::size_t>(-1);
  require(!grew, "growth must fail cleanly when no further block is available");
  require(chunked.blockCount() == 1, "a failed growth must keep the blocks already taken");
}

void checkBlockBound() {
  require(SmallChunkArray<Entry, 512>::kElementsPerBlock * sizeof(Entry) <= 512, "block size must stay within 512 B");
  // Reversal guard: a 4 KiB block would need 4096 B at once, which a 1024 B budget refuses.
  SmallChunkArray<Entry, 4096> large;
  g_used = 0;
  g_budget = 1024;
  const bool largeFits = large.resize(1);
  g_budget = static_cast<std::size_t>(-1);
  require(!largeFits, "a 4 KiB block must not fit a 1024 B budget");
  SmallChunkArray<Entry, 512> small;
  g_used = 0;
  g_budget = 1024;
  const bool smallFits = small.resize(SmallChunkArray<Entry, 512>::kElementsPerBlock);
  g_budget = static_cast<std::size_t>(-1);
  require(smallFits, "a 512 B block must fit a 1024 B budget");
}

// insert() shifts the tail across block boundaries; the flat vector is the model.
void checkInsertShifts() {
  constexpr std::size_t kCount = 600;
  SmallChunkArray<std::uint16_t, 512> widths;
  std::vector<std::uint16_t> model;
  require(widths.resize(kCount), "600 widths must span three blocks");
  for (std::size_t i = 0; i < kCount; ++i) {
    widths[i] = static_cast<std::uint16_t>(i * 3 + 1);
    model.push_back(static_cast<std::uint16_t>(i * 3 + 1));
  }
  const std::size_t positions[] = {0, 300, kCount, 256};
  for (const std::size_t at : positions) {
    require(widths.insert(at, 7777), "insert must succeed while the budget allows a block");
    model.insert(model.begin() + static_cast<std::ptrdiff_t>(at), 7777);
    require(widths.size() == model.size(), "insert must grow the size by one");
    for (std::size_t i = 0; i < model.size(); ++i) {
      if (widths[i] != model[i]) {
        require(false, "insert must shift the tail exactly like std::vector::insert");
        return;
      }
    }
  }
  require(widths.canAppendOne() || widths.size() % SmallChunkArray<std::uint16_t, 512>::kElementsPerBlock == 0,
          "canAppendOne must match the free slots in the last block");
}

void checkCanAppendOneAndRefusal() {
  SmallChunkArray<std::uint16_t, 512> widths;
  constexpr std::size_t kPerBlock = SmallChunkArray<std::uint16_t, 512>::kElementsPerBlock;
  require(!widths.canAppendOne(), "an empty array holds no block yet");
  require(widths.resize(1), "first block must be obtainable");
  require(widths.canAppendOne(), "one element in a block leaves room");
  require(widths.resize(kPerBlock), "filling the block must succeed");
  require(!widths.canAppendOne(), "a full block reports no room");

  const std::size_t usedBefore = g_used;
  g_budget = usedBefore + kPerBlock * sizeof(std::uint16_t) - 1;  // one byte short of a second block
  require(!widths.insert(kPerBlock, 5), "insert needing a second block must fail on the budget");
  require(widths.size() == kPerBlock, "a refused insert must leave the size unchanged");
  require(widths[0] == 0 && widths[kPerBlock - 1] == 0, "a refused insert must leave the elements unchanged");
  g_budget = usedBefore + kPerBlock * sizeof(std::uint16_t);  // exactly one more block
  require(widths.insert(kPerBlock, 5), "the same insert succeeds once a block is available");
  g_budget = static_cast<std::size_t>(-1);
  require(widths.size() == kPerBlock + 1 && widths[kPerBlock] == 5, "the appended width lands at the end");
}

void checkWidthBlockBudget() {
  // The word-width array uses 512 B blocks: a largest-free-block of 512 B must be enough
  // for the first block (and its pointer table). A 1 KiB block size would need twice that
  // and fail here.
  g_used = 0;
  g_maxSingle = 512;
  SmallChunkArray<std::uint16_t, 512> widths512;
  const bool fits512 = widths512.resize(1);
  g_maxSingle = 512;
  SmallChunkArray<std::uint16_t, 1024> widths1024;
  const bool fits1024 = widths1024.resize(1);
  g_maxSingle = static_cast<std::size_t>(-1);
  g_used = 0;
  require(fits512, "a 512 B width block must fit a 512 B largest-free-block budget");
  require(!fits1024, "a 1 KiB block must not fit a 512 B budget");
  require(SmallChunkArray<std::uint16_t, 512>::kElementsPerBlock == 256, "a 512 B block holds 256 widths");
}

// The array object itself must stay small: ParsedText holds a dozen of them and an inline
// 64-pointer block table made sizeof(ParsedText) alone a >512 B allocation.
void checkObjectSizeAndSwap() {
  require(sizeof(SmallChunkArray<std::uint16_t, 512>) <= 32, "SmallChunkArray object must stay tiny");
  SmallChunkArray<std::uint16_t, 512> a;
  SmallChunkArray<std::uint16_t, 512> b;
  require(a.push_back(11) && a.push_back(22), "a must hold two values");
  require(b.push_back(33), "b must hold one value");
  const std::size_t usedBefore = g_used;
  a.swap(b);
  require(g_used == usedBefore, "swap must not allocate or free");
  require(a.size() == 1 && a[0] == 33, "swap must move b's elements into a");
  require(b.size() == 2 && b[0] == 11 && b[1] == 22, "swap must move a's elements into b");
}

// push_back / reserve / clear / capacity and eraseFront (the token-array operations) must
// match a flat vector across block boundaries, not just inside the first block.
void checkPushBackEraseFrontModel() {
  SmallChunkArray<std::uint16_t, 512> chunked;
  std::vector<std::uint16_t> model;
  constexpr std::size_t kCount = 700;  // nearly three blocks of 256 widths
  for (std::size_t i = 0; i < kCount; ++i) {
    const std::uint16_t value = static_cast<std::uint16_t>((i * 37 + 5) & 0xFFFF);
    require(chunked.push_back(value), "push_back must succeed while the heap allows blocks");
    model.push_back(value);
  }
  require(chunked.size() == model.size(), "push_back must grow the size by one");
  require(chunked.blockCount() == 3, "700 widths must span three 512 B blocks");
  for (std::size_t i = 0; i < model.size(); ++i) {
    if (chunked[i] != model[i]) {
      require(false, "push_back must land each value like std::vector::push_back");
      return;
    }
  }
  require(chunked.capacity() == chunked.blockCount() * SmallChunkArray<std::uint16_t, 512>::kElementsPerBlock,
          "capacity must be the slots of the blocks already taken");

  // reserve() takes blocks without changing size or existing elements.
  const std::size_t sizeBefore = chunked.size();
  require(chunked.reserve(900), "reserve must take further blocks while the heap allows");
  require(chunked.size() == sizeBefore, "reserve must not change the size");
  for (std::size_t i = 0; i < model.size(); ++i) {
    require(chunked[i] == model[i], "reserve must keep the elements unchanged");
  }

  // eraseFront across a block boundary, then several more shapes.
  for (const std::size_t count : {std::size_t{1}, std::size_t{255}, std::size_t{129}, std::size_t{7}}) {
    chunked.eraseFront(count);
    model.erase(model.begin(), model.begin() + static_cast<std::ptrdiff_t>(count));
    require(chunked.size() == model.size(), "eraseFront must drop exactly count elements");
    for (std::size_t i = 0; i < model.size(); ++i) {
      if (chunked[i] != model[i]) {
        require(false, "eraseFront must shift the tail like std::vector::erase");
        return;
      }
    }
  }
  // eraseFront(>= size) empties the array; clear() does the same but is explicit.
  chunked.eraseFront(chunked.size() + 10);
  require(chunked.empty() && chunked.size() == 0, "eraseFront past the end must empty the array");
  require(chunked.push_back(4242) && chunked[0] == 4242, "push_back must work again after emptying");
  chunked.clear();
  require(chunked.empty(), "clear must drop every element");
  require(chunked.blockCount() > 0, "clear must keep the blocks it already took");
  require(chunked.push_back(11) && chunked[0] == 11, "push_back after clear must reuse the blocks");
}

// The six token arrays live in 512 B blocks. A 1 KiB block size would need 1024 B at once,
// which a 512 B largest-free-block budget refuses - that reversal is the point of the test.
void checkTokenBlockBudgets() {
  require(SmallChunkArray<std::uint32_t, 512>::kElementsPerBlock * sizeof(std::uint32_t) <= 512,
          "token offset block must stay within 512 B");
  require(SmallChunkArray<std::uint16_t, 512>::kElementsPerBlock * sizeof(std::uint16_t) <= 512,
          "token length block must stay within 512 B");
  require(SmallChunkArray<std::uint8_t, 512>::kElementsPerBlock * sizeof(std::uint8_t) <= 512,
          "token flag/style block must stay within 512 B");
  require(SmallChunkArray<std::uint32_t, 512>::kElementsPerBlock == 128, "a 512 B block holds 128 offsets");
  require(SmallChunkArray<std::uint8_t, 512>::kElementsPerBlock == 512, "a 512 B block holds 512 flags");

  // maxAlloc = 512 B: no single allocation may exceed 512 B.
  g_used = 0;
  g_maxSingle = 512;
  SmallChunkArray<std::uint32_t, 512> offsets512;
  const bool fits512 = offsets512.push_back(7);
  g_maxSingle = 512;
  SmallChunkArray<std::uint32_t, 1024> offsets1024;
  const bool fits1024 = offsets1024.push_back(7);
  g_maxSingle = static_cast<std::size_t>(-1);
  g_used = 0;
  require(fits512, "a 512 B token block must succeed with maxAlloc 512");
  require(!fits1024, "a 1 KiB token block must fail with maxAlloc 512");
  require(offsets512[0] == 7, "the admitted offset must be stored");

  // A full block chain: 600 flags cross one 512 B block boundary with exact reads.
  SmallChunkArray<std::uint8_t, 512> flags;
  for (std::size_t i = 0; i < 600; ++i) {
    const std::uint8_t value = static_cast<std::uint8_t>(i & 1);
    require(flags.push_back(value), "flag push_back must succeed across blocks");
  }
  for (std::size_t i = 0; i < 600; ++i) {
    if (flags[i] != static_cast<std::uint8_t>(i & 1)) {
      require(false, "flag reads must cross the block boundary exactly");
      return;
    }
  }
  flags.eraseFront(512);
  require(flags.size() == 88 && flags[0] == 0 && flags[87] == 1, "eraseFront must shift flags across a block");

  // Offsets hold 128 per block: 300 cross two boundaries, then eraseFront shifts them down.
  SmallChunkArray<std::uint32_t, 512> offsets;
  std::vector<std::uint32_t> offsetModel;
  for (std::size_t i = 0; i < 300; ++i) {
    const std::uint32_t value = static_cast<std::uint32_t>(i * 4099u + 17u);
    require(offsets.push_back(value), "offset push_back must succeed across blocks");
    offsetModel.push_back(value);
  }
  require(offsets.blockCount() == 3, "300 offsets must span three 512 B blocks");
  offsets.eraseFront(130);
  offsetModel.erase(offsetModel.begin(), offsetModel.begin() + 130);
  require(offsets.size() == offsetModel.size(), "offset eraseFront must drop count elements");
  for (std::size_t i = 0; i < offsetModel.size(); ++i) {
    if (offsets[i] != offsetModel[i]) {
      require(false, "offset reads after eraseFront must match the flat model");
      return;
    }
  }
}

}  // namespace

int main() {
  checkMatchesFlat();
  checkSortMatchesVector();
  checkCleanFailure();
  checkBlockBound();
  checkInsertShifts();
  checkCanAppendOneAndRefusal();
  checkWidthBlockBudget();
  checkPushBackEraseFrontModel();
  checkTokenBlockBudgets();
  checkObjectSizeAndSwap();
  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("SMALL_CHUNK_ARRAY_OK\n");
  return 0;
}
