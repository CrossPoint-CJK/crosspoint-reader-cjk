#include "SdCardFontSystem.h"

#include <GfxRenderer.h>
#include <HeapTrace.h>
#include <Logging.h>
#include <esp_heap_caps.h>

#include <string>

#include "CrossPointSettings.h"
#include "FontInstaller.h"
#include "fontIds.h"

namespace {

uint8_t fontSizeEnumFromSettings() {
  uint8_t value = SETTINGS.fontSize;
  if (value >= CrossPointSettings::FONT_SIZE_COUNT) value = CrossPointSettings::MEDIUM;
  return value;
}

struct UiFontSize {
  int fontId;
  uint8_t pointSize;
};

constexpr UiFontSize kUiFontSizes[] = {
    {UI_12_FONT_ID, 12},
    {UI_10_FONT_ID, 10},
    {SMALL_FONT_ID, 8},
};

constexpr uint32_t kCjkProbes[] = {0x4E00, 0x3042, 0x30A2, 0xAC00};

// Restoring the two UI faces costs ~16 KB; below this the reader would be starved again.
constexpr size_t kUiFaceRestoreHeadroom = 40960;

bool hasCjkCoverage(const GfxRenderer& renderer, int fontId) {
  const auto fontIt = renderer.getFontMap().find(fontId);
  if (fontIt == renderer.getFontMap().end()) return false;

  for (const uint32_t codepoint : kCjkProbes) {
    if (fontIt->second.hasCodepoint(codepoint)) return true;
  }
  return false;
}

}  // namespace

void SdCardFontSystem::begin(GfxRenderer& renderer) {
  if (!FontInstaller::recoverInterruptedInstalls()) {
    LOG_ERR("SDFS", "Some interrupted font transactions could not be recovered");
  }
  HeapTrace::mark("sdfs-recover-installs");
  registry_.discover();
  HeapTrace::mark("sdfs-registry-discover");

  SETTINGS.sdFontIdResolver = [](void* ctx, const char* familyName, uint8_t fontSizeEnum) -> int {
    return static_cast<SdCardFontSystem*>(ctx)->resolveFontId(familyName, fontSizeEnum);
  };
  SETTINGS.sdFontResolverCtx = this;

  ensureLoaded(renderer);
  HeapTrace::mark("sdfs-ensure-loaded");
  LOG_DBG("SDFS", "SD font system ready (%d families discovered)", registry_.getFamilyCount());
}

void SdCardFontSystem::ensureLoaded(GfxRenderer& renderer) {
  if (previewActive_) {
    if (manager_.hasLoadedFonts()) manager_.unloadAll(renderer);
    loadedUiFamilyName_.clear();
    previewActive_ = false;
    residentFontsDirty_.store(true, std::memory_order_release);
  }

  const bool registryWasDirty = registryDirty_.exchange(false, std::memory_order_acquire);
  const bool reloadRequested = residentFontsDirty_.exchange(false, std::memory_order_acquire);
  if (registryWasDirty) {
    LOG_DBG("SDFS", "Registry dirty - re-discovering fonts");
    registry_.discover();
  }

  std::string wantedReader = SETTINGS.sdFontFamilyName;
  std::string wantedUi = SETTINGS.sdUiFontFamilyName;
  const uint8_t sizeEnum = fontSizeEnumFromSettings();
  bool settingsChanged = false;

  const SdCardFontFamilyInfo* readerFamily = nullptr;
  const SdCardFontFileInfo* readerFile = nullptr;
  if (!wantedReader.empty()) {
    readerFamily = registry_.findFamily(wantedReader);
    if (readerFamily) readerFile = readerFamily->findClosestReaderSize(sizeEnum);
    if (!readerFamily || !readerFile) {
      LOG_ERR("SDFS", "Reader font family unavailable: %s (clearing)", wantedReader.c_str());
      SETTINGS.sdFontFamilyName[0] = '\0';
      wantedReader.clear();
      readerFamily = nullptr;
      readerFile = nullptr;
      settingsChanged = true;
    }
  }

  const SdCardFontFamilyInfo* uiFamily = nullptr;
  if (!wantedUi.empty()) {
    uiFamily = registry_.findFamily(wantedUi);
    if (!uiFamily) {
      LOG_ERR("SDFS", "UI font family unavailable: %s (clearing)", wantedUi.c_str());
      SETTINGS.sdUiFontFamilyName[0] = '\0';
      wantedUi.clear();
      settingsChanged = true;
    }
  }

  const uint8_t wantedReaderPointSize = readerFile ? readerFile->pointSize : 0;
  const bool configurationMatches = !reloadRequested && manager_.currentFamilyName() == wantedReader &&
                                    manager_.currentPointSize() == wantedReaderPointSize &&
                                    loadedUiFamilyName_ == wantedUi;
  if (configurationMatches) {
    if (settingsChanged) SETTINGS.saveToFile();
    return;
  }

  if (manager_.hasLoadedFonts()) manager_.unloadAll(renderer);
  loadedUiFamilyName_.clear();

  if (readerFamily) {
    if (manager_.loadFamily(*readerFamily, renderer, sizeEnum)) {
      HeapTrace::mark("sdfs-reader-face");
      LOG_DBG("SDFS", "Loaded reader font family: %s (%u pt)", wantedReader.c_str(), manager_.currentPointSize());
    } else {
      LOG_ERR("SDFS", "Failed to load reader font family: %s (clearing)", wantedReader.c_str());
      SETTINGS.sdFontFamilyName[0] = '\0';
      wantedReader.clear();
      readerFamily = nullptr;
      settingsChanged = true;
    }
  }

  if (uiFamily) {
    if (setupUiFallbacks(renderer, *uiFamily)) {
      HeapTrace::mark("sdfs-ui-faces");
      loadedUiFamilyName_ = wantedUi;
      LOG_DBG("SDFS", "Loaded UI font family: %s", wantedUi.c_str());
    } else {
      LOG_ERR("SDFS", "No usable UI sizes in font family: %s (clearing)", wantedUi.c_str());
      SETTINGS.sdUiFontFamilyName[0] = '\0';
      wantedUi.clear();
      settingsChanged = true;
    }
  }

  if (settingsChanged) SETTINGS.saveToFile();
}

void SdCardFontSystem::ensureUiLoaded(GfxRenderer& renderer) {
  const bool registryWasDirty = registryDirty_.exchange(false, std::memory_order_acquire);
  if (registryWasDirty) {
    LOG_DBG("SDFS", "Registry dirty - re-discovering fonts");
    registry_.discover();
  }

  const std::string wantedUi = SETTINGS.sdUiFontFamilyName;
  const SdCardFontFamilyInfo* uiFamily = wantedUi.empty() ? nullptr : registry_.findFamily(wantedUi);
  if (!uiFamily) {
    if (!wantedUi.empty()) LOG_ERR("SDFS", "UI font family unavailable: %s", wantedUi.c_str());
    return;
  }

  if (manager_.hasLoadedFonts()) manager_.unloadAll(renderer);
  loadedUiFamilyName_.clear();
  previewActive_ = false;
  residentFontsDirty_.store(true, std::memory_order_release);
  if (setupUiFallbacks(renderer, *uiFamily)) {
    loadedUiFamilyName_ = wantedUi;
    LOG_DBG("SDFS", "Loaded UI-only font family: %s", wantedUi.c_str());
  } else {
    LOG_ERR("SDFS", "No usable UI sizes in font family: %s", wantedUi.c_str());
  }
}
int SdCardFontSystem::beginPreview(GfxRenderer& renderer, const char* filePath, const char* familyName,
                                   uint8_t pointSize) {
  if (manager_.hasLoadedFonts()) manager_.unloadAll(renderer);
  loadedUiFamilyName_.clear();
  previewActive_ = false;

  SdCardFontFamilyInfo previewFamily;
  previewFamily.name = familyName;
  previewFamily.loose = true;
  {
    SdCardFontFileInfo previewFile;
    const size_t len = std::strlen(filePath) + 1;
    previewFile.name.reset(new (std::nothrow) char[len]);
    if (!previewFile.name) return 0;
    std::memcpy(previewFile.name.get(), filePath, len);
    previewFile.pointSize = pointSize;
    previewFile.style = 0;
    previewFamily.files.push_back(std::move(previewFile));
  }
  const int fontId = manager_.loadFamilyExtraSize(previewFamily, renderer, pointSize);
  if (fontId == 0) {
    residentFontsDirty_.store(true, std::memory_order_release);
    ensureLoaded(renderer);
    return 0;
  }

  previewActive_ = true;
  LOG_DBG("SDFS", "Loaded preview font: %s (%u pt)", familyName, pointSize);
  return fontId;
}

void SdCardFontSystem::releaseResidentFonts(GfxRenderer& renderer) {
  if (manager_.hasLoadedFonts()) manager_.unloadAll(renderer);
  loadedUiFamilyName_.clear();
  previewActive_ = false;
  residentFontsDirty_.store(true, std::memory_order_release);
}

void SdCardFontSystem::endPreview(GfxRenderer& renderer, const bool restoreConfiguredFonts) {
  if (!previewActive_) return;

  if (manager_.hasLoadedFonts()) manager_.unloadAll(renderer);
  loadedUiFamilyName_.clear();
  previewActive_ = false;
  residentFontsDirty_.store(true, std::memory_order_release);
  if (restoreConfiguredFonts) ensureLoaded(renderer);
}

void SdCardFontSystem::releaseUiFacesForReading(GfxRenderer& renderer) {
  if (loadedUiFamilyName_.empty() || uiFacesReleasedForReading_) return;  // once per reader visit
  // Detach the fallbacks first: a freed face must never stay reachable from the renderer.
  renderer.setFallbackFont(UI_12_FONT_ID, 0);
  renderer.setFallbackFont(UI_10_FONT_ID, 0);
  const bool freed12 = manager_.unloadExtraSize(renderer, 12);
  const bool freed10 = manager_.unloadExtraSize(renderer, 10);
  if (freed12 || freed10) {
    uiFacesReleasedForReading_ = true;
    HeapTrace::mark("sdfs-ui-faces-released");
    LOG_INF("SDFS", "ui-face released free=%u 12pt=%d 10pt=%d",
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)), freed12, freed10);
  }
}

void SdCardFontSystem::restoreUiFaces(GfxRenderer& renderer) {
  if (loadedUiFamilyName_.empty() || !uiFacesReleasedForReading_) return;  // nothing to restore
  // Restoring two 7.9 KB faces on a tight heap is how the reader ran out of headroom;
  // wait for a roomier screen instead (the next non-reader transition calls again).
  const size_t freeBytes = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  if (freeBytes < kUiFaceRestoreHeadroom) {
    LOG_INF("SDFS", "ui-face restore deferred free=%u", static_cast<unsigned>(freeBytes));
    return;
  }
  const SdCardFontFamilyInfo* family = registry_.findFamily(loadedUiFamilyName_);
  if (family == nullptr) {
    uiFacesReleasedForReading_ = false;
    return;
  }
  if (!setupUiFallbacks(renderer, *family)) {
    LOG_ERR("SDFS", "ui-face lazy reload failed pt=%u", 12u);
    return;
  }
  uiFacesReleasedForReading_ = false;
  HeapTrace::mark("sdfs-ui-faces-restored");
  LOG_INF("SDFS", "ui-face restored free=%u", static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)));
}

bool SdCardFontSystem::setupUiFallbacks(GfxRenderer& renderer, const SdCardFontFamilyInfo& family) {
  bool loadedAny = false;
  int nearestLoadedFontId = 0;
  uint8_t nearestLoadedPointSize = 0;
  for (const auto& ui : kUiFontSizes) {
    const int sdFontId = manager_.loadFamilyExtraSize(family, renderer, ui.pointSize);
    if (sdFontId == 0) {
      if (nearestLoadedFontId != 0) {
        renderer.setFallbackFont(ui.fontId, nearestLoadedFontId);
        LOG_DBG("SDFS", "Reusing SD UI font %u pt for unavailable %u pt in %s", nearestLoadedPointSize, ui.pointSize,
                family.name.c_str());
        loadedAny = true;
      } else {
        LOG_DBG("SDFS", "No %u pt SD glyphs for UI fallback in %s", ui.pointSize, family.name.c_str());
      }
      continue;
    }
    if (!hasCjkCoverage(renderer, sdFontId)) {
      LOG_DBG("SDFS", "%s %u pt has no CJK coverage - skipping UI fallback", family.name.c_str(), ui.pointSize);
      continue;
    }

    renderer.setFallbackFont(ui.fontId, sdFontId);
    nearestLoadedFontId = sdFontId;
    nearestLoadedPointSize = ui.pointSize;
    loadedAny = true;
    HeapTrace::mark(ui.pointSize == 12 ? "sdfs-ui-12pt" : (ui.pointSize == 10 ? "sdfs-ui-10pt" : "sdfs-ui-8pt"));
  }
  return loadedAny;
}

int SdCardFontSystem::resolveFontId(const char* familyName, uint8_t /*fontSizeEnum*/) const {
  return manager_.getFontId(familyName);
}
