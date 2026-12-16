#pragma once
#include <cstdint>
#include <memory>
#include <string>

#include "ImageToFramebufferDecoder.h"

class JpegToFramebufferConverter;
class PngToFramebufferConverter;

class ImageDecoderFactory {
 public:
  // Returns non-owning pointer - factory owns the decoder lifetime. `outOfMemory` (optional)
  // distinguishes a resource failure from an unsupported format: null + true means OOM.
  static ImageToFramebufferDecoder* getDecoder(const char* imagePath, bool* outOfMemory = nullptr);
  static bool isFormatSupported(const char* imagePath);

 private:
  static std::unique_ptr<JpegToFramebufferConverter> jpegDecoder;
  static std::unique_ptr<PngToFramebufferConverter> pngDecoder;
};
