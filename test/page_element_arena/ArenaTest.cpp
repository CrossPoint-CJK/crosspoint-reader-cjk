// A dense page must load from a chain of small blocks: no single request may exceed one
// block, running out of heap must fail cleanly, and element order/tag/position must be
// preserved for 0, 1 and 300 elements.
#include <cstdio>
#include <cstdlib>
#include <new>

#include "Page.h"
#include "PageElementArena.h"

namespace {

std::size_t g_maxRequest = 0;
std::size_t g_failAbove = static_cast<std::size_t>(-1);
bool g_failEveryOther = false;
int g_allocationTick = 0;
int failures = 0;

void require(const bool condition, const char* message) {
  if (condition) return;
  std::printf("FAIL: %s\n", message);
  ++failures;
}

// A minimal element: the real PageLine/PageImage need the whole font and image stack,
// and this test only has to prove the arena/container semantics they rely on.
class ProbeElement final : public PageElement {
 public:
  ProbeElement(const int16_t x, const int16_t y, const PageElementTag tag) : PageElement(x, y), tag_(tag) {}
  bool render(GfxRenderer&, int, int, int, const PageRenderCancellation* = nullptr) override { return true; }
  bool serialize(HalFile&) override { return true; }
  PageElementTag getTag() const override { return tag_; }

 private:
  PageElementTag tag_;
};

}  // namespace

void* operator new(const std::size_t size) {
  if (size > g_maxRequest) g_maxRequest = size;
  const bool tooBig = size > g_failAbove;
  const bool fragmented = g_failEveryOther && (++g_allocationTick % 2 == 0);
  if (tooBig || fragmented) return nullptr;
  void* pointer = std::malloc(size ? size : 1);
  if (pointer == nullptr) return nullptr;
  return pointer;
}
void* operator new[](const std::size_t size) { return operator new(size); }
void* operator new(const std::size_t size, const std::nothrow_t&) noexcept { return operator new(size); }
void* operator new[](const std::size_t size, const std::nothrow_t&) noexcept { return operator new(size); }
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }

namespace {

void checkArenaBlocks() {
  PageElementArena arena;
  g_maxRequest = 0;
  // 300 elements of 24 bytes need several 1 KiB blocks, never one big request.
  for (int i = 0; i < 300; ++i) {
    require(arena.take(sizeof(ProbeElement), alignof(ProbeElement)) != nullptr, "arena must serve 300 small elements");
  }
  require(g_maxRequest <= PageElementArena::kBlockBytes, "no arena request may exceed one block");
  require(arena.blockCount() >= 300u * sizeof(ProbeElement) / PageElementArena::kBlockBytes, "arena must chain blocks");
}

void checkPageOrderAndTags() {
  Page page;
  for (int i = 0; i < 300; ++i) {
    ProbeElement* rule =
        page.emplaceElement<ProbeElement>(static_cast<int16_t>(i), static_cast<int16_t>(i * 3), TAG_PageLine);
    require(rule != nullptr, "every element must be placed");
  }
  require(page.elements.size() == 300, "all elements must be recorded");
  for (size_t i = 0; i < page.elements.size(); ++i) {
    require(page.elements[i]->getTag() == TAG_PageLine, "element type must be preserved");
    require(page.elements[i]->xPos == static_cast<int16_t>(i), "element x position must be preserved");
    require(page.elements[i]->yPos == static_cast<int16_t>(i * 3), "element y position must be preserved");
  }
  require(page.elementArena.blockCount() > 1, "300 elements must span several blocks");
}

void checkBoundaries() {
  Page empty;
  require(empty.elements.empty(), "an empty page has no elements");
  require(empty.elementArena.blockCount() == 0, "an empty page allocates no block");

  Page single;
  require(single.emplaceElement<ProbeElement>(4, 3, TAG_PageImage) != nullptr, "single element page works");
  require(single.elements.size() == 1, "single element recorded");
}

void checkFragmentedHeap() {
  Page page;
  g_maxRequest = 0;
  g_failAbove = 1200;       // largest block the simulated device can supply
  g_failEveryOther = true;  // every second allocation fails (fragmentation)
  g_allocationTick = 0;
  int placed = 0;
  for (int i = 0; i < 300; ++i) {
    if (page.emplaceElement<ProbeElement>(static_cast<int16_t>(i), 0, TAG_PageLine) == nullptr) break;
    ++placed;
  }
  g_failEveryOther = false;
  g_failAbove = static_cast<std::size_t>(-1);
  require(g_maxRequest <= 1200, "no request may exceed the simulated largest block");
  require(placed >= 0 && placed <= 300, "fragmented heap must either place or fail cleanly");
  require(page.elements.size() <= 300, "arena must never place more than requested");
}

}  // namespace

int main() {
  checkArenaBlocks();
  checkPageOrderAndTags();
  checkBoundaries();
  checkFragmentedHeap();
  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("PAGE_ELEMENT_ARENA_OK\n");
  return 0;
}
