#pragma once

#include <BidiUtils.h>
#include <EpdFontFamily.h>
#include <TextSpacing.h>

#include <cstdint>
#include <string>
#include <vector>

// Host stand-in for lib/GfxRenderer/GfxRenderer.h: only the surface ParsedText
// uses. The runner also greps the real header so this stub cannot drift silently.
namespace BidiUtils {
enum class BidiBaseDir : signed char { AUTO = -1, LTR = 0, RTL = 1 };
}

class GfxRenderer {
 public:
  bool isSdCardFont(int fontId) const;
  void resetSdCardFontAdvances(int fontId) const;
  using WordSource = const char* (*)(void* ctx, uint32_t index);
  void ensureSdCardFontReady(int fontId, WordSource source, void* ctx, uint32_t wordCount, bool includeHyphen,
                             uint8_t styleMask = 0x0F) const;
  void ensureSdCardFontReady(int fontId, const char* wordArena, const uint32_t* wordOffsets, uint32_t wordCount,
                             bool includeHyphen, uint8_t styleMask = 0x0F) const;
  void ensureSdCardFontReady(int fontId, const std::vector<std::string>& words, bool includeHyphen,
                             uint8_t styleMask = 0x0F) const;
  int getSpaceWidth(int fontId, EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  int getSpaceAdvance(int fontId, uint32_t leftCp, uint32_t rightCp, EpdFontFamily::Style style) const;
  int getKerning(int fontId, uint32_t leftCp, uint32_t rightCp, EpdFontFamily::Style style, int8_t tracking = 0) const;
  int getTextAdvanceX(int fontId, const char* text, EpdFontFamily::Style style, int8_t tracking = 0,
                      BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO) const;
};
