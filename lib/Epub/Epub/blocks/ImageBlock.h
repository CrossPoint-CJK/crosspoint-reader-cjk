#pragma once
#include <HalStorage.h>

#include <cstddef>
#include <memory>
#include <string>

#include "Block.h"
#include "Epub/PageRenderCancellation.h"

class ImageBlock final : public Block {
 public:
  // Longest stored path in bytes, excluding the terminator. The paths are inline fixed buffers
  // so the deserialize path never grows a throwing std::string (which aborts the
  // -fno-exceptions build when the heap cannot serve the copy); two 384-byte buffers plus the
  // object still fit the 1 KiB page-arena block this is placed in.
  static constexpr size_t kMaxPathLen = 384;

  ~ImageBlock() override = default;

  const char* getImagePath() const { return imagePath; }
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
  // Build path: the block also lives in the page arena. Returns null when a path is null or
  // longer than kMaxPathLen, so the caller can fail the build instead of truncating the path.
  static ImageBlock* constructIn(void* storage, const char* imagePath, const char* srcPath, int16_t width,
                                 int16_t height);
  static bool deserializeInto(FsFile& file, ImageBlock& block);
  // Heap bytes this block holds: the paths are inline, so the object is the whole cost.
  size_t residentBytes() const { return sizeof(*this); }

 private:
  ImageBlock() = default;  // arena/deserializeInto path fills the fields directly
  char imagePath[kMaxPathLen] = {};
  char srcPath[kMaxPathLen] = {};  // book-internal source href; empty once known-extracted
  int16_t width = 0;
  int16_t height = 0;

  static void* extractCtx;
  static ExtractFn extractFn;
};
