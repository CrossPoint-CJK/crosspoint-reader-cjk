#include "HomeActivity.h"

#include <Bitmap.h>
#include <Epub.h>
#include <Epub/CoverPipelineHeap.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <HeapTrace.h>
#include <I18n.h>
#include <JpegToBmpConverter.h>
#include <Utf8.h>
#include <Xtc.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "HomeMenuUpdate.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "RecentBooksStore.h"
#include "components/UITheme.h"
#include "components/themes/BaseTheme.h"
#include "fontIds.h"

int HomeActivity::getMenuItemCount() const {
  int count = 4;  // File Browser, Recents, File transfer, Settings
  if (!recentBooks.empty()) {
    count += recentBooks.size();
  }
  if (hasOpdsServers) {
    count++;
  }
  return count;
}

bool HomeActivity::isCoverSelectionIndex(const int index) const {
  if (recentBooks.empty() || index < 0) {
    return false;
  }

  const auto& metrics = UITheme::getInstance().getMetrics();
  if (metrics.homeContinueReadingInMenu) {
    // Cover tile is decorative; selection lives entirely in the button menu.
    return false;
  }

  // Base/Lyra paint selection chrome on recent tiles for indices in [0, recentCount).
  return index < static_cast<int>(recentBooks.size());
}

bool HomeActivity::canUseCoverOnlyPartialUpdate(const int fromIndex, const int toIndex) const {
  if (!firstRenderDone || fullRedrawRequired || fromIndex < 0 || fromIndex == toIndex) {
    return false;
  }
  return isCoverSelectionIndex(fromIndex) && isCoverSelectionIndex(toIndex) && GUI.supportsHomeCoverSelectionUpdates();
}

int HomeActivity::getHomeContentOffset(const ThemeMetrics& metrics) const {
  return renderer.getOrientation() == GfxRenderer::Orientation::PortraitInverted
             ? metrics.buttonHintsHeight + metrics.verticalSpacing
             : 0;
}

Rect HomeActivity::getMenuRect(const ThemeMetrics& metrics, const int pageWidth) const {
  const int contentOffset = getHomeContentOffset(metrics);
  const int menuTop = contentOffset + metrics.homeTopPadding + metrics.homeCoverTileHeight + metrics.homeMenuTopOffset;
  const Rect safeArea = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int menuBottom = safeArea.y + safeArea.height;
  const int menuHeight = std::max(0, menuBottom - menuTop);
  return Rect{0, menuTop, pageWidth, menuHeight};
}

void HomeActivity::loadRecentBooks(int maxBooks) {
  recentBooks.clear();
  const auto& books = RECENT_BOOKS.getBooks();
  recentBooks.reserve(std::min(static_cast<int>(books.size()), maxBooks));

  for (const RecentBook& book : books) {
    // Limit to maximum number of recent books
    if (recentBooks.size() >= maxBooks) {
      break;
    }

    // Skip if file no longer exists
    if (RecentBooksStore::isMissing(book)) {
      continue;
    }

    recentBooks.push_back(book);
  }
}

void HomeActivity::loadNextRecentCover(int coverHeight) {
  // Keep the first Home frame responsive, then handle at most one cache miss
  // per idle interval. Existing thumbnails are reused without loading the book.
  if (deferRecentCoverDraw) {
    deferRecentCoverDraw = false;
    freeCoverBuffer();
    coverRendered = false;
    fullRedrawRequired = true;
    requestUpdate();
    return;
  }

  while (nextRecentCoverIndex < recentBooks.size()) {
    RecentBook& book = recentBooks[nextRecentCoverIndex++];

    if (book.coverBmpPath.empty()) {
      if (FsHelpers::hasEpubExtension(book.path)) {
        Epub epub(book.path, "/.crosspoint");
        book.coverBmpPath = epub.getThumbBmpPath();
      } else if (FsHelpers::hasXtcExtension(book.path)) {
        Xtc xtc(book.path, "/.crosspoint");
        book.coverBmpPath = xtc.getThumbBmpPath();
      } else {
        continue;
      }
      RECENT_BOOKS.updateBook(book.path, book.title, book.author, book.coverBmpPath);
    }

    const std::string coverPath = UITheme::getCoverThumbPath(book.coverBmpPath, coverHeight);
    if (Storage.exists(coverPath.c_str())) {
      continue;
    }

    bool generated = false;
    if (FsHelpers::hasEpubExtension(book.path)) {
      Epub epub(book.path, "/.crosspoint");
      // Decide before loading the book metadata and the zip: a decoder that cannot fit only
      // fragments the heap, and the metadata read would be wasted. Marking the exact height
      // path makes Home skip this book on every later entry.
      const size_t requiredBytes = JpegToBmpConverter::requiredHeapBytes();
      if (!cover_pipeline::heapAllowsDecode(ESP.getFreeHeap(), requiredBytes)) {
        LOG_ERR("HOME", "Skipping cover for %s: heap %u < need %u", book.path.c_str(),
                static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(requiredBytes));
        epub.markThumbnailUnavailable(coverHeight);
      } else if (epub.load(false, true)) {
        // The reader already builds book.bin before adding an EPUB to recents.
        // Never rebuild it from Home; load only the cached metadata needed for the cover.
        generated = epub.generateThumbBmp(coverHeight);
      }
    } else if (FsHelpers::hasXtcExtension(book.path)) {
      Xtc xtc(book.path, "/.crosspoint");
      if (xtc.load()) {
        generated = xtc.generateThumbBmp(coverHeight);
      }
    }

    if (!generated) {
      LOG_ERR("HOME", "Failed to generate cover thumbnail: %s", book.path.c_str());
    }
    HeapTrace::mark("cover-gen-done");

    freeCoverBuffer();
    coverRendered = false;
    fullRedrawRequired = true;
    requestUpdate();
    return;
  }

  recentsLoaded = true;
}
void HomeActivity::onEnter() {
  HeapTrace::mark("home-enter");
  Activity::onEnter();

  hasOpdsServers = OPDS_STORE.hasServers();

  const auto& metrics = UITheme::getInstance().getMetrics();
  loadRecentBooks(metrics.homeRecentBooksCount);
  nextRecentCoverIndex = 0;
  recentsLoaded = recentBooks.empty();
  nextRecentCoverLoadAt = millis() + RECENT_COVER_LOAD_IDLE_MS;
  deferRecentCoverDraw = !recentBooks.empty();
  const auto base = static_cast<int>(recentBooks.size());
  selectorIndex = initialMenuItem == HomeMenuItem::NONE ? 0 : base + menuItemToIndex(initialMenuItem, hasOpdsServers);
  lastRenderedSelectorIndex = -1;
  lastRenderedMenuIndex = -1;
  lastRenderedCoverSelected = false;
  lastRenderedRecentCount = 0;
  lastRenderedContinueInMenu = false;
  lastRenderedMenuItemCount = 0;
  fullRedrawRequired = true;
  firstRenderDone = false;
  coverRendered = false;
  coverBufferStored = false;
  coverBufferUnavailable = false;
  backPressSeen = false;

  // Trigger first update
  requestUpdate();
}

void HomeActivity::onExit() {
  Activity::onExit();

  // Stop any pending cover decode and free the stored cover buffer.
  stopRecentCoverPipeline();
}

void HomeActivity::stopRecentCoverPipeline() {
  recentsLoaded = true;  // loadNextRecentCover() must not start more decode work
  freeCoverBuffer();
  coverRendered = false;
  coverBufferStored = false;
}

bool HomeActivity::storeCoverBuffer() {
  if (coverBufferUnavailable) return false;
  // render() must have already set the cover rect; without it we'd be back to
  // cloning the whole framebuffer.
  if (coverRectW <= 0 || coverRectH <= 0) return false;
  freeCoverBuffer();
  const size_t needed = renderer.getRegionByteSize(coverRectX, coverRectY, coverRectW, coverRectH);
  if (needed == 0) return false;
  // Decide before malloc: a failed attempt fragments the heap and the next render retries
  // it, which is what kept the heap at ~15 KB / 2 KB while the reader needed to build.
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (!cover_pipeline::heapAllowsCoverBuffer(largest, needed)) {
    coverBufferUnavailable = true;
    LOG_ERR("HOME", "Skipping cover buffer: need %u maxAlloc %u", (unsigned)needed, (unsigned)largest);
    return false;
  }
  coverBuffer = static_cast<uint8_t*>(malloc(needed));
  if (!coverBuffer) {
    coverBufferUnavailable = true;
    LOG_ERR("HOME", "OOM: cover buffer (%u bytes)", (unsigned)needed);
    return false;
  }
  coverBufferSize = needed;
  if (!renderer.copyRegionToBuffer(coverRectX, coverRectY, coverRectW, coverRectH, coverBuffer, coverBufferSize)) {
    free(coverBuffer);
    coverBuffer = nullptr;
    coverBufferSize = 0;
    return false;
  }
  coverBufferDarkMode = renderer.isDarkMode();
  return true;
}

bool HomeActivity::restoreCoverBuffer() {
  if (!coverBuffer || coverRectW <= 0 || coverRectH <= 0) return false;
  if (coverBufferDarkMode != renderer.isDarkMode()) {
    freeCoverBuffer();
    coverRendered = false;
    fullRedrawRequired = true;
    return false;
  }
  return renderer.copyBufferToRegion(coverRectX, coverRectY, coverRectW, coverRectH, coverBuffer, coverBufferSize);
}

void HomeActivity::freeCoverBuffer() {
  if (coverBuffer) {
    free(coverBuffer);
    coverBuffer = nullptr;
  }
  coverBufferSize = 0;
  coverBufferStored = false;
}

void HomeActivity::loop() {
  const int menuCount = getMenuItemCount();
  const auto& metrics = UITheme::getInstance().getMetrics();

  auto activateSelection = [this] {
    LOG_DBG("HOME", "Activating selection %d (recents=%zu)", selectorIndex, recentBooks.size());
    if (selectorIndex < recentBooks.size()) {
      LOG_DBG("HOME", "Opening recent book: %s", recentBooks[selectorIndex].path.c_str());
      onSelectBook(recentBooks[selectorIndex].path);
      return;
    }
    const int menuIndex = selectorIndex - static_cast<int>(recentBooks.size());
    switch (indexToMenuItem(menuIndex, hasOpdsServers)) {
      case HomeMenuItem::FILE_BROWSER:
        onFileBrowserOpen();
        break;
      case HomeMenuItem::RECENTS:
        onRecentsOpen();
        break;
      case HomeMenuItem::OPDS_BROWSER:
        onOpdsBrowserOpen();
        break;
      case HomeMenuItem::FILE_TRANSFER:
        onFileTransferOpen();
        break;
      case HomeMenuItem::SETTINGS_MENU:
        onSettingsOpen();
        break;
      default:
        break;
    }
  };

  buttonNavigator.onNext([this, menuCount] {
    selectorIndex = ButtonNavigator::nextIndex(selectorIndex, menuCount);
    nextRecentCoverLoadAt = millis() + RECENT_COVER_LOAD_IDLE_MS;
    requestUpdate();
  });

  buttonNavigator.onPrevious([this, menuCount] {
    selectorIndex = ButtonNavigator::previousIndex(selectorIndex, menuCount);
    nextRecentCoverLoadAt = millis() + RECENT_COVER_LOAD_IDLE_MS;
    requestUpdate();
  });

  const bool confirmPressed = mappedInput.wasPressed(MappedInputManager::Button::Confirm);
  const bool confirmReleased = mappedInput.wasReleased(MappedInputManager::Button::Confirm);

  // Home cover/title rendering runs on the render task. Invalidate it as soon
  // as Confirm goes down. Activation stays release-driven so it remains
  // compatible with short clicks whose press edge was captured while the app
  // task was busy.
  if (confirmPressed) {
    activityManager.cancelCurrentRender();
    nextRecentCoverLoadAt = millis() + RECENT_COVER_LOAD_IDLE_MS;
    if (!confirmReleased) return;
  }
  if (confirmReleased) {
    activateSelection();
    return;
  }

  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    selectorIndex = ButtonNavigator::nextIndex(selectorIndex, menuCount);
    nextRecentCoverLoadAt = millis() + RECENT_COVER_LOAD_IDLE_MS;
    requestUpdate();
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    selectorIndex = ButtonNavigator::previousIndex(selectorIndex, menuCount);
    nextRecentCoverLoadAt = millis() + RECENT_COVER_LOAD_IDLE_MS;
    requestUpdate();
    return;
  }

  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) backPressSeen = true;

  // Back is otherwise unused on the home menu: open the most recently read
  // book directly (recentBooks is most-recent-first and already pruned of
  // files missing from the SD card). backPressSeen guards against the stale
  // release of the Back press that closed the previous activity.
  if (mappedInput.wasReleased(MappedInputManager::Button::Back) && backPressSeen && !recentBooks.empty()) {
    onSelectBook(recentBooks[0].path);
    return;
  }

  int tx = 0;
  int ty = 0;
  if (!recentBooks.empty() && mappedInput.wasScreenTouchDown(tx, ty) && tx >= 0 && tx < renderer.getScreenWidth() &&
      ty >= metrics.homeTopPadding && ty < metrics.homeTopPadding + metrics.homeCoverTileHeight) {
    if (selectorIndex != 0) {
      selectorIndex = 0;
      nextRecentCoverLoadAt = millis() + RECENT_COVER_LOAD_IDLE_MS;
      requestUpdate();
    }
    return;
  }

  if (!recentBooks.empty() &&
      mappedInput.wasTapInRect(0, metrics.homeTopPadding, renderer.getScreenWidth(), metrics.homeCoverTileHeight)) {
    selectorIndex = 0;
    activateSelection();
    return;
  }

  const int menuTop =
      getHomeContentOffset(metrics) + metrics.homeTopPadding + metrics.homeCoverTileHeight + metrics.homeMenuTopOffset;
  const int renderedMenuSelection =
      metrics.homeContinueReadingInMenu ? selectorIndex : selectorIndex - recentBooks.size();
  const int renderedMenuCount =
      menuCount - (metrics.homeContinueReadingInMenu ? 0 : static_cast<int>(recentBooks.size()));
  int menuRow = -1;
  const auto menuTouch = mappedInput.rowTouch(menuRow, menuTop, metrics.menuRowHeight + metrics.menuSpacing,
                                              renderedMenuCount, 0, INT32_MAX, metrics.menuRowHeight);
  if (menuTouch != MappedInputManager::RowTouch::None) {
    const int touchedIndex =
        metrics.homeContinueReadingInMenu ? menuRow : menuRow + static_cast<int>(recentBooks.size());
    if (menuTouch == MappedInputManager::RowTouch::Down) {
      if (selectorIndex != touchedIndex) {
        selectorIndex = touchedIndex;
        nextRecentCoverLoadAt = millis() + RECENT_COVER_LOAD_IDLE_MS;
        requestUpdate();
      }
    } else {
      selectorIndex = touchedIndex;
      activateSelection();
    }
    return;
  }

  if (firstRenderDone && !recentsLoaded && millis() >= nextRecentCoverLoadAt) {
    loadNextRecentCover(metrics.homeCoverHeight);
    nextRecentCoverLoadAt = millis() + RECENT_COVER_LOAD_INTERVAL_MS;
  }
}

void HomeActivity::render(RenderLock&& lock) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const int contentOffset = getHomeContentOffset(metrics);
  const Rect menuRect = getMenuRect(metrics, pageWidth);
  const int renderedSelectorIndex = selectorIndex;
#if defined(SSD1677_PROBE_DEBUG) && SSD1677_PROBE_DEBUG
  const unsigned long renderStart = millis();
  unsigned long afterClear = renderStart;
  unsigned long afterRestore = renderStart;
  unsigned long afterHeader = renderStart;
  unsigned long afterCover = renderStart;
  unsigned long afterMenu = renderStart;
#endif

  std::array<const char*, 6> menuItems{};
  std::array<UIIcon, 6> menuIcons{};
  int menuItemCount = 0;
  const auto addMenuItem = [&](const char* label, UIIcon icon) {
    menuItems[menuItemCount] = label;
    menuIcons[menuItemCount++] = icon;
  };
  if (metrics.homeContinueReadingInMenu && !recentBooks.empty()) {
    addMenuItem(tr(STR_CONTINUE_READING), Book);
  }
  addMenuItem(tr(STR_BROWSE_FILES), Folder);
  addMenuItem(tr(STR_MENU_RECENT_BOOKS), Recent);
  if (hasOpdsServers) {
    addMenuItem(tr(STR_OPDS_BROWSER), Library);
  }
  addMenuItem(tr(STR_FILE_TRANSFER), Transfer);
  addMenuItem(tr(STR_SETTINGS_TITLE), Settings);

  const int selectedMenuIndex = metrics.homeContinueReadingInMenu
                                    ? renderedSelectorIndex
                                    : renderedSelectorIndex - static_cast<int>(recentBooks.size());
  const bool menuOnlyPartialUpdate =
      decideHomeMenuUpdate(
          HomeMenuRenderState{lastRenderedMenuIndex, lastRenderedCoverSelected, lastRenderedRecentCount,
                              lastRenderedContinueInMenu, lastRenderedMenuItemCount},
          firstRenderDone, fullRedrawRequired, isCoverSelectionIndex(renderedSelectorIndex), selectedMenuIndex,
          static_cast<int>(recentBooks.size()), metrics.homeContinueReadingInMenu, menuItemCount)
          .menuOnlyPartial;
  bool coverOnlyPartialUpdate = canUseCoverOnlyPartialUpdate(lastRenderedSelectorIndex, renderedSelectorIndex);
#if defined(SSD1677_PROBE_DEBUG) && SSD1677_PROBE_DEBUG
  LOG_INF("HOME", "menu-update from=%d to=%d recent=%u first=%d full=%d cover=%d/%d partial=%d rows=%d",
          lastRenderedSelectorIndex, renderedSelectorIndex, static_cast<unsigned>(recentBooks.size()),
          firstRenderDone ? 1 : 0, fullRedrawRequired ? 1 : 0, isCoverSelectionIndex(lastRenderedSelectorIndex) ? 1 : 0,
          isCoverSelectionIndex(renderedSelectorIndex) ? 1 : 0, menuOnlyPartialUpdate ? 1 : 0,
          GUI.supportsHomeMenuRowUpdates() ? 1 : 0);
#endif
  int firstUpdatedMenuIndex = 0;
  int lastUpdatedMenuIndex = menuItemCount - 1;
  Rect coverDirtyRect;
  bool bufferRestored = false;

  if (coverOnlyPartialUpdate) {
    bufferRestored = coverBufferStored && restoreCoverBuffer();
    coverOnlyPartialUpdate = bufferRestored;
    if (coverOnlyPartialUpdate) {
      coverDirtyRect = GUI.drawHomeCoverSelectionUpdate(
          renderer, Rect{0, contentOffset + metrics.homeTopPadding, pageWidth, metrics.homeCoverTileHeight},
          recentBooks, lastRenderedSelectorIndex, renderedSelectorIndex);
      coverOnlyPartialUpdate = coverDirtyRect.width > 0 && coverDirtyRect.height > 0;
      if (coverOnlyPartialUpdate) {
        renderer.setPartialUpdateRect(coverDirtyRect.x, coverDirtyRect.y, coverDirtyRect.width, coverDirtyRect.height);
      }
    }
  }

  if (menuOnlyPartialUpdate) {
    // The previous row comes from the last completed render, not from the current
    // recentBooks size (HomeMenuUpdate.h explains the drift).
    const int previousMenuIndex = lastRenderedMenuIndex;
    const int currentMenuIndex = selectedMenuIndex;
    firstUpdatedMenuIndex = std::min(previousMenuIndex, currentMenuIndex);
    lastUpdatedMenuIndex = std::max(previousMenuIndex, currentMenuIndex);
    const Rect dirtyRect = GUI.getHomeMenuDirtyRect(menuRect, previousMenuIndex, currentMenuIndex);
    LOG_INF("HOME", "menu-dirty prev=%d cur=%d rows=%d..%d rect=%d,%d %dx%d selected=%d", previousMenuIndex,
            currentMenuIndex, firstUpdatedMenuIndex, lastUpdatedMenuIndex, dirtyRect.x, dirtyRect.y, dirtyRect.width,
            dirtyRect.height, selectedMenuIndex);
    // Clear and rebuild exactly the menu rows whose selected state changed.
    renderer.fillRect(dirtyRect.x, dirtyRect.y, dirtyRect.width, dirtyRect.height, false);
    renderer.setPartialUpdateRect(dirtyRect.x, dirtyRect.y, dirtyRect.width, dirtyRect.height);
  } else if (!coverOnlyPartialUpdate) {
    renderer.clearScreen();
  }
#if defined(SSD1677_PROBE_DEBUG) && SSD1677_PROBE_DEBUG
  afterClear = millis();
#endif

  if (!menuOnlyPartialUpdate && !coverOnlyPartialUpdate) {
    bufferRestored = coverBufferStored && restoreCoverBuffer();
#if defined(SSD1677_PROBE_DEBUG) && SSD1677_PROBE_DEBUG
    afterRestore = millis();
#endif

    GUI.drawHeader(renderer, Rect{0, contentOffset + metrics.topPadding, pageWidth, metrics.homeTopPadding},
                   metrics.homeContinueReadingInMenu && !recentBooks.empty() ? recentBooks[0].title.c_str() : nullptr);
#if defined(SSD1677_PROBE_DEBUG) && SSD1677_PROBE_DEBUG
    afterHeader = millis();
#endif

    // Record the tile rect so storeCoverBuffer (called from the theme) knows
    // which sub-region of the framebuffer to snapshot. ~16 KB in Portrait
    // instead of the 48 KB full framebuffer the previous bind captured.
    coverRectX = 0;
    coverRectY = contentOffset + metrics.homeTopPadding;
    coverRectW = pageWidth;
    coverRectH = metrics.homeCoverTileHeight;

    GUI.drawRecentBookCover(
        renderer, Rect{0, contentOffset + metrics.homeTopPadding, pageWidth, metrics.homeCoverTileHeight}, recentBooks,
        renderedSelectorIndex, coverRendered, coverBufferStored, bufferRestored,
        [this, &lock]() {
          if (lock.isStale() || !storeCoverBuffer()) return false;
          if (!lock.isStale()) return true;
          freeCoverBuffer();
          return false;
        },
        [&lock]() { return lock.isStale(); });
#if defined(SSD1677_PROBE_DEBUG) && SSD1677_PROBE_DEBUG

    afterCover = millis();
#endif
  }

  const auto menuLabel = [&menuItems](int index) { return menuItems[static_cast<size_t>(index)]; };
  const auto menuIcon = [&menuIcons](int index) { return menuIcons[static_cast<size_t>(index)]; };
  if (menuOnlyPartialUpdate && GUI.supportsHomeMenuRowUpdates()) {
    GUI.drawButtonMenuRange(renderer, menuRect, menuItemCount, selectedMenuIndex, menuLabel, menuIcon,
                            firstUpdatedMenuIndex, lastUpdatedMenuIndex);
  } else if (!coverOnlyPartialUpdate) {
    GUI.drawButtonMenu(renderer, menuRect, menuItemCount, selectedMenuIndex, menuLabel, menuIcon);
  }
#if defined(SSD1677_PROBE_DEBUG) && SSD1677_PROBE_DEBUG
  afterMenu = millis();
#endif

  if (!menuOnlyPartialUpdate && !coverOnlyPartialUpdate) {
    const auto labels = mappedInput.mapLabels(recentBooks.empty() ? "" : tr(STR_RESUME), tr(STR_SELECT), tr(STR_DIR_UP),
                                              tr(STR_DIR_DOWN));
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }
  if (lock.isStale()) {
    // Rendering may already have cleared or partially rebuilt the shared framebuffer.
    // The next request must not treat that unfinished image as a valid baseline for
    // a menu/cover window update, or stale boot/reader pixels can reach the panel.
    fullRedrawRequired = true;
    freeCoverBuffer();
    coverRendered = false;
    return;
  }

#if defined(SSD1677_PROBE_DEBUG) && SSD1677_PROBE_DEBUG
  if (!menuOnlyPartialUpdate && !coverOnlyPartialUpdate &&
      (isCoverSelectionIndex(lastRenderedSelectorIndex) || isCoverSelectionIndex(renderedSelectorIndex))) {
    const unsigned long afterHints = millis();
    LOG_INF("HOME", "cover-profile clear=%lu restore=%lu header=%lu cover=%lu menu=%lu hints=%lu total=%lu",
            afterClear - renderStart, afterRestore - afterClear, afterHeader - afterRestore, afterCover - afterHeader,
            afterMenu - afterCover, afterHints - afterMenu, afterHints - renderStart);
  }
  if (coverOnlyPartialUpdate) {
    LOG_INF("HOME", "cover-window logical=%d,%d %dx%d cpu=%lu", coverDirtyRect.x, coverDirtyRect.y,
            coverDirtyRect.width, coverDirtyRect.height, millis() - renderStart);
  }
#endif

  // Menu-only path uses setPartialUpdateRect + displayBuffer so dark mode still
  // takes the windowed dark redrive branch. The first complete home frame must
  // finish synchronously: partial navigation is only safe once the panel, not
  // just the shared framebuffer, has a known home-screen baseline.
  if (menuOnlyPartialUpdate || coverOnlyPartialUpdate) {
    renderer.displayBuffer();
  } else if (!firstRenderDone) {
    renderer.waitRefreshComplete();
    if (lock.isStale()) {
      fullRedrawRequired = true;
      freeCoverBuffer();
      coverRendered = false;
      return;
    }
    if (renderer.isDarkMode()) {
      renderer.displayBufferDarkRedrive();
    } else {
      renderer.displayBuffer();
    }
  } else if (renderer.isDarkMode()) {
    renderer.displayBufferDarkRedrive();
  } else {
    renderer.displayBufferAsync();
  }

  lastRenderedSelectorIndex = renderedSelectorIndex;
  // Record what this render actually left on screen so the next move clears the right row
  // even if recentBooks changes in between (HomeMenuUpdate.h).
  lastRenderedMenuIndex = selectedMenuIndex;
  lastRenderedCoverSelected = isCoverSelectionIndex(renderedSelectorIndex);
  lastRenderedRecentCount = static_cast<int>(recentBooks.size());
  lastRenderedContinueInMenu = metrics.homeContinueReadingInMenu;
  lastRenderedMenuItemCount = menuItemCount;
  fullRedrawRequired = false;

  firstRenderDone = true;
}

void HomeActivity::onSelectBook(const std::string& path) {
  activityManager.cancelCurrentRender();
  // Release the cover pipeline before the reader builds a section: leaving it pending kept
  // the heap pressed (JPG decode / cover snapshot) exactly when indexing needed it.
  stopRecentCoverPipeline();
  activityManager.goToReader(path);
}

void HomeActivity::onFileBrowserOpen() { activityManager.goToFileBrowser(); }

void HomeActivity::onRecentsOpen() { activityManager.goToRecentBooks(); }

void HomeActivity::onSettingsOpen() { activityManager.goToSettings(); }

void HomeActivity::onFileTransferOpen() { activityManager.goToFileTransfer(); }

void HomeActivity::onOpdsBrowserOpen() { activityManager.goToBrowser(); }
