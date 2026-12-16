#include "ImageDecoderFactory.h"

#include <Logging.h>

#include <cctype>
#include <cstring>
#include <memory>
#include <string>

#include "JpegToFramebufferConverter.h"
#include "PngToFramebufferConverter.h"

std::unique_ptr<JpegToFramebufferConverter> ImageDecoderFactory::jpegDecoder = nullptr;
std::unique_ptr<PngToFramebufferConverter> ImageDecoderFactory::pngDecoder = nullptr;

ImageToFramebufferDecoder* ImageDecoderFactory::getDecoder(const char* imagePath) {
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
      jpegDecoder.reset(new JpegToFramebufferConverter());
    }
    return jpegDecoder.get();
  } else if (PngToFramebufferConverter::supportsFormat(ext)) {
    if (!pngDecoder) {
      pngDecoder.reset(new PngToFramebufferConverter());
    }
    return pngDecoder.get();
  }

  LOG_ERR("DEC", "No decoder found for image: %s", imagePath);
  return nullptr;
}

bool ImageDecoderFactory::isFormatSupported(const std::string& imagePath) {
  return getDecoder(imagePath.c_str()) != nullptr;
}
