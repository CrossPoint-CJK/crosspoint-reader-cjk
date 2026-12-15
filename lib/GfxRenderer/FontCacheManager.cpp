#include "FontCacheManager.h"

#include <FontDecompressor.h>
#include <Logging.h>
#include <SdCardFont.h>
#include <esp_heap_caps.h>

#include <cstdio>

FontCacheManager::FontCacheManager(const std::map<int, EpdFontFamily>& fontMap,
                                   const std::map<int, SdCardFont*>& sdCardFonts)
    : fontMap_(fontMap), sdCardFonts_(sdCardFonts) {}

void FontCacheManager::setFontDecompressor(FontDecompressor* d) { fontDecompressor_ = d; }

void FontCacheManager::clearCache() {
  if (fontDecompressor_) fontDecompressor_->clearCache();
  for (auto& [id, font] : sdCardFonts_) {
    font->clearCache();
  }
}

bool FontCacheManager::prewarmCache(int fontId, const char* utf8Text, uint8_t styleMask,
                                    bool (*isCancelled)(const void*), const void* cancellationContext) {
  if (isCancelled && isCancelled(cancellationContext)) return false;
  // SD card font prewarm path: prewarm all requested styles in one call
  auto it = sdCardFonts_.find(fontId);
  if (it != sdCardFonts_.end()) {
    int missed = it->second->prewarm(utf8Text, styleMask, false, isCancelled, cancellationContext);
    if (missed == SdCardFont::PREWARM_CANCELLED) return false;
    if (missed < 0) return false;
    if (missed > 0) {
      LOG_DBG("FCM", "prewarmCache(SD): %d glyph(s) not found (styleMask=0x%02X)", missed, styleMask);
    }
    return true;
  }

  // Standard compressed font prewarm path: loop over all requested styles
  if (!fontDecompressor_ || fontMap_.count(fontId) == 0) return true;

  for (uint8_t i = 0; i < 4; i++) {
    if (isCancelled && isCancelled(cancellationContext)) return false;
    if (!(styleMask & (1 << i))) continue;
    auto style = static_cast<EpdFontFamily::Style>(i);
    const EpdFontData* data = fontMap_.at(fontId).getData(style);
    if (!data || !data->groups) continue;
    int missed = fontDecompressor_->prewarmCache(data, utf8Text);
    if (missed > 0) {
      LOG_DBG("FCM", "prewarmCache: %d glyph(s) not cached for style %d", missed, i);
    }
  }
  return true;
}

void FontCacheManager::logStats(const char* label) {
  if (fontDecompressor_) fontDecompressor_->logStats(label);
  for (auto& [id, font] : sdCardFonts_) {
    font->logStats(label);
  }
}

#if SDCF_OVERFLOW_INSTRUMENTATION
void FontCacheManager::beginOverflowPage() {
  for (auto& [id, font] : sdCardFonts_) {
    font->beginOverflowPage();
  }
}

void FontCacheManager::logOverflowStats() {
  for (auto& [id, font] : sdCardFonts_) {
    font->logOverflowStats(id);
  }
}
#endif

void FontCacheManager::resetStats() {
  if (fontDecompressor_) fontDecompressor_->resetStats();
  for (auto& [id, font] : sdCardFonts_) {
    font->resetStats();
  }
}

bool FontCacheManager::isScanning() const { return scanMode_ == ScanMode::Scanning; }

void FontCacheManager::recordText(const char* text, int fontId, EpdFontFamily::Style style) {
  if (!text || !*text) return;
  const uint8_t styleBit = 1u << (static_cast<uint8_t>(style) & 0x03);
  // Only the first SD font may use the resident array; other fonts keep their own text.
  if (sdCardFonts_.count(fontId) && (!sdScan_.active || sdScan_.fontId == fontId)) {
    sdScan_.active = true;
    sdScan_.fontId = fontId;
    sdScan_.append(text, styleBit);
    ++scanTextsToSd_;
    return;
  }
  ++scanTextsToGroups_;
  if (!scanGroups_.append(text, fontId, styleBit)) {
    scanGroups_.noteSkipped(fontId);
  }
}

// --- PrewarmScope implementation ---

FontCacheManager::PrewarmScope::PrewarmScope(FontCacheManager& manager) : manager_(&manager) {
  manager_->scanMode_ = ScanMode::Scanning;
  manager_->clearCache();
  manager_->resetStats();
  manager_->sdScan_.reset();
  manager_->scanGroups_.reset();
  manager_->scanTextsToSd_ = 0;
  manager_->scanTextsToGroups_ = 0;
}

bool FontCacheManager::PrewarmScope::endScanAndPrewarm(bool (*isCancelled)(const void*),
                                                       const void* cancellationContext) {
  if (!active_) return false;
  manager_->scanMode_ = ScanMode::None;

  bool completed = true;
  // Why the page falls back to the per-glyph overflow path matters more than the boolean:
  // an empty scan, an unregistered font, a refused prewarm and a cancellation all end the
  // same way but need different fixes.
  const char* reason = "none";
  uint32_t scannedGlyphs = 0;
  auto& scan = manager_->sdScan_;
  if (scan.count) {
    scannedGlyphs = scan.count;
    if (scan.dropped) {
      LOG_DBG("FCM", "SD scan dropped %u codepoint(s) at capacity", scan.dropped);
    }
    const auto it = manager_->sdCardFonts_.find(scan.fontId);
    if (it == manager_->sdCardFonts_.end()) {
      reason = "no-font";
      completed = false;
    } else {
      const int prewarmResult = it->second->prewarm(scan.codepoints, scan.count, SdCardFont::MAX_PAGE_GLYPHS,
                                                    scan.styleMask, false, isCancelled, cancellationContext);
      if (prewarmResult < 0) {
        reason = prewarmResult == SdCardFont::PREWARM_CANCELLED ? "cancel" : "prewarm-failed";
        completed = false;
      } else {
        reason = "ok";
      }
    }
  } else {
    reason = "empty-scan";
  }
  LOG_INF("PW", "scan end result=%d reason=%s glyphs=%u toSd=%u toGroups=%u maxAlloc=%u", completed ? 1 : 0, reason,
          static_cast<unsigned>(scannedGlyphs), static_cast<unsigned>(manager_->scanTextsToSd_),
          static_cast<unsigned>(manager_->scanTextsToGroups_),
          static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
  scan.reset();

  // Every other font keeps warming independently: an SD failure must not skip compressed fonts.
  for (uint8_t i = 0; i < manager_->scanGroups_.count; i++) {
    const auto& group = manager_->scanGroups_.groups[i];
    if (group.text.empty()) continue;
    const bool ok =
        manager_->prewarmCache(group.fontId, group.text.c_str(), group.styleMask, isCancelled, cancellationContext);
    completed = ok && completed;
  }
  if (const auto& groups = manager_->scanGroups_; groups.skippedTracked > 0) {
    char ids[64];
    int used = 0;
    uint8_t shown = 0;
    for (; shown < groups.skippedTracked && shown < CjkScanTextGroups::MAX_DISPLAYED; shown++) {
      const int written = snprintf(ids + used, sizeof(ids) - used, " %d", groups.skippedFonts[shown]);
      if (written <= 0) break;
      used += written;
    }
    // Past MAX_TRACKED the distinct count is unknown: report it as a lower bound.
    if (groups.skippedOverflow) {
      LOG_ERR("FCM", "SD scan skipped %u+ font(s) without a scan slot:%s (+more)", groups.skippedTracked, ids);
    } else {
      LOG_ERR("FCM", "SD scan skipped %u font(s) without a scan slot:%s%s", groups.skippedTracked, ids,
              groups.skippedTracked > shown ? " (+more)" : "");
    }
  }
  manager_->scanGroups_.release();
  return completed;
}

void FontCacheManager::PrewarmScope::cancel() {
  if (!active_) return;
  manager_->scanMode_ = ScanMode::None;
  manager_->clearCache();
  manager_->sdScan_.reset();
  manager_->scanGroups_.release();
  active_ = false;
}

FontCacheManager::PrewarmScope::~PrewarmScope() {
  if (active_) {
    endScanAndPrewarm();  // no-op if already called (scan state reset)
    manager_->clearCache();
  }
}

FontCacheManager::PrewarmScope::PrewarmScope(PrewarmScope&& other) noexcept
    : manager_(other.manager_), active_(other.active_) {
  other.active_ = false;
}

FontCacheManager::PrewarmScope FontCacheManager::createPrewarmScope() { return PrewarmScope(*this); }
