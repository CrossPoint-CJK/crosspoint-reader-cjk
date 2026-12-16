#include "ImageDecoderFactory.h"

#include <Logging.h>
#include <Memory.h>
#include <esp_heap_caps.h>

#include <cctype>
#include <cstring>
#include <memory>
#include <string>

#include "JpegToFramebufferConverter.h"
#include "PngToFramebufferConverter.h"

std::unique_ptr<JpegToFramebufferConverter> ImageDecoderFactory::jpegDecoder = nullptr;
std::unique_ptr<PngToFramebufferConverter> ImageDecoderFactory::pngDecoder = nullptr;

ImageToFramebufferDecoder* ImageDecoderFactory::getDecoder(const char* imagePath, bool* outOfMemory) {
  if (outOfMemory != nullptr) *outOfMemory = false;
  // The extension is parsed into a stack buffer: building a std::string here was a throwing
  // allocation on the image render path.
  char ext[8] = {};
  const char* dot = std::strrchr(imagePath, '.');
  if (dot != nullptr) {
    size_t n = 0;
    for (const char* p = dot; *p != '\0' && n + 1 < sizeof(ext); ++p) {
      ext[n++] = static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
    }
    ext[n] = '\0';
  }

  if (JpegToFramebufferConverter::supportsFormat(ext)) {
    if (!jpegDecoder) {
      // nothrow: a plain new aborts the -fno-exceptions build when the first image cannot
      // allocate its decoder.
      jpegDecoder = makeUniqueNoThrow<JpegToFramebufferConverter>();
      if (!jpegDecoder) {
        LOG_ERR("DEC", "OOM: JPEG decoder alloc free=%u max=%u",
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
                static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
        if (outOfMemory != nullptr) *outOfMemory = true;
        return nullptr;
      }
    }
    return jpegDecoder.get();
  } else if (PngToFramebufferConverter::supportsFormat(ext)) {
    if (!pngDecoder) {
      pngDecoder = makeUniqueNoThrow<PngToFramebufferConverter>();
      if (!pngDecoder) {
        LOG_ERR("DEC", "OOM: PNG decoder alloc free=%u max=%u",
                static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
                static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
        if (outOfMemory != nullptr) *outOfMemory = true;
        return nullptr;
      }
    }
    return pngDecoder.get();
  }

  LOG_ERR("DEC", "No decoder found for image: %s", imagePath);
  return nullptr;
}

bool ImageDecoderFactory::isFormatSupported(const char* imagePath) { return getDecoder(imagePath) != nullptr; }
