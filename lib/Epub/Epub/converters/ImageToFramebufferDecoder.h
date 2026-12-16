#pragma once
#include <HalStorage.h>

#include <memory>
#include <string>

#include "Epub/PageRenderCancellation.h"

class GfxRenderer;

struct ImageDimensions {
  int16_t width;
  int16_t height;
};

struct RenderConfig {
  int x, y;
  int maxWidth, maxHeight;
  bool useGrayscale = true;
  bool useDithering = true;
  bool performanceMode = false;
  bool useExactDimensions = false;  // If true, use maxWidth/maxHeight as exact output size (no recalculation)
  // Caller-owned C string (nullptr/empty = no cache). A std::string here would be a throwing
  // allocation on the decode path.
  const char* cachePath = nullptr;
  const PageRenderCancellation* cancellation = nullptr;
};

class ImageToFramebufferDecoder {
 public:
  virtual ~ImageToFramebufferDecoder() = default;

  // The path is a plain C string: the caller may hold it in fixed storage, and constructing a
  // std::string here would be a throwing allocation under -fno-exceptions.
  virtual bool decodeToFramebuffer(const char* imagePath, GfxRenderer& renderer, const RenderConfig& config) = 0;

  virtual bool getDimensions(const char* imagePath, ImageDimensions& dims, bool* outOfMemory = nullptr) const = 0;

  virtual const char* getFormatName() const = 0;

  // Free heap the decoder needs before it can start (0 = no gate). Callers check this so a
  // doomed decode is reported with a reason instead of failing inside the decoder.
  virtual size_t requiredHeapBytes() const { return 0; }

 protected:
  // Size validation helpers
  static constexpr int MAX_SOURCE_PIXELS = 3145728;  // 2048 * 1536

  bool validateImageDimensions(int width, int height, const std::string& format);
  void warnUnsupportedFeature(const std::string& feature, const std::string& imagePath);
};
