#pragma once
#include <HalStorage.h>
#include <HeapInventory.h>
#include <Logging.h>

#include <algorithm>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "FootnoteEntry.h"
#include "PageElementArena.h"
#include "PageRenderCancellation.h"
#include "SmallChunkArray.h"
#include "blocks/ImageBlock.h"
#include "blocks/TextBlock.h"

enum PageElementTag : uint8_t {
  TAG_PageLine = 1,
  TAG_PageImage = 2,
  TAG_PageHorizontalRule = 3,
};

// represents something that has been added to a page
class PageElement {
 public:
  int16_t xPos;
  int16_t yPos;
  explicit PageElement(const int16_t xPos, const int16_t yPos) : xPos(xPos), yPos(yPos) {}
  virtual ~PageElement() = default;
  virtual bool render(GfxRenderer& renderer, int fontId, int xOffset, int yOffset,
                      const PageRenderCancellation* cancellation = nullptr) = 0;
  virtual bool serialize(HalFile& file) = 0;
  virtual bool collectCodepoints(std::vector<uint32_t>& out, size_t max,
                                 const PageRenderCancellation* cancellation = nullptr) const {
    (void)out;
    (void)max;
    return !cancellation || !cancellation->requested();
  }
  virtual bool collectCodepoints(uint32_t* out, size_t max, size_t& count,
                                 const PageRenderCancellation* cancellation = nullptr) const {
    (void)out;
    (void)max;
    (void)count;
    return !cancellation || !cancellation->requested();
  }
  virtual PageElementTag getTag() const = 0;  // Add type identification
  // Heap bytes this element and its payload hold, for the heap inventory.
  virtual size_t residentBytes() const { return sizeof(*this); }
};

// Element pointer array: 512 B blocks of 64 pointers. A std::vector's 2x growth request
// (128 B = 32 pointers) aborted at depth=2 where it cannot be reclaimed.
using PageElements = SmallChunkArray<PageElement*, 512>;

// a line from a block element
class PageLine final : public PageElement {
  // Build path owns the block through a unique_ptr; the deserialization path places the
  // TextBlock in the page arena instead, so no line costs a heap object plus a control
  // block (request=80 maxAlloc=76 aborted in _Sp_counted_ptr_inplace<TextBlock>).
  std::unique_ptr<TextBlock> ownedBlock;
  const TextBlock* block = nullptr;
  bool blockInArena = false;

 public:
  PageLine(std::unique_ptr<TextBlock> block, const int16_t xPos, const int16_t yPos)
      : PageElement(xPos, yPos), ownedBlock(std::move(block)), block(ownedBlock.get()) {}
  PageLine(const TextBlock* arenaBlock, const int16_t xPos, const int16_t yPos)
      : PageElement(xPos, yPos), block(arenaBlock), blockInArena(true) {}
  ~PageLine() override {
    if (blockInArena && block != nullptr) const_cast<TextBlock*>(block)->~TextBlock();
  }
  const TextBlock* getBlock() const { return block; }
  bool render(GfxRenderer& renderer, int fontId, int xOffset, int yOffset,
              const PageRenderCancellation* cancellation = nullptr) override;
  bool serialize(HalFile& file) override;
  bool collectCodepoints(std::vector<uint32_t>& out, size_t max,
                         const PageRenderCancellation* cancellation = nullptr) const override;
  bool collectCodepoints(uint32_t* out, size_t max, size_t& count,
                         const PageRenderCancellation* cancellation = nullptr) const override;
  PageElementTag getTag() const override { return TAG_PageLine; }
  size_t residentBytes() const override { return sizeof(*this) + (block ? block->residentBytes() : 0); }
  static bool deserialize(HalFile& file, PageElementArena& arena, PageElements& out);
};

// New PageImage class
class PageImage final : public PageElement {
  // Build path owns the block through a shared_ptr; the deserialization path places the
  // ImageBlock in the page arena instead, so loading an image page costs no per-image heap
  // object and no shared_ptr control block (request=128 maxAlloc=76 aborted there).
  std::shared_ptr<ImageBlock> ownedBlock;
  ImageBlock* block = nullptr;
  bool blockInArena = false;

 public:
  PageImage(std::shared_ptr<ImageBlock> block, const int16_t xPos, const int16_t yPos)
      : PageElement(xPos, yPos), ownedBlock(std::move(block)), block(ownedBlock.get()) {}
  PageImage(ImageBlock* arenaBlock, const int16_t xPos, const int16_t yPos)
      : PageElement(xPos, yPos), block(arenaBlock), blockInArena(true) {}
  ~PageImage() override {
    if (blockInArena && block != nullptr) const_cast<ImageBlock*>(block)->~ImageBlock();
  }
  bool render(GfxRenderer& renderer, int fontId, int xOffset, int yOffset,
              const PageRenderCancellation* cancellation = nullptr) override;
  void renderPlaceholder(GfxRenderer& renderer, int xOffset, int yOffset) const;
  bool serialize(HalFile& file) override;
  PageElementTag getTag() const override { return TAG_PageImage; }
  size_t residentBytes() const override { return sizeof(*this) + (block ? block->residentBytes() : 0); }
  static bool deserialize(HalFile& file, PageElementArena& arena, PageElements& out);
  ImageBlock* getBlock() { return block; }
  const ImageBlock* getBlock() const { return block; }
  ImageBlock& getImageBlock() { return *block; }
  const ImageBlock& getImageBlock() const { return *block; }
};

class PageHorizontalRule final : public PageElement {
  uint16_t width;
  uint8_t thickness;

 public:
  PageHorizontalRule(uint16_t width, uint8_t thickness, const int16_t xPos, const int16_t yPos)
      : PageElement(xPos, yPos), width(width), thickness(thickness) {}

  bool render(GfxRenderer& renderer, int fontId, int xOffset, int yOffset,
              const PageRenderCancellation* cancellation = nullptr) override;
  bool serialize(HalFile& file) override;
  PageElementTag getTag() const override { return TAG_PageHorizontalRule; }
  static bool deserialize(HalFile& file, PageElementArena& arena, PageElements& out);
};

class Page {
 public:
  PageElements elements;
  // 128 B entries: a vector's growth request (~2 KiB at 16 entries) is exactly what
  // the drained heap cannot serve, so the page keeps them in 512 B blocks.
  SmallChunkArray<FootnoteEntry, 512> footnotes;
  // Owns every element above; nothing here is individually freed.
  PageElementArena elementArena;
  // True once this page's resident bytes were reported to the heap inventory.
  bool pageBytesRegistered_ = false;

  // The page is counted here, not at the end of deserialization, so every page (including
  // one abandoned half-way through deserialization, and pages built by the parser) is
  // added and removed exactly once.
  Page() { HeapInventory::addPage(); }
  // The destructor is virtual, so calling it through PageElement* dispatches to the real
  // element type even though the storage belongs to the arena. Resident bytes must be read
  // while the elements are still alive, and only if they were ever registered.
  ~Page() {
    if (pageBytesRegistered_) {
      std::size_t resident = sizeof(Page);
      for (const PageElement* element : elements) resident += element->residentBytes();
      HeapInventory::removePageBytes(resident);
    }
    for (PageElement* element : elements) {
      element->~PageElement();
    }
    HeapInventory::removePage();
  }
  Page(const Page&) = delete;
  Page& operator=(const Page&) = delete;
  Page(Page&&) = delete;
  Page& operator=(Page&&) = delete;

  // Constructs one element inside the arena and records it. A null return means the
  // heap could not supply another block and the caller must fail cleanly.
  template <typename T, typename... Args>
  T* emplaceElement(Args&&... args) {
    void* memory = elementArena.take(sizeof(T), alignof(T));
    if (memory == nullptr) return nullptr;
    T* element = new (memory) T(std::forward<Args>(args)...);
    if (!elements.push_back(element)) {
      element->~T();  // the pointer block could not be taken: destroy the element, do not leak
      return nullptr;
    }
    return element;
  }
  static constexpr uint16_t MAX_FOOTNOTES_PER_PAGE = 16;

  void addFootnote(const char* number, const char* href) {
    if (footnotes.size() >= MAX_FOOTNOTES_PER_PAGE) return;  // Cap per-page footnotes
    FootnoteEntry entry;
    strncpy(entry.number, number, sizeof(entry.number) - 1);
    entry.number[sizeof(entry.number) - 1] = '\0';
    strncpy(entry.href, href, sizeof(entry.href) - 1);
    entry.href[sizeof(entry.href) - 1] = '\0';
    if (!footnotes.push_back(entry)) {
      // Dropping a footnote is the safe degradation: the page still renders.
      LOG_ERR("PGE", "Could not store footnote (heap); entry dropped");
    }
  }

  bool render(GfxRenderer& renderer, int fontId, int xOffset, int yOffset,
              const PageRenderCancellation* cancellation = nullptr) const;
  bool renderImages(GfxRenderer& renderer, int fontId, int xOffset, int yOffset,
                    const PageRenderCancellation* cancellation = nullptr) const;
  bool renderWithImagePlaceholders(GfxRenderer& renderer, int fontId, int xOffset, int yOffset,
                                   const PageRenderCancellation* cancellation = nullptr) const;
  bool collectCodepoints(std::vector<uint32_t>& out, size_t max,
                         const PageRenderCancellation* cancellation = nullptr) const;
  bool collectCodepoints(uint32_t* out, size_t max, size_t& count,
                         const PageRenderCancellation* cancellation = nullptr) const;
  bool serialize(HalFile& file) const;
  static std::unique_ptr<Page> deserialize(HalFile& file);

  // Check if page contains any images (used to force full refresh)
  bool hasImages() const {
    return std::any_of(elements.begin(), elements.end(),
                       [](const PageElement* el) { return el->getTag() == TAG_PageImage; });
  }

  bool hasImagesNeedingDecode() const {
    return std::any_of(elements.begin(), elements.end(), [](const PageElement* element) {
      return element->getTag() == TAG_PageImage &&
             static_cast<const PageImage&>(*element).getImageBlock().needsDecode();
    });
  }

  bool prepareImages(const PageRenderCancellation* cancellation = nullptr) {
    const auto preparationSucceeded = [cancellation](PageElement* element) {
      if (cancellation && cancellation->requested()) {
        return false;
      }
      return element->getTag() != TAG_PageImage ||
             static_cast<PageImage&>(*element).getImageBlock().prepareSource(cancellation);
    };
    return std::all_of(elements.begin(), elements.end(), preparationSucceeded) &&
           (!cancellation || !cancellation->requested());
  }

  // Get bounding box of all images on the page (union of image rects)
  // Returns false if no images. Coordinates are relative to page origin.
  bool getImageBoundingBox(int16_t& outX, int16_t& outY, int16_t& outW, int16_t& outH) const {
    bool found = false;
    int16_t minX = INT16_MAX, minY = INT16_MAX, maxX = INT16_MIN, maxY = INT16_MIN;
    for (const auto& el : elements) {
      if (el->getTag() == TAG_PageImage) {
        const auto& img = static_cast<const PageImage&>(*el);
        int16_t x = img.xPos;
        int16_t y = img.yPos;
        int16_t right = x + img.getImageBlock().getWidth();
        int16_t bottom = y + img.getImageBlock().getHeight();
        minX = std::min(minX, x);
        minY = std::min(minY, y);
        maxX = std::max(maxX, right);
        maxY = std::max(maxY, bottom);
        found = true;
      }
    }
    if (found) {
      outX = minX;
      outY = minY;
      outW = maxX - minX;
      outH = maxY - minY;
    }
    return found;
  }
};
