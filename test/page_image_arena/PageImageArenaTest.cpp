// Host test: PageImage::deserialize must place ImageBlock in the page arena, exactly like
// PageLine/TextBlock. A shared_ptr<ImageBlock> costs a control block (128 B on device) that
// a drained heap cannot serve, so the deserialize path must make no such allocation and must
// destroy an already-constructed ImageBlock when a later step fails.
//
// TextBlock/ImageBlock are stubbed; allocation counting and ASan leak checking cover the
// ownership rules that Page.cpp implements.
#include <GfxRenderer.h>
#include <HalStorage.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "HeapInventory.h"
#include "Page.h"
#include "Serialization.h"

static bool g_counting = false;
static size_t g_allocations = 0;
static size_t g_maxSingle = static_cast<size_t>(-1);  // simulated largest-free-block (nothrow path)
static size_t g_refuseSize = 0;                       // refuse exactly this nothrow allocation size
// Fixed-size log: recording into a std::vector here would recurse through operator new.
static size_t g_sizes[64];
static size_t g_sizeCount = 0;
static size_t g_imageConstructIn = 0;
static size_t g_legacyImageDeserialize = 0;
static size_t g_deserializeInto = 0;
static bool g_deserializeIntoOk = true;

void* operator new(const size_t size) {
  if (g_counting) {
    ++g_allocations;
    if (g_sizeCount < 64) g_sizes[g_sizeCount++] = size;
  }
  void* p = std::malloc(size ? size : 1);
  if (!p) std::abort();
  return p;
}
void* operator new[](const size_t size) { return operator new(size); }
void* operator new(const size_t size, const std::nothrow_t&) noexcept {
  if (g_counting) {
    ++g_allocations;
    if (g_sizeCount < 64) g_sizes[g_sizeCount++] = size;
  }
  if (size > g_maxSingle) return nullptr;
  return std::malloc(size ? size : 1);
}
void* operator new[](const size_t size, const std::nothrow_t&) noexcept {
  if (g_counting) {
    ++g_allocations;
    if (g_sizeCount < 64) g_sizes[g_sizeCount++] = size;
  }
  if (size > g_maxSingle) return nullptr;
  if (g_refuseSize != 0 && size == g_refuseSize) return nullptr;
  return std::malloc(size ? size : 1);
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

namespace {
int failures = 0;

void require(const bool condition, const char* message) {
  if (condition) return;
  std::printf("FAIL: %s\n", message);
  ++failures;
}
}  // namespace

void GfxRenderer::drawLine(int, int, int, int, int, bool) const {}

// --- TextBlock stubs (only PageLine's link surface) ---
size_t TextBlock::arenaSize(uint16_t, bool, uint16_t) { return 0; }
TextBlock* TextBlock::constructIn(void*) { return nullptr; }
bool TextBlock::deserializeInto(HalFile&, TextBlock&) { return false; }
bool TextBlock::render(const GfxRenderer&, int, int, int, const PageRenderCancellation*) const { return false; }
bool TextBlock::collectCodepoints(std::vector<uint32_t>&, size_t, const PageRenderCancellation*) const { return false; }
bool TextBlock::collectCodepoints(uint32_t*, size_t, size_t&, const PageRenderCancellation*) const { return false; }
bool TextBlock::serialize(HalFile&) const { return false; }
std::unique_ptr<TextBlock> TextBlock::deserialize(HalFile&) { return nullptr; }

// --- ImageBlock stubs: constructIn/deserializeInto are the arena path under test ---
ImageBlock* ImageBlock::constructIn(void* storage) {
  ++g_imageConstructIn;
  return new (storage) ImageBlock();
}

bool ImageBlock::deserializeInto(HalFile&, ImageBlock& block, PageElementArena&) {
  ++g_deserializeInto;
  if (!g_deserializeIntoOk) {
    // A real payload that only ~ImageBlock() can release: a missing destructor shows up as
    // an ASan leak. The cached path is inline, so fill the buffer instead of a std::string.
    std::memset(block.imagePath, 'x', 200);
    block.imagePath[200] = '\0';
    return false;
  }
  return true;
}

std::unique_ptr<ImageBlock> ImageBlock::deserialize(HalFile&) {
  ++g_legacyImageDeserialize;
  return nullptr;
}
bool ImageBlock::render(GfxRenderer&, int, int, const PageRenderCancellation*) { return false; }
void ImageBlock::renderPlaceholder(GfxRenderer&, int, int) const {}
bool ImageBlock::serialize(FsFile&) { return false; }
bool ImageBlock::needsDecode() const { return false; }
bool ImageBlock::prepareSource(const PageRenderCancellation*) { return false; }

namespace {

HalFile makePage(const std::vector<uint8_t>& tags) {
  HalFile file;
  const uint16_t count = static_cast<uint16_t>(tags.size());
  serialization::writePod(file, count);
  for (const uint8_t tag : tags) {
    serialization::writePod(file, tag);
    serialization::writePod(file, static_cast<int16_t>(10));
    serialization::writePod(file, static_cast<int16_t>(20));
    if (tag == TAG_PageHorizontalRule) {
      serialization::writePod(file, static_cast<uint16_t>(30));
      serialization::writePod(file, static_cast<uint8_t>(2));
    }
  }
  serialization::writePod(file, static_cast<uint16_t>(0));  // footnote count
  file.pos = 0;
  return file;
}

// A page with no elements and `footnotes` footnote records: the only block allocation on
// this path is the FootnoteEntry block (512 B), so refusing it exercises the checked resize.
HalFile makeEmptyPageWithFootnotes(const uint16_t footnotes) {
  HalFile file;
  serialization::writePod(file, static_cast<uint16_t>(0));  // element count
  serialization::writePod(file, footnotes);
  for (uint16_t i = 0; i < footnotes; ++i) {
    FootnoteEntry entry;
    entry.number[0] = '1';
    entry.href[0] = '#';
    file.write(entry.number, sizeof(entry.number));
    file.write(entry.href, sizeof(entry.href));
  }
  file.pos = 0;
  return file;
}

std::unique_ptr<Page> deserializeCounted(HalFile& file) {
  g_allocations = 0;
  g_sizeCount = 0;
  g_counting = true;
  auto page = Page::deserialize(file);
  g_counting = false;
  return page;
}

void checkImagePageMakesNoControlBlock() {
  g_deserializeIntoOk = true;
  g_imageConstructIn = 0;
  g_legacyImageDeserialize = 0;
  HalFile file = makePage({TAG_PageImage, TAG_PageImage});
  auto page = deserializeCounted(file);

  require(page != nullptr, "image page must deserialize");
  if (page == nullptr) return;
  require(page->elements.size() == 2, "both images must be recorded");
  require(g_imageConstructIn == 2, "ImageBlock must be constructed in the arena twice");
  require(g_legacyImageDeserialize == 0, "ImageBlock::deserialize must not be used on this path");

  // Page object + two arena allocations per block (Block + storage) + the element
  // pointer table and its first 512 B block.
  const size_t expected = 1 + 2 * page->elementArena.blockCount() + 2;
  std::printf("image page: allocations=%zu expected=%zu blocks=%zu\n", g_allocations, expected,
              page->elementArena.blockCount());
  require(g_allocations == expected, "deserialize must allocate only the Page and arena blocks");

  const auto* image = static_cast<const PageImage*>(page->elements[0]);
  require(image->getBlock() != nullptr, "arena image must expose its block pointer");
  require(image->getTag() == TAG_PageImage, "tag must stay PageImage");
}

void checkMixedPageMakesNoControlBlock() {
  g_deserializeIntoOk = true;
  g_imageConstructIn = 0;
  g_legacyImageDeserialize = 0;
  HalFile file = makePage({TAG_PageHorizontalRule, TAG_PageImage});
  auto page = deserializeCounted(file);

  require(page != nullptr, "mixed page must deserialize");
  if (page == nullptr) return;
  require(page->elements.size() == 2, "both elements must be recorded");
  require(page->elements[0]->getTag() == TAG_PageHorizontalRule, "rule tag must round-trip");
  require(g_imageConstructIn == 1, "the image element must use the arena constructor");

  const size_t expected = 1 + 2 * page->elementArena.blockCount() + 2;
  require(g_allocations == expected, "mixed page must allocate only the Page and arena blocks");
}

// Page::elements must stay in 512 B pointer blocks: 64 pointers per block, so a 1 KiB
// block would need a request the drained heap cannot serve. The alias check makes the
// reversal explicit (changing it to 1024 fails here).
void checkElementPointerBlocks() {
  require(PageElements::kElementsPerBlock * sizeof(PageElement*) == 512,
          "Page::elements must use 512 B pointer blocks");
  require(PageElements::kElementsPerBlock == 64, "a 512 B block holds 64 element pointers");

  PageHorizontalRule probe(10, 2, 0, 0);
  g_maxSingle = 512;
  PageElements small;
  const bool smallOk = small.push_back(&probe);
  g_maxSingle = 512;
  SmallChunkArray<PageElement*, 1024> large;
  const bool largeOk = large.push_back(&probe);
  g_maxSingle = static_cast<size_t>(-1);
  require(smallOk, "a 512 B element block must fit maxAlloc 512");
  require(!largeOk, "a 1 KiB element block must not fit maxAlloc 512");
}

// A page with more elements than one block holds must chain pointer blocks and keep order.
void checkManyElementsChainBlocks() {
  std::vector<uint8_t> tags(100, TAG_PageImage);
  g_deserializeIntoOk = true;
  HalFile file = makePage(tags);
  auto page = deserializeCounted(file);

  require(page != nullptr, "100-element page must deserialize");
  if (page == nullptr) return;
  require(page->elements.size() == 100, "every element must be recorded");
  require(page->elements.blockCount() == 2, "100 pointers must span two 512 B blocks");
  for (size_t i = 0; i < page->elements.size(); ++i) {
    require(page->elements[i]->getTag() == TAG_PageImage, "element order and tag must be preserved");
  }
}

// A refused footnote block must fail the page cleanly. The old unchecked resize left the
// array empty and the following loop wrote through a null block pointer (the device store
// fault in FatFile). The assert in SmallChunkArray::operator[] would also abort here.
void checkRefusedFootnoteBlockFailsCleanly() {
  HalFile file = makeEmptyPageWithFootnotes(2);
  g_refuseSize = 512;
  g_counting = true;
  auto page = Page::deserialize(file);
  g_counting = false;
  g_refuseSize = 0;

  require(page == nullptr, "a refused footnote block must fail the page");
  require(g_refuseSize == 0, "the refusal toggle must be cleared");
}

// Two live pages must be inventoried independently: each adds its own bytes and count, and
// destroying one leaves the other registered.
void checkTwoPagesCoexistInInventory() {
  const auto before = HeapInventory::snapshot();
  require(before.pages == 0 && before.pageBytes == 0, "the inventory must start empty for this check");

  g_deserializeIntoOk = true;
  HalFile fileA = makePage({TAG_PageImage});
  HalFile fileB = makePage({TAG_PageImage, TAG_PageImage});
  auto pageA = deserializeCounted(fileA);
  const auto snapA = HeapInventory::snapshot();
  auto pageB = deserializeCounted(fileB);
  require(pageA != nullptr && pageB != nullptr, "both pages must deserialize");
  if (!pageA || !pageB) return;

  const auto both = HeapInventory::snapshot();
  require(both.pages == 2, "two live pages must both be registered");
  const size_t residentA = snapA.pageBytes - before.pageBytes;
  const size_t residentB = both.pageBytes - snapA.pageBytes;
  require(residentA > sizeof(Page) && residentB > residentA, "the two pages must have different footprints");
  require(both.pageBytes == residentA + residentB, "the inventory must hold both pages' bytes");

  pageA.reset();
  const auto onlyB = HeapInventory::snapshot();
  require(onlyB.pages == 1, "destroying one page must leave the other registered");
  require(onlyB.pageBytes == residentB, "the survivor's bytes must be untouched");

  pageB.reset();
  const auto after = HeapInventory::snapshot();
  require(after.pages == 0 && after.pageBytes == 0, "destroying both pages must clear the inventory");
}

// A failed deserialization never registered bytes, so its destructor must not subtract any:
// a double-subtract would wrap size_t and show up as an absurd pageBytes value.
void checkFailedPageDoesNotDebitInventory() {
  g_deserializeIntoOk = false;
  HalFile file = makePage({TAG_PageImage});
  auto page = deserializeCounted(file);
  require(page == nullptr, "a bad ImageBlock must fail the page");
  const auto after = HeapInventory::snapshot();
  require(after.pages == 0, "a failed page must not leave a page count");
  require(after.pageBytes == 0, "a failed page must not debit bytes it never added");
  g_deserializeIntoOk = true;
}

void checkFailedImageDeserializeReleasesBlock() {
  g_deserializeIntoOk = false;
  g_imageConstructIn = 0;
  HalFile file = makePage({TAG_PageImage});
  auto page = deserializeCounted(file);

  require(page == nullptr, "a bad ImageBlock must fail the page");
  require(g_imageConstructIn == 1, "the arena block must have been constructed before failing");
  // The constructed ImageBlock owns a 200-byte string; ASan reports it as a leak unless
  // PageImage::deserialize calls ~ImageBlock() on the failure path.
  g_deserializeIntoOk = true;
}

}  // namespace

#ifdef PAGE_ARENA_UBSAN_NEGATIVE_CONTROL
// Negative control: ASan cannot see a virtual call on an object whose storage still lives in
// the arena, but UBSan's vptr check can. This must abort under -fsanitize=undefined.
void runUbsanNegativeControl() {
  alignas(PageImage) static uint8_t storage[sizeof(PageImage)];
  PageImage* element = new (storage) PageImage(nullptr, 0, 0);
  element->~PageImage();
  (void)element->residentBytes();  // virtual call through a vptr that no longer names a PageImage
  std::printf("FAIL: the post-destructor virtual call was not caught\n");
  ++failures;
}
#endif

int main() {
#ifdef PAGE_ARENA_UBSAN_NEGATIVE_CONTROL
  runUbsanNegativeControl();
  return 1;  // unreachable when UBSan traps
#endif
  checkImagePageMakesNoControlBlock();
  checkMixedPageMakesNoControlBlock();
  checkElementPointerBlocks();
  checkManyElementsChainBlocks();
  checkRefusedFootnoteBlockFailsCleanly();
  checkFailedImageDeserializeReleasesBlock();
  checkTwoPagesCoexistInInventory();
  checkFailedPageDoesNotDebitInventory();

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("PAGE_IMAGE_ARENA_OK\n");
  return 0;
}
