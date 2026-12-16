#pragma once
#include <HalStorage.h>

#include <cstddef>
#include <memory>
#include <string>

#include "Block.h"
#include "Epub/PageRenderCancellation.h"

class ImageBlock final : public Block {
 public:
  ImageBlock(std::string imagePath, std::string srcPath, int16_t width, int16_t height);
  ~ImageBlock() override = default;

  const std::string& getImagePath() const { return imagePath; }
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
  // Build path: the block also lives in the page arena; the path strings are moved in so
  // construction never allocates and cannot throw under -fno-exceptions.
  static ImageBlock* constructIn(void* storage, std::string imagePath, std::string srcPath, int16_t width,
                                 int16_t height);
  static bool deserializeInto(FsFile& file, ImageBlock& block);
  // Heap bytes this block holds: the object plus the path strings it owns.
  size_t residentBytes() const { return sizeof(*this) + imagePath.capacity() + srcPath.capacity(); }

 private:
  ImageBlock() = default;  // arena/deserializeInto path fills the fields directly
  std::string imagePath;
  std::string srcPath;  // book-internal source href; empty once known-extracted
  int16_t width = 0;
  int16_t height = 0;

  static void* extractCtx;
  static ExtractFn extractFn;
};
