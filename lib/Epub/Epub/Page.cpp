#include "Page.h"

#include <GfxRenderer.h>
#include <Logging.h>
#include <Serialization.h>

#include <new>

namespace {

template <typename Predicate>
bool renderFilteredPageElements(const PageElements& elements, GfxRenderer& renderer, const int fontId,
                                const int xOffset, const int yOffset, const PageRenderCancellation* const cancellation,
                                Predicate&& predicate) {
  for (PageElement* const element : elements) {
    if (cancellation && cancellation->requested()) {
      return false;
    }
    if (predicate(*element) && !element->render(renderer, fontId, xOffset, yOffset, cancellation)) {
      return false;
    }
  }
  return !cancellation || !cancellation->requested();
}

}  // namespace

bool PageLine::render(GfxRenderer& renderer, const int fontId, const int xOffset, const int yOffset,
                      const PageRenderCancellation* const cancellation) {
  return block->render(renderer, fontId, xPos + xOffset, yPos + yOffset, cancellation);
}

bool PageLine::collectCodepoints(std::vector<uint32_t>& out, const size_t max,
                                 const PageRenderCancellation* const cancellation) const {
  return !block || block->collectCodepoints(out, max, cancellation);
}

bool PageLine::collectCodepoints(uint32_t* out, const size_t max, size_t& count,
                                 const PageRenderCancellation* const cancellation) const {
  return !block || block->collectCodepoints(out, max, count, cancellation);
}

bool PageLine::serialize(HalFile& file) {
  serialization::writePod(file, xPos);
  serialization::writePod(file, yPos);

  // serialize TextBlock pointed to by PageLine
  return block->serialize(file);
}

bool PageLine::deserialize(HalFile& file, PageElementArena& arena, PageElements& out) {
  int16_t xPos;
  int16_t yPos;
  serialization::readPod(file, xPos);
  serialization::readPod(file, yPos);

  // The TextBlock object lives in the page arena: one arena block instead of a heap
  // allocation plus a shared_ptr control block per line, which is what failed at
  // request=128 maxAlloc=84 on a dense page.
  void* blockMemory = arena.take(sizeof(TextBlock), alignof(TextBlock));
  if (blockMemory == nullptr) {
    LOG_ERR("PGE", "Deserialization failed: could not allocate TextBlock");
    return false;
  }
  TextBlock* tb = TextBlock::constructIn(blockMemory);
  if (!TextBlock::deserializeInto(file, *tb)) {
    tb->~TextBlock();
    LOG_ERR("PGE", "Deserialization failed: bad TextBlock");
    return false;
  }

  void* memory = arena.take(sizeof(PageLine), alignof(PageLine));
  if (memory == nullptr) {
    tb->~TextBlock();
    LOG_ERR("PGE", "Deserialization failed: could not allocate PageLine");
    return false;
  }
  out.push_back(new (memory) PageLine(tb, xPos, yPos));
  return true;
}

bool PageImage::render(GfxRenderer& renderer, const int fontId, const int xOffset, const int yOffset,
                       const PageRenderCancellation* const cancellation) {
  // Images don't use fontId or text rendering
  if (cancellation && cancellation->requested()) {
    return false;
  }
  return block->render(renderer, xPos + xOffset, yPos + yOffset, cancellation);
}

void PageImage::renderPlaceholder(GfxRenderer& renderer, const int xOffset, const int yOffset) const {
  block->renderPlaceholder(renderer, xPos + xOffset, yPos + yOffset);
}

bool PageImage::serialize(HalFile& file) {
  serialization::writePod(file, xPos);
  serialization::writePod(file, yPos);

  // serialize ImageBlock
  return block->serialize(file);
}

bool PageImage::deserialize(HalFile& file, PageElementArena& arena, PageElements& out) {
  int16_t xPos;
  int16_t yPos;
  serialization::readPod(file, xPos);
  serialization::readPod(file, yPos);

  // The ImageBlock object lives in the page arena, like TextBlock in PageLine::deserialize:
  // one arena block instead of a heap object plus a shared_ptr control block.
  void* blockMemory = arena.take(sizeof(ImageBlock), alignof(ImageBlock));
  if (blockMemory == nullptr) {
    LOG_ERR("PGE", "Deserialization failed: could not allocate ImageBlock");
    return false;
  }
  ImageBlock* ib = ImageBlock::constructIn(blockMemory);
  if (!ImageBlock::deserializeInto(file, *ib, arena)) {
    ib->~ImageBlock();
    LOG_ERR("PGE", "Deserialization failed: bad ImageBlock");
    return false;
  }

  void* memory = arena.take(sizeof(PageImage), alignof(PageImage));
  if (memory == nullptr) {
    ib->~ImageBlock();
    LOG_ERR("PGE", "Deserialization failed: could not allocate PageImage");
    return false;
  }
  out.push_back(new (memory) PageImage(ib, xPos, yPos));
  return true;
}

bool PageHorizontalRule::render(GfxRenderer& renderer, const int fontId, const int xOffset, const int yOffset,
                                const PageRenderCancellation* const cancellation) {
  (void)fontId;
  if (cancellation && cancellation->requested()) {
    return false;
  }
  if (width == 0 || thickness == 0) {
    return true;
  }

  renderer.drawLine(xPos + xOffset, yPos + yOffset, xPos + xOffset + width - 1, yPos + yOffset, thickness, true);
  return !cancellation || !cancellation->requested();
}

bool PageHorizontalRule::serialize(HalFile& file) {
  serialization::writePod(file, xPos);
  serialization::writePod(file, yPos);
  serialization::writePod(file, width);
  serialization::writePod(file, thickness);
  return true;
}

bool PageHorizontalRule::deserialize(HalFile& file, PageElementArena& arena, PageElements& out) {
  int16_t xPos = 0;
  int16_t yPos = 0;
  uint16_t width = 0;
  uint8_t thickness = 0;
  serialization::readPod(file, xPos);
  serialization::readPod(file, yPos);
  serialization::readPod(file, width);
  serialization::readPod(file, thickness);

  if (width == 0 || thickness == 0) {
    LOG_ERR("PGE", "Deserialization failed: invalid horizontal rule metadata (width=%u thickness=%u)", width,
            thickness);
    return false;
  }

  void* memory = arena.take(sizeof(PageHorizontalRule), alignof(PageHorizontalRule));
  if (memory == nullptr) {
    LOG_ERR("PGE", "Deserialization failed: could not allocate PageHorizontalRule");
    return false;
  }
  out.push_back(new (memory) PageHorizontalRule(width, thickness, xPos, yPos));
  return true;
}

bool Page::render(GfxRenderer& renderer, const int fontId, const int xOffset, const int yOffset,
                  const PageRenderCancellation* const cancellation) const {
  return renderFilteredPageElements(elements, renderer, fontId, xOffset, yOffset, cancellation,
                                    [](const PageElement&) { return true; });
}

bool Page::renderImages(GfxRenderer& renderer, const int fontId, const int xOffset, const int yOffset,
                        const PageRenderCancellation* const cancellation) const {
  return renderFilteredPageElements(elements, renderer, fontId, xOffset, yOffset, cancellation,
                                    [](const PageElement& element) { return element.getTag() == TAG_PageImage; });
}

bool Page::renderWithImagePlaceholders(GfxRenderer& renderer, const int fontId, const int xOffset, const int yOffset,
                                       const PageRenderCancellation* const cancellation) const {
  for (const auto& element : elements) {
    if (cancellation && cancellation->requested()) {
      return false;
    }
    if (element->getTag() == TAG_PageImage) {
      static_cast<const PageImage&>(*element).renderPlaceholder(renderer, xOffset, yOffset);
    } else if (!element->render(renderer, fontId, xOffset, yOffset, cancellation)) {
      return false;
    }
  }
  return !cancellation || !cancellation->requested();
}

bool Page::collectCodepoints(std::vector<uint32_t>& out, const size_t max,
                             const PageRenderCancellation* const cancellation) const {
  if (max == 0 || out.size() >= max) {
    return !cancellation || !cancellation->requested();
  }

  for (const auto& element : elements) {
    if (cancellation && cancellation->requested()) {
      return false;
    }
    if (!element->collectCodepoints(out, max, cancellation)) {
      return false;
    }
    if (out.size() >= max) {
      return !cancellation || !cancellation->requested();
    }
  }
  return !cancellation || !cancellation->requested();
}

bool Page::collectCodepoints(uint32_t* out, const size_t max, size_t& count,
                             const PageRenderCancellation* const cancellation) const {
  if (!out || max == 0 || count >= max) {
    return !cancellation || !cancellation->requested();
  }

  for (const auto& element : elements) {
    if (cancellation && cancellation->requested()) {
      return false;
    }
    if (!element->collectCodepoints(out, max, count, cancellation)) {
      return false;
    }
    if (count >= max) {
      return !cancellation || !cancellation->requested();
    }
  }
  return !cancellation || !cancellation->requested();
}

bool Page::serialize(HalFile& file) const {
  const uint16_t count = elements.size();
  serialization::writePod(file, count);

  for (const auto& el : elements) {
    // Use getTag() method to determine type
    serialization::writePod(file, static_cast<uint8_t>(el->getTag()));

    if (!el->serialize(file)) {
      return false;
    }
  }

  // Serialize footnotes (clamp to MAX_FOOTNOTES_PER_PAGE to match addFootnote/deserialize limits)
  const uint16_t fnCount = std::min<uint16_t>(footnotes.size(), MAX_FOOTNOTES_PER_PAGE);
  serialization::writePod(file, fnCount);
  for (uint16_t i = 0; i < fnCount; i++) {
    const auto& fn = footnotes[i];
    if (file.write(fn.number, sizeof(fn.number)) != sizeof(fn.number) ||
        file.write(fn.href, sizeof(fn.href)) != sizeof(fn.href)) {
      LOG_ERR("PGE", "Failed to write footnote");
      return false;
    }
  }

  return true;
}

std::unique_ptr<Page> Page::deserialize(HalFile& file) {
  auto page = std::unique_ptr<Page>(new (std::nothrow) Page());
  if (!page) {
    LOG_ERR("PGE", "OOM: Page");
    return nullptr;
  }
  uint16_t count;
  serialization::readPod(file, count);

  // The count is known here: reserve the pointer blocks once instead of growing them, and
  // reject a corrupt count that cannot be stored (each block holds 64 pointers).
  if (!page->elements.reserve(count)) {
    LOG_ERR("PGE", "Deserialization failed: element count %u cannot be stored", count);
    return nullptr;
  }

  for (uint16_t i = 0; i < count; i++) {
    uint8_t tag;
    serialization::readPod(file, tag);

    if (tag == TAG_PageLine) {
      if (!PageLine::deserialize(file, page->elementArena, page->elements)) {
        return nullptr;
      }
    } else if (tag == TAG_PageImage) {
      if (!PageImage::deserialize(file, page->elementArena, page->elements)) {
        return nullptr;
      }
    } else if (tag == TAG_PageHorizontalRule) {
      if (!PageHorizontalRule::deserialize(file, page->elementArena, page->elements)) {
        return nullptr;
      }
    } else {
      LOG_ERR("PGE", "Deserialization failed: Unknown tag %u", tag);
      return nullptr;
    }
  }

  {
    std::size_t resident = sizeof(Page);
    for (const PageElement* element : page->elements) resident += element->residentBytes();
    HeapInventory::addPageBytes(resident);
    page->pageBytesRegistered_ = true;
  }
  LOG_DBG("PGE", "elements=%u blocks=%u allocs=%u maxblock=%u", static_cast<unsigned>(page->elements.size()),
          static_cast<unsigned>(page->elementArena.blockCount()),
          static_cast<unsigned>(page->elementArena.blockCount() + 1),
          static_cast<unsigned>(PageElementArena::kBlockBytes));

  // Deserialize footnotes
  uint16_t fnCount;
  serialization::readPod(file, fnCount);
  if (fnCount > MAX_FOOTNOTES_PER_PAGE) {
    LOG_ERR("PGE", "Invalid footnote count %u", fnCount);
    return nullptr;
  }
  // A refused block must fail the page: the old unchecked resize left footnotes empty and
  // the loop below wrote through a null block pointer (Store access fault in FatFile).
  if (!page->footnotes.resize(fnCount)) {
    LOG_ERR("PGE", "Deserialization failed: could not store %u footnotes", fnCount);
    return nullptr;
  }
  for (uint16_t i = 0; i < fnCount; i++) {
    auto& entry = page->footnotes[i];
    if (file.read(entry.number, sizeof(entry.number)) != sizeof(entry.number) ||
        file.read(entry.href, sizeof(entry.href)) != sizeof(entry.href)) {
      LOG_ERR("PGE", "Failed to read footnote %u", i);
      return nullptr;
    }
    entry.number[sizeof(entry.number) - 1] = '\0';
    entry.href[sizeof(entry.href) - 1] = '\0';
  }

  return page;
}
