#pragma once

#include <BidiUtils.h>
#include <EpdFontFamily.h>

#include <cstdint>

namespace BidiUtils {
enum class BidiBaseDir : signed char { AUTO = -1, LTR = 0, RTL = 1 };
}

// Host stand-in for lib/GfxRenderer/GfxRenderer.h: only the surface TextBlock.cpp uses.
class GfxRenderer {
 public:
  bool isFontCacheScanning() const;
  int getFontAscenderSize(int fontId) const;
  void drawLine(int x1, int y1, int x2, int y2, int lineWidth, bool state) const;
  int getTextWidth(int fontId, const char* text, EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                   BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO) const;
  bool drawText(int fontId, int x, int y, const char* text, bool black = true,
                EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO,
                bool (*isCancelled)(const void*) = nullptr, const void* cancellationContext = nullptr,
                int8_t tracking = 0) const;
  int getTextAdvanceX(int fontId, const char* text, EpdFontFamily::Style style, int8_t tracking = 0,
                      BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO) const;
};
