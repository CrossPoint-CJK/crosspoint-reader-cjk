#pragma once

#include <EpdFontFamily.h>

#include <cstdint>
#include <map>
#include <string>

#include "CjkCodepointScan.h"

class FontDecompressor;
class SdCardFont;

class FontCacheManager {
 public:
  FontCacheManager(const std::map<int, EpdFontFamily>& fontMap, const std::map<int, SdCardFont*>& sdCardFonts);

  void setFontDecompressor(FontDecompressor* d);

  void clearCache();
  bool prewarmCache(int fontId, const char* utf8Text, uint8_t styleMask = 0x0F,
                    bool (*isCancelled)(const void*) = nullptr, const void* cancellationContext = nullptr);
  void logStats(const char* label = "render");
#if SDCF_OVERFLOW_INSTRUMENTATION
  void logOverflowStats();
  void beginOverflowPage();
#endif
  void resetStats();

  // Scan-mode API: called by GfxRenderer::drawText() during scan pass
  bool isScanning() const;
  void recordText(const char* text, int fontId, EpdFontFamily::Style style);

  // The FontDecompressor pointer, needed by GfxRenderer::getGlyphBitmap()
  FontDecompressor* getDecompressor() const { return fontDecompressor_; }

  // RAII scope for two-pass prewarm pattern
  class PrewarmScope {
   public:
    explicit PrewarmScope(FontCacheManager& manager);
    ~PrewarmScope();
    bool endScanAndPrewarm(bool (*isCancelled)(const void*) = nullptr, const void* cancellationContext = nullptr);
    void cancel();
    PrewarmScope(PrewarmScope&& other) noexcept;
    PrewarmScope& operator=(PrewarmScope&&) = delete;
    PrewarmScope(const PrewarmScope&) = delete;
    PrewarmScope& operator=(const PrewarmScope&) = delete;

   private:
    FontCacheManager* manager_;
    bool active_ = true;
  };
  PrewarmScope createPrewarmScope();

 private:
  const std::map<int, EpdFontFamily>& fontMap_;
  const std::map<int, SdCardFont*>& sdCardFonts_;
  FontDecompressor* fontDecompressor_ = nullptr;

  enum class ScanMode : uint8_t { None, Scanning };
  ScanMode scanMode_ = ScanMode::None;
  CjkCodepointScan sdScan_;
  // Scan-time routing counters: an "empty" SD scan is only meaningful next to how many
  // texts were routed to the SD branch versus to the other-font groups.
  uint32_t scanTextsToSd_ = 0;
  uint32_t scanTextsToGroups_ = 0;
  CjkScanTextGroups scanGroups_;
};
