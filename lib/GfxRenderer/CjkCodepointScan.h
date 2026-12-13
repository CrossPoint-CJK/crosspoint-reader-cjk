#pragma once

#include <SdCardFont.h>
#include <Utf8.h>

#include <algorithm>
#include <cstdint>

struct CjkCodepointScan {
  uint32_t codepoints[SdCardFont::MAX_PAGE_GLYPHS];
  uint32_t count = 0;
  int fontId = -1;
  uint8_t styleMask = 0;
  uint32_t dropped = 0;

  // Return cumulative rejected occurrences, excluding repeats of retained codepoints.
  uint32_t append(const char* text, int id, uint8_t style) {
    if (!count) {
      fontId = id;
      styleMask = 0;
      dropped = 0;
    }
    styleMask |= 1u << (style & 0x03);
    const auto* p = reinterpret_cast<const unsigned char*>(text);
    while (*p) {
      const uint32_t cp = utf8NextCodepoint(&p);
      const auto end = codepoints + count;
      if (std::find(codepoints, end, cp) != end) continue;
      if (count == SdCardFont::MAX_PAGE_GLYPHS) {
        ++dropped;
      } else {
        codepoints[count++] = cp;
      }
    }
    return dropped;
  }
};
