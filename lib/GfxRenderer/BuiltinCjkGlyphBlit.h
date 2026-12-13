#pragma once

#include <pgmspace.h>

#include <cstdint>

template <typename PixelCallback>
inline void blitBuiltinCjkGlyph(const uint8_t* bitmap, const uint8_t width, const uint8_t bytesPerRow,
                                const uint8_t bytesPerChar, PixelCallback&& drawPixel) {
  for (int y = 0; y < width; ++y) {
    const int row = y * bytesPerRow;
    for (int col = 0; col < bytesPerRow && row + col < bytesPerChar; ++col) {
      uint8_t bits = pgm_read_byte(&bitmap[row + col]);
      for (int x = col * 8; bits && x < width; ++x, bits <<= 1) {
        if (bits & 0x80) drawPixel(x, y);
      }
    }
  }
}
