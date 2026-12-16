#pragma once
#include <HalStorage.h>

#include <cstddef>
#include <cstring>
#include <memory>
#include <string>

#include "Block.h"
#include "Epub/PageRenderCancellation.h"

class PageElementArena;

class ImageBlock final : public Block {
 public:
  // Longest inline cached-image path (bytes, excluding the terminator). The cached path is
  // short (imageBasePath + counter + ext); the book-internal source href can be much longer,
  // so it is copied into the page arena instead of this buffer.
  static constexpr size_t kMaxPathLen = 384;

  ~ImageBlock() override = default;

  const char* getImagePath() const { return imagePath; }
  // Arena-owned source href; null/empty once the image is known to be extracted.
  const char* getSrcPath() const { return srcPath; }
  int16_t getWidth() const { return width; }
  int16_t getHeight() const { return height; }

  bool imageExists() const;
  bool hasValidCache() const;
  bool needsDecode() const;
  // Extract the compressed source from the EPUB before framebuffer rendering.
  // This is called while the reader lends its framebuffer as inflate scratch,
  // avoiding the 32 KB ZIP window allocation failure seen under SD-font load.
  bool prepareSource(const PageRenderCancellation* cancellation = nullptr);
  void renderPlaceholder(GfxRenderer& renderer, int x, int y) const;
  static void clearSessionRenderFailures();

  // A page render draws its image up to ~13 times (BW double-refresh plus every
  // grayscale band pass), and each draw streams the whole .pxc off SD. The
  // first draw caches the pixel payload in RAM (chunked, heap-gated, falls back
  // to streaming when it doesn't fit); the reader calls this when the page
  // render completes so nothing stays resident between pages.
  static void releaseRenderCache();

  // Lazy extraction hook: the section build only header-probes images for their
  // dimensions; the file at imagePath is extracted out of the book on first
  // render, via this callback (function pointer + context, not std::function —
  // this is render-loop code). Registered by the reader activity that owns the
  // Epub, cleared on its exit.
  using ExtractFn = bool (*)(void* ctx, const char* srcPath, const char* destPath);
  static void setExtractor(void* ctx, ExtractFn fn);

  BlockType getType() override { return IMAGE_BLOCK; }
  bool isEmpty() override { return false; }

  bool render(GfxRenderer& renderer, int x, int y, const PageRenderCancellation* cancellation = nullptr);
  bool serialize(FsFile& file);
  static std::unique_ptr<ImageBlock> deserialize(FsFile& file);
  // Arena path: constructs an empty block in caller-provided storage and fills it from the
  // file, so a page load needs no heap object and no shared_ptr control block per image.
  static ImageBlock* constructIn(void* storage);
  // Build path: the cached image path is stored inline; the (possibly long) source href is
  // copied into the page arena, so a legal URI longer than the inline buffer is not refused.
  // Returns null when the cached path does not fit or the arena cannot hold the href.
  static ImageBlock* constructIn(void* storage, const char* imagePath, const char* srcPath, int16_t width,
                                 int16_t height, PageElementArena& arena);
  static bool deserializeInto(FsFile& file, ImageBlock& block, PageElementArena& arena);
  // Heap bytes this block holds: the inline object plus the arena-owned source href.
  size_t residentBytes() const { return sizeof(*this) + (srcPath != nullptr ? std::strlen(srcPath) + 1 : 0); }

 private:
  ImageBlock() = default;  // arena/deserializeInto path fills the fields directly
  char imagePath[kMaxPathLen] = {};
  char* srcPath = nullptr;  // arena-owned; empty once known-extracted
  int16_t width = 0;
  int16_t height = 0;

  static void* extractCtx;
  static ExtractFn extractFn;
};
