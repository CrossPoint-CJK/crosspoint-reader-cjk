// The word arena must never ask the heap for more than one 4 KiB block, must never let a
// word straddle two blocks, and must return byte-identical views to the flat vector it
// replaces (the layout result depends on exactly those bytes).
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include "WordArena.h"

namespace {

std::size_t g_maxRequest = 0;
int failures = 0;

void require(const bool condition, const char* message) {
  if (condition) return;
  std::printf("FAIL: %s\n", message);
  ++failures;
}

// A flat arena with the same append semantics, kept as the reference implementation.
struct FlatArena {
  std::vector<char> bytes;
  uint32_t append(const std::string_view word) {
    const uint32_t offset = static_cast<uint32_t>(bytes.size());
    bytes.insert(bytes.end(), word.begin(), word.end());
    bytes.push_back('\0');
    return offset;
  }
  std::string_view view(const uint32_t offset, const size_t length) const { return {bytes.data() + offset, length}; }
};

std::string makeWord(const size_t index, const size_t length) {
  std::string word;
  word.reserve(length);
  for (size_t i = 0; i < length; ++i) word.push_back(static_cast<char>('a' + (index + i) % 26));
  return word;
}

}  // namespace

void* operator new(const std::size_t size) {
  if (size > g_maxRequest) g_maxRequest = size;
  void* pointer = std::malloc(size ? size : 1);
  if (pointer == nullptr) std::abort();
  return pointer;
}
void* operator new[](const std::size_t size) { return operator new(size); }
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }

int main() {
  require(WordArena::kBlockBytes <= 4096, "the block size must stay at or below 4 KiB");

  std::vector<std::string> words;
  words.reserve(400);
  for (size_t i = 0; i < 400; ++i) words.push_back(makeWord(i, 1 + (i * 7) % 40));

  // Reference implementation first, outside the measurement window: vector growth is
  // allowed to exceed one block, the arena is not.
  FlatArena flat;
  std::vector<uint32_t> flatOffsets;
  flatOffsets.reserve(words.size());
  for (const auto& word : words) flatOffsets.push_back(flat.append(word));

  WordArena arena;
  std::vector<uint32_t> offsets;
  offsets.reserve(words.size());
  g_maxRequest = 0;
  for (const auto& word : words) {
    uint32_t offset = 0;
    require(arena.append(word, offset), "append must succeed");
    offsets.push_back(offset);
  }

  require(g_maxRequest <= WordArena::kBlockBytes, "no single request may exceed one block");
  require(arena.blockCount() > 1, "400 words must span several blocks");

  for (size_t i = 0; i < words.size(); ++i) {
    const std::string_view got = arena.view(offsets[i], words[i].size());
    const std::string_view want = flat.view(flatOffsets[i], words[i].size());
    require(got.size() == want.size(), "view length must match the flat arena");
    require(got == want, "view bytes must match the flat arena exactly");
  }

  // A word that would straddle the block end starts a fresh block instead of tearing.
  WordArena tight;
  uint32_t offset = 0;
  std::string filler(WordArena::kBlockBytes - 8, 'x');
  require(tight.append(filler, offset), "filler fits in one block");
  const std::string crossing = "0123456789abcdef";
  require(tight.append(crossing, offset), "crossing word must land in a new block");
  require(tight.blockCount() == 2, "a crossing word must open a second block");
  require(tight.view(offset, crossing.size()) == std::string_view(crossing), "crossing word must read back intact");

  // Logical and physical sizes are tracked separately.
  require(arena.totalBytes() > 0, "logical bytes must be counted");
  require(arena.capacityBytes() == arena.blockCount() * WordArena::kBlockBytes, "capacity is block-aligned");

  // eraseFront() rebuilds the arena and moves it into place. A move that drops the block
  // index makes every later view() return an empty string, and layout then dereferences a
  // null word pointer on device. Check both move paths resolve the original offsets.
  {
    WordArena source;
    std::vector<uint32_t> movedOffsets;
    for (const auto& word : words) {
      uint32_t moved = 0;
      require(source.append(word, moved), "append into the moved-from arena must succeed");
      movedOffsets.push_back(moved);
    }
    WordArena moved(std::move(source));
    for (size_t i = 0; i < words.size(); ++i) {
      require(moved.view(movedOffsets[i], words[i].size()) == std::string_view(words[i]),
              "a moved arena must still resolve its offsets");
    }

    WordArena assigned;
    assigned = std::move(moved);
    for (size_t i = 0; i < words.size(); ++i) {
      require(assigned.view(movedOffsets[i], words[i].size()) == std::string_view(words[i]),
              "a move-assigned arena must still resolve its offsets");
    }
    assigned.clear();
  }

  // Section budget: once the arena reaches it, appends are refused instead of growing.
  WordArena budgeted;
  uint32_t budgetOffset = 0;
  std::string fillerWord(WordArena::kBlockBytes - 8, 'z');
  size_t appended = 0;
  while (budgeted.append(fillerWord, budgetOffset)) {
    ++appended;
    require(appended <= WordArena::kSectionBudgetBlocks + 1, "arena must stop at the section budget");
  }
  require(budgeted.isAtCapacity(), "arena must report the section budget as reached");
  require(budgeted.blockCount() == WordArena::kSectionBudgetBlocks, "arena must not exceed the budget blocks");
  require(WordArena::kSectionBudgetBytes == 24 * 1024, "section budget must stay at 24 KiB");

  arena.clear();
  require(arena.blockCount() == 0 && arena.totalBytes() == 0, "clear must release every block");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("WORD_ARENA_OK\n");
  return 0;
}
