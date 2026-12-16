#pragma once

#include <stdint.h>

#include <string>

#include "ImageToFramebufferDecoder.h"

class JpegToFramebufferConverter final : public ImageToFramebufferDecoder {
 public:
  static bool getDimensionsStatic(const char* imagePath, ImageDimensions& out, bool* outOfMemory = nullptr);

  bool decodeToFramebuffer(const char* imagePath, GfxRenderer& renderer, const RenderConfig& config) override;

  bool getDimensions(const char* imagePath, ImageDimensions& dims, bool* outOfMemory = nullptr) const override {
    return getDimensionsStatic(imagePath, dims, outOfMemory);
  }

  static bool supportsFormat(const char* extension);
  const char* getFormatName() const override { return "JPEG"; }
  size_t requiredHeapBytes() const override;
};
