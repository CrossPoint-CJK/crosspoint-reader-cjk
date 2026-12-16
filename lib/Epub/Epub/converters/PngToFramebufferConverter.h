#pragma once

#include "ImageToFramebufferDecoder.h"

class PngToFramebufferConverter final : public ImageToFramebufferDecoder {
 public:
  static bool getDimensionsStatic(const char* imagePath, ImageDimensions& out);

  bool decodeToFramebuffer(const char* imagePath, GfxRenderer& renderer, const RenderConfig& config) override;

  bool getDimensions(const char* imagePath, ImageDimensions& dims) const override {
    return getDimensionsStatic(imagePath, dims);
  }

  static bool supportsFormat(const char* extension);
  const char* getFormatName() const override { return "PNG"; }
  size_t requiredHeapBytes() const override;
};