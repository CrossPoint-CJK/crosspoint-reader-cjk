#pragma once

#include <SdCardFontManager.h>
#include <SdCardFontRegistry.h>

#include <atomic>
#include <string>

class GfxRenderer;

/// Facade that owns the SD card font registry, manager, and resolver logic.
/// Hides implementation details behind a single begin() + ensureLoaded() API.
class SdCardFontSystem {
 public:
  SdCardFontSystem() = default;
  SdCardFontSystem(const SdCardFontSystem&) = delete;
  SdCardFontSystem& operator=(const SdCardFontSystem&) = delete;
  /// Discover SD card fonts and load user's saved selection. Call once during setup.
  void begin(GfxRenderer& renderer);

  /// Ensure the correct SD font family is loaded for the current settings.
  /// Call before entering the reader or after settings change.
  /// Also re-discovers if the registry has been marked dirty (e.g. by web upload).
  void ensureLoaded(GfxRenderer& renderer);

  /// Load only the configured UI family for network selection screens.
  /// Avoids reader allocations that can starve the 8/10/12 pt UI coverage indexes.
  void ensureUiLoaded(GfxRenderer& renderer);

  /// Temporarily replace resident fonts with one exact-size .cpfont for an
  /// online preview. The caller must hold RenderLock while calling this.
  int beginPreview(GfxRenderer& renderer, const char* filePath, const char* familyName, uint8_t pointSize);

  /// End a temporary preview, optionally restoring the configured reader/UI
  /// fonts immediately. The caller must hold RenderLock while calling this.
  void endPreview(GfxRenderer& renderer, bool restoreConfiguredFonts = true);

  /// Unload resident SD reader/UI fonts before a memory-heavy network operation.
  /// The configured selections remain persisted and ensureLoaded() restores them later.
  void releaseResidentFonts(GfxRenderer& renderer);
  // Reading shows the reader face plus the small top-bar face; the 12pt/10pt UI faces
  // are only needed by menus, so they are freed on entering the reader and restored on
  // exit. Both callers hold the render lock.
  void releaseUiFacesForReading(GfxRenderer& renderer);
  void restoreUiFaces(GfxRenderer& renderer);
  /// Resolve an SD card font ID from family name + fontSize enum.
  /// Returns 0 if not found. Used by CrossPointSettings::getReaderFontId().
  int resolveFontId(const char* familyName, uint8_t fontSizeEnum) const;

  /// Access the registry (e.g. for settings UI to enumerate available fonts).
  const SdCardFontRegistry& registry() const { return registry_; }

  /// Non-const access to the registry (for FontInstaller).
  SdCardFontRegistry& registry() { return registry_; }

  /// Mark the registry as needing re-discovery.
  /// Thread-safe: can be called from the web server task.
  void markRegistryDirty() {
    registryDirty_.store(true, std::memory_order_release);
    residentFontsDirty_.store(true, std::memory_order_release);
  }

  void markResidentFontsDirty() { residentFontsDirty_.store(true, std::memory_order_release); }
  bool hasPendingReload() const { return residentFontsDirty_.load(std::memory_order_acquire); }

  /// If the registry is dirty, re-scan the SD card now and clear the flag.
  /// Used by the web UI so uploaded/deleted fonts appear in the list
  /// without waiting for the reader activity to run ensureLoaded().
  void refreshIfDirty() {
    if (registryDirty_.exchange(false, std::memory_order_acquire)) {
      registry_.discover();
    }
  }

 private:
  // Load exact-size UI fallback files from the independently selected family.
  // Returns true when at least one usable CJK fallback was registered.
  bool setupUiFallbacks(GfxRenderer& renderer, const SdCardFontFamilyInfo& family);

  SdCardFontRegistry registry_;
  SdCardFontManager manager_;
  bool previewActive_ = false;
  std::string loadedUiFamilyName_;
  // Hysteresis: the reader frees the large UI faces once on entry and restores them
  // once on exit, so a changing needsReaderFontMemory() during reading cannot flap.
  bool uiFacesReleasedForReading_ = false;
  std::atomic<bool> registryDirty_{false};
  std::atomic<bool> residentFontsDirty_{false};
};

// Global SD card font system instance (defined in main.cpp).
extern SdCardFontSystem sdFontSystem;
