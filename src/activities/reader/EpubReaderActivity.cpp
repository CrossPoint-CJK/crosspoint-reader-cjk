#include "EpubReaderActivity.h"

#include <Epub/Page.h>
#include <Epub/blocks/TextBlock.h>
#include <FontCacheManager.h>
#include <FontManager.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <HeapTrace.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <OomSafeNet.h>
#include <ReaderRuntimePolicy.h>
#include <SdCardFont.h>
#include <esp_system.h>

#include <algorithm>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>

#include "../../util/BookmarkFile.h"
#include "BookmarkEntry.h"
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "DictionaryWordSelectActivity.h"
#include "EpubReaderBookmarksActivity.h"
#include "EpubReaderChapterSelectionActivity.h"
#include "EpubReaderFootnotesActivity.h"
#include "EpubReaderPercentSelectionActivity.h"
#include "EpubReaderUtils.h"
#include "KOReaderCredentialStore.h"
#include "KOReaderSyncActivity.h"
#include "MappedInputManager.h"
#include "ProgressMapper.h"
#include "QrDisplayActivity.h"
#include "ReaderBuildTick.h"
#include "ReaderBuildWaitPolicy.h"
#include "ReaderUtils.h"
#include "RecentBooksStore.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookmarkUtil.h"
#include "util/ScreenshotUtil.h"

namespace {
// pagesPerRefresh now comes from SETTINGS.getRefreshFrequency()
// pages per minute, first item is 1 to prevent division by zero if accessed
constexpr int PAGE_TURN_RATES[] = {1, 1, 3, 6, 12};
constexpr float bookmarkProgressEpsilon = 0.0001f;

bool renderWasSuperseded(const void* context) {
  yield();
  return static_cast<const RenderLock*>(context)->isStale();
}

void appendCodepointUtf8(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

int clampPercent(int percent) {
  if (percent < 0) {
    return 0;
  }
  if (percent > 100) {
    return 100;
  }
  return percent;
}

// SD card folder finished books are moved into. Single source of truth for the path.
// constexpr ⇒ lives in flash .rodata, no DRAM cost.
constexpr char READ_FOLDER[] = "/read";

// True if path is inside READ_FOLDER (starts with "<READ_FOLDER>/"). Non-allocating so
// it is cheap to call from loop(), and avoids reintroducing a separate "/Read/" literal.
bool isInReadFolder(const std::string& path) {
  constexpr size_t n = sizeof(READ_FOLDER) - 1;  // length of "/Read" (excludes NUL)
  return path.size() > n && path.compare(0, n, READ_FOLDER) == 0 && path[n] == '/';
}

struct ProgressRange {
  float start;
  float end;
};

ProgressRange getPageProgressRange(const std::shared_ptr<Epub>& epub, const int spineIndex, const int page,
                                   const int pageCount) {
  if (pageCount <= 1) {
    return {epub->calculateProgress(spineIndex, 0.0f), epub->calculateProgress(spineIndex, 1.0f)};
  }

  const float step = 1.0f / static_cast<float>(pageCount - 1);
  const float anchor = std::clamp(static_cast<float>(page) * step, 0.0f, 1.0f);
  const float start = std::max(0.0f, anchor - (step * 0.5f));
  const float end = std::min(1.0f, anchor + (step * 0.5f));
  return {epub->calculateProgress(spineIndex, start), epub->calculateProgress(spineIndex, end)};
}

bool bookmarkMatchesProgress(const BookmarkEntry& bookmark, const int spineIndex, const int page, const int pageCount,
                             const ProgressRange& pageRange) {
  if (bookmark.computedSpineIndex == spineIndex && bookmark.computedChapterPageCount == pageCount &&
      bookmark.computedChapterProgress == page) {
    return true;
  }

  const float bookmarkProgress = std::clamp(bookmark.percentage, 0.0f, 1.0f);
  return bookmarkProgress + bookmarkProgressEpsilon >= pageRange.start &&
         bookmarkProgress - bookmarkProgressEpsilon <= pageRange.end;
}

// Pick a non-colliding destination path inside /Read/ for a finished book.
// Mirrors the suffixing scheme used elsewhere: "name.epub" -> "name (2).epub", etc.
std::string buildReadFolderDestination(const std::string& srcPath) {
  const size_t lastSlash = srcPath.rfind('/');
  const std::string filename = (lastSlash != std::string::npos) ? srcPath.substr(lastSlash + 1) : srcPath;

  Storage.mkdir(READ_FOLDER);
  std::string dstPath = std::string(READ_FOLDER) + "/" + filename;
  if (!Storage.exists(dstPath.c_str())) {
    return dstPath;
  }

  const size_t dotPos = filename.rfind('.');
  const std::string base = (dotPos != std::string::npos) ? filename.substr(0, dotPos) : filename;
  const std::string ext = (dotPos != std::string::npos) ? filename.substr(dotPos) : "";
  int suffix = 2;
  do {
    dstPath = std::string(READ_FOLDER) + "/" + base + " (" + std::to_string(suffix) + ")" + ext;
    suffix++;
  } while (Storage.exists(dstPath.c_str()) && suffix < 100);
  return dstPath;
}

// Relocate a finished book and its cache dir into /read/, keep it in recents by
// repointing its entry to the new path, and repoint the resume pointer too.
// On rename failure: LOG_ERR and leave everything in place (no UI alert subsystem here).
void moveFinishedBookToReadFolder(const std::string& srcPath, const std::string& dstPath,
                                  const std::string& oldCachePath) {
  LOG_INF("ERS", "Moving finished epub: %s -> %s", srcPath.c_str(), dstPath.c_str());
  if (!Storage.rename(srcPath.c_str(), dstPath.c_str())) {
    LOG_ERR("ERS", "Failed to move finished book to '/Read' folder");
    return;
  }

  // Cache dir is keyed by hash of the epub path (see Epub ctor), so it must be re-keyed.
  const std::string newCachePath = "/.crosspoint/epub_" + std::to_string(std::hash<std::string>{}(dstPath));
  if (!oldCachePath.empty() && Storage.exists(oldCachePath.c_str())) {
    if (!Storage.rename(oldCachePath.c_str(), newCachePath.c_str())) {
      LOG_ERR("ERS", "Failed to rename cache dir %s -> %s (non-fatal)", oldCachePath.c_str(), newCachePath.c_str());
    } else {
      EpubReaderUtils::repointQueuedProgressSave(oldCachePath, newCachePath);
    }
  }

  // Keep the book in recents (crossink behavior): repoint the entry to its new
  // location instead of dropping it. updatePath persists on success.
  RECENT_BOOKS.updatePath(srcPath, dstPath, oldCachePath, newCachePath);
  if (APP_STATE.openEpubPath == srcPath) {
    APP_STATE.openEpubPath = dstPath;
    activityManager.queueAppStateSave();
  }
}

}  // namespace

void EpubReaderActivity::onEnter() {
  // A new reader session starts from a clean displayed total (see DisplayPageTotal).
  displayPageTotal_.reset();
  HeapTrace::mark("reader-enter");
  Activity::onEnter();

  if (!epub) {
    return;
  }

  ImageBlock::clearSessionRenderFailures();
  // Lazy image extraction: section builds only header-probe images, so the first
  // render of an image page pulls the file out of the EPUB through this hook.
  ImageBlock::setExtractor(epub.get(), [](void* ctx, const char* src, const char* dest) {
    return static_cast<Epub*>(ctx)->extractItemToFile(src, dest);
  });

  // Configure screen orientation based on settings
  // NOTE: This affects layout math and must be applied before any render calls.
  ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);

  epub->setupCacheDir();

  HalFile f;
  if (Storage.openFileForRead("ERS", epub->getCachePath() + "/progress.bin", f)) {
    uint8_t data[6];
    int dataSize = f.read(data, 6);
    if (dataSize == 4 || dataSize == 6) {
      currentSpineIndex = data[0] + (data[1] << 8);
      nextPageNumber = data[2] + (data[3] << 8);
      if (nextPageNumber == UINT16_MAX) {
        // UINT16_MAX is an in-memory navigation sentinel for "open previous
        // chapter on its last page". It should never be treated as persisted
        // resume state after sleep or reopen.
        LOG_DBG("ERS", "Ignoring stale last-page sentinel from progress cache");
        nextPageNumber = 0;
      }
      cachedSpineIndex = currentSpineIndex;
      LOG_DBG("ERS", "Loaded cache: %d, %d", currentSpineIndex, nextPageNumber);
    }
    if (dataSize == 6) {
      cachedChapterTotalPageCount = data[4] + (data[5] << 8);
    }
  }
  // We may want a better condition to detect if we are opening for the first time.
  // This will trigger if the book is re-opened at Chapter 0.
  if (currentSpineIndex == 0) {
    int textSpineIndex = epub->getSpineIndexForTextReference();
    if (textSpineIndex != 0) {
      currentSpineIndex = textSpineIndex;
      LOG_DBG("ERS", "Opened for first time, navigating to text reference at index %d", textSpineIndex);
    }
  }

  // Save current epub as last opened epub and add to recent books
  APP_STATE.openEpubPath = epub->getPath();
  activityManager.queueAppStateSave();
  RECENT_BOOKS.addBook(epub->getPath(), epub->getTitle(), epub->getAuthor(), epub->getThumbBmpPath());

  loadCachedBookmarks();
  lastReaderInputMs = millis();

  // Trigger first update
  requestUpdate();
}

void EpubReaderActivity::onExit() {
  Activity::onExit();

  // The extractor holds a raw pointer to this activity's epub; drop it before
  // the activity (and the shared_ptr) goes away.
  ImageBlock::setExtractor(nullptr, nullptr);

  // Reset orientation back to portrait for the rest of the UI
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);

  APP_STATE.readerActivityLoadCount = 0;
  activityManager.queueAppStateSave();

  // Leaving mid-footnote loses the in-RAM return stack on deep sleep; persist the
  // pre-footnote position so the book reopens at the link origin, not the footnote.
  // The snapshot outlives this activity and is written only after the UI is idle.
  if (footnoteDepth > 0 && epub) {
    const SavedPosition& origin = savedPositions[0];
    EpubReaderUtils::queueProgressSave(epub->getCachePath(), origin.spineIndex, origin.pageNumber, 0);
  } else {
    // Do not lose a page turn whose render was superseded by an immediate Back
    // or Home action. This remains an in-memory snapshot while onExit holds
    // RenderLock, so the activity transition stays responsive.
    queueProgressSave();
  }

  if (section && section->isBuilding()) {
    const uint32_t suspendStartedMs = millis();
    section->suspendBuild();
    LOG_DBG("ERS", "Section build suspended on exit in %u ms", millis() - suspendStartedMs);
  }
  resetSection();
  if (pendingReadFolderMove && epub) {
    const std::string srcPath = epub->getPath();
    const std::string oldCachePath = epub->getCachePath();
    const std::string dstPath = buildReadFolderDestination(srcPath);
    epub.reset();  // release the Epub (and any open handles) before renaming on the SD card
    moveFinishedBookToReadFolder(srcPath, dstPath, oldCachePath);
  } else {
    epub.reset();
  }
}

int EpubReaderActivity::liveTotalPages() const {
  if (!section) return cachedChapterTotalPageCount;
  // "No active build" is not "complete": an old partial is readable and its extension build
  // starts later, so the live value must be the same extrapolated estimate the rest of the
  // reader uses, not the watermark pageCount.
  return static_cast<int>(section->estimatedTotalPages());
}

int EpubReaderActivity::displayTotalPages() const {
  if (!section) return cachedChapterTotalPageCount;
  const bool building = section->isBuilding();
  // The exact count only exists for a finished, non-partial section; a partial keeps the
  // frozen estimate until its extension build actually completes.
  const bool exact = !building && !section->isPartial();
  const int estimated = section->estimatedTotalPages();
  const int real = static_cast<int>(section->pageCount);
  const int shown = displayPageTotal_.resolve(!exact, currentSpineIndex, estimated, real);
#ifdef ENABLE_SERIAL_LOG
  // Proof for the device log that the shown total is constant across page turns.
  LOG_INF("TOT", "spine=%d building=%d estimated=%d real=%d shown=%d", currentSpineIndex, building ? 1 : 0, estimated,
          real, shown);
#endif
  return shown;
}

void EpubReaderActivity::openReaderMenu() {
  prioritizeNextReaderRender();
  int currentPage = section ? section->currentPage + 1 : 0;
  const int totalPages = section ? displayTotalPages() : 0;
  // Clamp exactly like the footer so the menu and the footer cannot disagree after a page
  // index is rebased.
  if (currentPage < 0) currentPage = 0;
  if (totalPages > 0 && currentPage > totalPages) currentPage = totalPages;
  if (totalPages == 0 && currentPage > 0) currentPage = 0;
  float bookProgress = 0.0f;
  // Same denominator as the "n/m" shown next to it: the frozen total. Using the live
  // estimate here made the percentage move while the page count stayed put.
  if (epub->getBookSize() > 0 && section && totalPages > 0) {
    const float chapterProgress = static_cast<float>(currentPage) / static_cast<float>(totalPages);
    bookProgress = epub->calculateProgress(currentSpineIndex, chapterProgress) * 100.0f;
  }
  const int bookProgressPercent = clampPercent(static_cast<int>(bookProgress + 0.5f));
  startActivityForResult(std::make_unique<EpubReaderMenuActivity>(
                             renderer, mappedInput, epub->getTitle(), currentPage, totalPages, bookProgressPercent,
                             SETTINGS.orientation, !currentPageFootnotes.empty(), !cachedBookmarks.empty()),
                         [this](const ActivityResult& result) {
                           // The reader is about to become visible again, either directly or
                           // after a child activity opened from this menu.
                           prioritizeNextReaderRender();
                           // Always apply orientation change even if the menu was cancelled
                           const auto& menu = std::get<MenuResult>(result.data);
                           applyOrientation(menu.orientation);
                           toggleAutoPageTurn(menu.pageTurnOption);
                           if (!result.isCancelled) {
                             onReaderMenuConfirm(static_cast<EpubReaderMenuActivity::MenuAction>(menu.action));
                           }
                         });
}

bool EpubReaderActivity::buildTickHeapGate() {
  const size_t freeHeap = ESP.getFreeHeap();
  const size_t maxBlock = ESP.getMaxAllocHeap();
  // Below the floors: just wait. The tick is deferrable — page-turn transients
  // free up between turns and the tick retries every loop pass. Track the
  // paused state so skipLoopDelay() stops pinning the CPU at full speed while
  // no build work is actually happening (the gate can stay closed for a long
  // stretch if the retained build context itself holds the heap down).
  buildHeapPaused = freeHeap < BACKGROUND_BUILD_MIN_FREE_HEAP || maxBlock < BACKGROUND_BUILD_MIN_MAX_ALLOC;
  return !buildHeapPaused;
}

bool EpubReaderActivity::resolvePendingAnchor() {
  if (pendingAnchor.empty() || !section) {
    return false;
  }

  const auto page = section->findAnchor(pendingAnchor);
  if (!page) {
    if (section->isBuildComplete()) {
      LOG_DBG("ERS", "Anchor '%s' not found in section %d", pendingAnchor.c_str(), currentSpineIndex);
      pendingAnchor.clear();
    }
    return false;
  }

  section->currentPage = *page;
  LOG_DBG("ERS", "Resolved anchor '%s' to page %d", pendingAnchor.c_str(), *page);
  pendingAnchor.clear();
  return true;
}

bool EpubReaderActivity::resolvePendingResumePage() {
  if (!pendingResumePage || !section) {
    return false;
  }

  int targetPage = *pendingResumePage;
  if (targetPage >= static_cast<int>(section->pageCount)) {
    if (section->isBuilding()) {
      return false;
    }
    if (section->pageCount == 0) {
      pendingResumePage.reset();
      return false;
    }
    targetPage = section->pageCount - 1;
  }

  section->currentPage = targetPage;
  pendingResumePage.reset();
  fallbackPaintedFor = -1;
  waitingForCurrentPage.store(false, std::memory_order_release);
  LOG_DBG("ERS", "Saved resume page is available: %d", targetPage);
  return true;
}

void EpubReaderActivity::resetSection() {
  waitingForCurrentPage.store(false, std::memory_order_release);
  pendingResumePage.reset();
  fallbackPaintedFor = -1;
  section.reset();
}

// How many times a transient section build failure is retried before the reader gives up
// and shows the indexing error. A drained heap or an SD glitch usually clears on a retry.
static constexpr int kMaxSectionBuildRetries = 2;

void EpubReaderActivity::runDeferredReaderWork() {
  const unsigned long now = millis();
  const bool waiting = waitingForCurrentPage.load(std::memory_order_acquire);
  if (!waiting && now - lastReaderInputMs < IDLE_READER_WORK_DELAY_MS) {
    return;
  }

  // The heap floor protects speculative indexing only. A page or anchor the
  // reader is actively waiting for must keep using the same foreground path
  // render() historically used; otherwise a retained build context below the
  // floor can leave a page turn paused indefinitely.
  if (waiting) {
    buildHeapPaused = false;
  }

  // Lazily resume a partial's extension build once the reader nears its watermark. Far from
  // it the rebuild is all cost (whole-chapter re-layout from page 0) and no benefit this
  // session, so reopening a partial deliberately does NOT start it (see the deferral in
  // render()); crossing this margin is the signal that the reader will actually need pages
  // past the watermark soon. Only resume when the source HTML is already cached: startBuild()
  // otherwise inflates a whole EPUB item synchronously, which is unsuitable for deferred work.
  // Uses the last render's viewport so pagination matches the partial being extended.
  if (section && !section->isBuilding() && section->isPartial() && section->hasHtmlCache() && !RenderLock::peek() &&
      buildViewportWidth > 0 && !partialRebuildStartFailed &&
      (waiting || section->currentPage + PARTIAL_REBUILD_START_MARGIN >= static_cast<int>(section->pageCount))) {
    RenderLock lock(false, true);
    if (!lock.locked()) return;
    // Reuse the last render's viewport so the extension paginates identically to the partial.
    const ReaderRenderSpec buildSpec = SETTINGS.readerRenderSpec(buildViewportWidth, buildViewportHeight);
    const auto startResult = section->startBuild(buildSpec, {}, [&lock] { return lock.isStale(); });
    if (startResult == Section::StartBuildResult::Cancelled || lock.isStale()) {
      return;
    }
    if (startResult != Section::StartBuildResult::Started) {
      // Not fatal: the partial keeps serving its pages; crossing the watermark falls back to
      // the blocking extension in render(). Don't retry every tick.
      partialRebuildStartFailed = true;
      LOG_ERR("ERS", "Failed to start deferred partial extension build");
    } else {
      LOG_DBG("ERS", "Reader near partial watermark (%d/%d), resuming extension build", section->currentPage,
              section->pageCount);
    }
  }

  // Drive any in-progress incremental section build forward, off the page-turn critical path,
  // but only within a small window ahead of the reader: an unbounded build monopolized the
  // RenderLock and locked out page turns. The build follows the reader instead. Existing
  // partial caches from earlier firmware remain readable, but navigation never writes one.
  // While extending a partial (rebuild from a previous session), pageCount is pinned at the
  // partial's watermark until the build catches up, so the window check would wrongly read
  // "far enough ahead" and stall the build at 0 pages -- then the first turn past the
  // watermark re-parses the whole chapter synchronously. Keep ticking until it finalizes.
  if (section && section->isBuilding() && !RenderLock::peek() &&
      (waiting || section->isPartial() ||
       static_cast<int>(section->pageCount) < section->currentPage + BUILD_WINDOW_AHEAD) &&
      now - lastBackgroundBuildMs >= (waiting ? FOREGROUND_BUILD_INTERVAL_MS : BACKGROUND_BUILD_INTERVAL_MS) &&
      (waiting || buildTickHeapGate())) {
    RenderLock lock(false, true);
    if (!lock.locked()) return;
    // Re-check under the lock: render() (which also holds the RenderLock) may have finalized the
    // build between the outer isBuilding() check and acquiring the lock here, in which case
    // buildSomeMore() would fail and wrongly reset the section. The heap gate must be re-read
    // too: a render that won the lock race can expand retained glyph buffers, invalidating the
    // pre-lock heap reading. cppcheck can't see the cross-task mutation, so it flags this as
    // always true.
    // cppcheck-suppress knownConditionTrueFalse
    if (section->isBuilding() && (waiting || buildTickHeapGate())) {
      lastBackgroundBuildMs = now;
      // Image tags can appear in any parser slice, not only startBuild(). Header probing
      // uses a streaming ZIP inflate (~43 KB state + window), so lend the framebuffer
      // for each bounded layout slice. The e-ink panel retains the currently displayed
      // page while the storage is lent, and requestUpdate() redraws when a target arrives.
      GfxRenderer::FrameBufferLoan loan(renderer);
      ReaderBuildTickInput tick;
      tick.building = true;
      tick.waiting = waiting;
      tick.heapOk = true;  // gated above
      tick.targetPending = waiting || !pendingAnchor.empty();
      tick.anchorPending = !pendingAnchor.empty();
      tick.targetPage = pendingResumePage ? static_cast<int>(*pendingResumePage) : section->currentPage;
      tick.alreadyPainted = pendingResumePage && tick.targetPage == fallbackPaintedFor;
      tick.displayedPage = lastPaintedPage;
      tick.pageCount = static_cast<int>(section->pageCount);
      tick.foregroundPages = BUILD_PAGES_PER_CHUNK;
      tick.foregroundParseSteps = FOREGROUND_BUILD_PARSE_STEPS_PER_TICK;
      tick.foregroundParseBytes = FOREGROUND_BUILD_PARSE_BYTES_PER_TICK;
      tick.backgroundPages = BACKGROUND_BUILD_PAGES_PER_TICK;
      tick.backgroundParseSteps = BACKGROUND_BUILD_PARSE_STEPS_PER_TICK;
      tick.backgroundParseBytes = BACKGROUND_BUILD_PARSE_BYTES_PER_TICK;
      Section::BuildResult buildResult = Section::BuildResult::Progressed;
      runReaderBuildTick(
          planReaderBuildTick(tick),
          [&](const int page) {
            // Repaint the freshest usable page before laying out more; the wanted page stays pending
            // unless it is exactly the page being painted.
            if (pendingResumePage && static_cast<int>(*pendingResumePage) == page) {
              pendingResumePage.reset();
            } else if (page != section->currentPage) {
              pendingResumePage = static_cast<uint16_t>(section->currentPage);
            }
            section->currentPage = page;
            lastPaintedPage = page;
            lastRenderedSpine = currentSpineIndex;
            fallbackPaintedFor = pendingResumePage ? static_cast<int>(*pendingResumePage) : page;
            prioritizeNextReaderRender();
            requestUpdate();
          },
          [&](const int pages, const int parseSteps, const size_t parseBytes) {
            buildResult = section->buildSomeMore(pages, parseSteps, parseBytes, [&lock] { return lock.isStale(); });
            return buildResult == Section::BuildResult::Progressed || buildResult == Section::BuildResult::Completed;
          },
          [&] {
            // Consume the pages this slice unlocked: serve a reached anchor/resume page and release
            // the foreground wait once the target is available or the build finished.
            if (section->isBuildComplete()) sectionBuildRetryCount_ = 0;
            const bool anchorResolved = resolvePendingAnchor();
            const bool resumeResolved = resolvePendingResumePage();
            const bool pageAvailable = section->currentPage >= 0 && section->currentPage < section->pageCount;
            const bool targetAvailable = !pendingResumePage && pendingAnchor.empty() && pageAvailable;
            if (waiting && (targetAvailable || section->isBuildComplete())) {
              waitingForCurrentPage.store(false, std::memory_order_release);
              prioritizeNextReaderRender();
              requestUpdate();
            }
            if ((section->isBuildComplete() && applyDeferredReposition()) || anchorResolved || resumeResolved) {
              // The chapter re-paginated since the saved progress (settings changed): we now know the
              // real page count, so re-render at the remapped page. No-op for an unchanged resume.
              requestUpdate();
            }
          });
      if (buildResult == Section::BuildResult::Cancelled || lock.isStale()) {
        return;
      }
      if (buildResult == Section::BuildResult::Failed) {
        const auto site = section->lastBuildFailSite();
        LOG_ERR("ERS", "Background section build failed site=%s", section_build::name(site));
        if (section_build::isRetryable(site) && sectionBuildRetryCount_ < kMaxSectionBuildRetries &&
            buildViewportWidth > 0) {
          ++sectionBuildRetryCount_;
          section->discardBuild();
          const ReaderRenderSpec retrySpec = SETTINGS.readerRenderSpec(buildViewportWidth, buildViewportHeight);
          GfxRenderer::FrameBufferLoan loan(renderer);
          if (section->startBuild(retrySpec, {}, [&lock] { return lock.isStale(); }) ==
              Section::StartBuildResult::Started) {
            LOG_ERR("ERS", "Restarted section build after retryable failure (attempt %u)",
                    static_cast<unsigned>(sectionBuildRetryCount_));
            requestUpdate();
            return;
          }
        }
        resetSection();
        requestUpdate();
      }
    }
  }

  // Idle SD-font prefetch performs synchronous SD reads on the caller. Keep it
  // off X4, where this loop also owns synchronous button sampling: otherwise
  // an input arriving during prefetch cannot be observed until the whole page
  // font batch finishes, making otherwise identical page turns feel erratic.
  // X4 still batch-prewarms the requested page on the render task below.
  if (gpio.deviceIsX3() && section && !section->isBuilding() && !waiting && !RenderLock::peek() &&
      ReaderRuntime::classifyReaderMemory(ESP.getFreeHeap()) != ReaderRuntime::MemoryDecision::Stop) {
    const int fontId = SETTINGS.getReaderFontId();
    if (renderer.isSdCardFont(fontId) && section->currentPage >= 0 &&
        section->currentPage + 1 < static_cast<int>(section->pageCount) &&
        (section->currentPage + 1 != lastPrefetchedNextPage || fontId != lastPrefetchedFontId)) {
      RenderLock lock(false, true);
      if (!lock.locked()) return;
      // Re-check under the lock: a page turn or render may have landed between the outer
      // peek() and acquiring the lock here.
      if (section->isBuilding() || section->currentPage + 1 >= static_cast<int>(section->pageCount) || lock.isStale()) {
        return;
      }
      const int nextPage = section->currentPage + 1;
      auto next = section->loadPage(nextPage);
      if (!next || lock.isStale()) {
        return;
      }
      std::vector<uint32_t> codepoints;
      const PageRenderCancellation cancellation{renderWasSuperseded, &lock};
      if (!next->collectCodepoints(codepoints, SdCardFont::MAX_PAGE_GLYPHS, &cancellation) || lock.isStale()) {
        return;
      }
      if (codepoints.empty()) {
        lastPrefetchedNextPage = nextPage;
        lastPrefetchedFontId = fontId;
        return;
      }
      // Re-encode to UTF-8 and run the standard prewarm path (dedup/sort/ligature/replacement
      // glyph + cancellation) exactly as the real turn's endScanAndPrewarm does, so the next
      // turn's subset-check hits on every glyph. All four styles: resolveStyleMask trims to
      // the font's present styles.
      std::string utf8Text;
      utf8Text.reserve(codepoints.size() * 3);
      for (const uint32_t cp : codepoints) {
        appendCodepointUtf8(utf8Text, cp);
      }
      if (auto* fcm = renderer.getFontCacheManager()) {
        if (fcm->prewarmCache(fontId, utf8Text.c_str(), 0x0F, renderWasSuperseded, &lock)) {
          lastPrefetchedNextPage = nextPage;
          lastPrefetchedFontId = fontId;
          LOG_DBG("ERS", "Idle-prewarmed next page %d (%u codepoints) for SD font %d", nextPage,
                  static_cast<unsigned>(codepoints.size()), fontId);
        }
      }
    }
  }
}

void EpubReaderActivity::openDictionaryWordSelect() {
  if (SETTINGS.dictionaryName[0] == '\0') {
    prioritizeNextReaderRender();
    showDictionaryMessage = true;
    dictionaryMessageTime = millis();
    requestUpdate();
    return;
  }
  if (!section) return;
  auto page = section->loadPage(section->currentPage);
  if (!page) return;

  // Word geometry must match render(): viewable-area margins plus screen margin.
  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  orientedMarginTop += SETTINGS.screenMargin;
  orientedMarginLeft += SETTINGS.screenMargin;

  startActivityForResult(std::make_unique<DictionaryWordSelectActivity>(renderer, mappedInput, std::move(page),
                                                                        orientedMarginLeft, orientedMarginTop),
                         [this](const ActivityResult&) {
                           prioritizeNextReaderRender();
                           requestUpdate();
                         });
}

void EpubReaderActivity::loop() {
  if (!epub) {
    // Should never happen
    finish();
    return;
  }

  // End-of-Book screen reached (currentSpineIndex == spine count) means the book is
  // finished. Two independent finished-book features key off this same condition.
  const bool atEndOfBook = currentSpineIndex > 0 && currentSpineIndex >= epub->getSpineItemsCount();

  // Drop this book from the Recent Books list; if the reader then pages back into the book,
  // re-add it. So removal only sticks if the reader leaves while still on the End-of-Book
  // screen. Acts only on the transition (guarded by recentsEntryRemoved) — no per-frame writes.
  if (SETTINGS.removeReadBooksFromRecents) {
    if (atEndOfBook && !recentsEntryRemoved) {
      // Only treat the book as "removed by us" if it was actually in the list, so the
      // re-add branch below doesn't insert a book the feature never removed.
      recentsEntryRemoved = RECENT_BOOKS.removeByPath(epub->getPath());
    } else if (!atEndOfBook && recentsEntryRemoved) {
      // Re-add (goes to front of the list via addBook — accepted ordering side effect).
      RECENT_BOOKS.addBook(epub->getPath(), epub->getTitle(), epub->getAuthor(), epub->getThumbBmpPath());
      recentsEntryRemoved = false;
    }
  }

  // Arm the move here so ANY exit path (Back, Home, file browser) relocates the book into
  // /Read/ in onExit(); paging back off the end screen disarms it (book not actually
  // finished). If removeReadBooksFromRecents also fired, RecentBooksStore::updatePath in the
  // move path becomes a safe no-op since the entry was already removed.
  if (atEndOfBook) {
    pendingReadFolderMove = SETTINGS.moveFinishedToReadFolder && !isInReadFolder(epub->getPath());
  } else {
    pendingReadFolderMove = false;
  }

  const auto touch = ReaderUtils::detectTouchPageTurn(renderer, mappedInput);
  const bool inputActive = mappedInput.wasAnyPressed() || mappedInput.wasAnyReleased() ||
                           mappedInput.isPressed(MappedInputManager::Button::Back) ||
                           mappedInput.isPressed(MappedInputManager::Button::Confirm) ||
                           mappedInput.isPressed(MappedInputManager::Button::Left) ||
                           mappedInput.isPressed(MappedInputManager::Button::Right) ||
                           mappedInput.isPressed(MappedInputManager::Button::PageBack) ||
                           mappedInput.isPressed(MappedInputManager::Button::PageForward) ||
                           mappedInput.isPressed(MappedInputManager::Button::Power) || gpio.wasTouchActivity() ||
                           touch.prev || touch.next;
  if (inputActive) {
    lastReaderInputMs = millis();
    if (!readerInputActive) {
      // Page turns and reader navigation normally run on release, but a page
      // render can already be holding RenderLock when the user presses. Cancel
      // it at the input edge so menu, Back, and the following page turn only
      // wait for the current safe cancellation point.
      activityManager.cancelCurrentRender();
      readerInputActive = true;
    }
  } else {
    readerInputActive = false;
  }

  if (automaticPageTurnActive) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
        mappedInput.wasReleased(MappedInputManager::Button::Back) || ReaderUtils::isTouchMenuGesture(mappedInput)) {
      automaticPageTurnActive = false;
      // updates chapter title space to indicate page turn disabled
      requestUpdate();
      return;
    }

    if (!section) {
      requestUpdate();
      return;
    }

    // Skips page turn if renderingMutex is busy
    if (RenderLock::peek()) {
      lastPageTurnTime = millis();
      return;
    }

    if ((millis() - lastPageTurnTime) >= pageTurnDuration) {
      pageTurn(true);
      return;
    }
  }

  if (showBookmarkMessage && (millis() - bookmarkMessageTime) >= ReaderUtils::BOOKMARK_MESSAGE_DURATION_MS) {
    showBookmarkMessage = false;
    prioritizeNextReaderRender();
    requestUpdate();
  }

  if (showDictionaryMessage && (millis() - dictionaryMessageTime) >= ReaderUtils::BOOKMARK_MESSAGE_DURATION_MS) {
    showDictionaryMessage = false;
    prioritizeNextReaderRender();
    requestUpdate();
  }

  // While the end screen suggestion menu is showing it owns Confirm/Back/navigation
  // input. Anything it doesn't handle (e.g. long-press Back to the file browser) falls
  // through to the regular handlers below; page turns are absorbed by the end-of-book
  // block. A Confirm release after a long-press function (bookmark/sync) fired is left
  // to the regular Confirm handler below, which consumes it via ignoreNextConfirmRelease.
  if (atEndOfBook && endOfBookOptions.menuActive() &&
      !(ignoreNextConfirmRelease && mappedInput.wasReleased(MappedInputManager::Button::Confirm))) {
    std::string openPath;
    switch (endOfBookOptions.handleMenuInput(mappedInput, &openPath)) {
      case EndOfBookOptions::Action::OpenBook:
        activityManager.goToReader(openPath);
        return;
      case EndOfBookOptions::Action::GoHome:
        onGoHome();
        return;
      case EndOfBookOptions::Action::LastPage:
        currentSpineIndex = std::max(epub->getSpineItemsCount() - 1, 0);
        nextPageNumber = 0;
        pendingPageJump = std::numeric_limits<uint16_t>::max();
        prioritizeNextReaderRender();
        requestUpdate();
        return;
      case EndOfBookOptions::Action::Redraw:
        requestUpdate();
        return;
      case EndOfBookOptions::Action::None:
        break;
    }
  }

  // Enter reader menu activity on short-press Confirm or a downward swipe from the top edge. A long-press
  // that fired a bound function (bookmark or KOReader sync) sets ignoreNextConfirmRelease so the release
  // following the hold does not also open the menu.
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || ReaderUtils::isTouchMenuGesture(mappedInput)) {
    if (ignoreNextConfirmRelease) {
      ignoreNextConfirmRelease = false;
    } else {
      openReaderMenu();
      return;
    }
  }

  // Long-press Confirm runs the user-selected function (SETTINGS.longPressMenuFunction).
  if (mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
    switch (SETTINGS.longPressMenuFunction) {
      case CrossPointSettings::LP_MENU_BOOKMARK:
        // Hold ~0.4s drops a bookmark at the current page.
        if (mappedInput.getHeldTime() >= ReaderUtils::BOOKMARK_HOLD_MS && !showBookmarkMessage) {
          addBookmark();
          showBookmarkMessage = true;
          ignoreNextConfirmRelease = true;  // Prevent accidental menu open after adding bookmark
          bookmarkMessageTime = millis();
          requestUpdate();
        }
        break;
      case CrossPointSettings::LP_MENU_KOSYNC:
        // Hold ~1s launches KOReader sync. If sync can't run (no credentials stored), fall
        // through so the normal Confirm-release still opens the reader menu.
        if (mappedInput.getHeldTime() >= ReaderUtils::GO_HOME_MS) {
          if (launchKOReaderSync()) {
            ignoreNextConfirmRelease = true;  // sync launched or error shown; suppress menu open
            return;
          }
        }
        break;
      case CrossPointSettings::LP_MENU_DICTIONARY:
        // Hold ~0.4s starts dictionary word selection on the current page.
        if (mappedInput.getHeldTime() >= ReaderUtils::BOOKMARK_HOLD_MS && !showDictionaryMessage) {
          ignoreNextConfirmRelease = true;  // Prevent menu open on the release that follows
          openDictionaryWordSelect();
          return;
        }
        break;
      case CrossPointSettings::LP_MENU_DISABLED:
      default:
        break;
    }
  }

  // Short press Back restores position when viewing a footnote (takes priority over navigation)
  if (footnoteDepth > 0 && mappedInput.wasReleased(MappedInputManager::Button::Back) &&
      mappedInput.getHeldTime() < ReaderUtils::GO_BACK_OR_HOME_MS) {
    restoreSavedPosition();
    return;
  }

  if (ReaderUtils::handleBackNavigation(mappedInput, activityManager, epub ? epub->getPath().c_str() : "",
                                        {this, [](void* ctx) { static_cast<EpubReaderActivity*>(ctx)->onGoHome(); }})) {
    return;
  }

  // auto [prevTriggered, nextTriggered] = ReaderUtils::detectPageTurn(mappedInput);

  // Handle short power button press for footnotes
  if (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FOOTNOTES &&
      mappedInput.wasReleased(MappedInputManager::Button::Power) &&
      !mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    if (footnoteDepth > 0) {
      restoreSavedPosition();
    } else {
      if (currentPageFootnotes.size() == 1) {
        navigateToHref(currentPageFootnotes[0].href, true);
      } else if (currentPageFootnotes.size() > 1) {
        startActivityForResult(
            std::make_unique<EpubReaderFootnotesActivity>(renderer, mappedInput, currentPageFootnotes),
            [this](const ActivityResult& result) {
              if (!result.isCancelled) {
                const auto& footnoteResult = std::get<FootnoteResult>(result.data);
                navigateToHref(footnoteResult.href, true);
              } else {
                prioritizeNextReaderRender();
              }
              requestUpdate();
            });
      }
    }
    return;
  }

  auto [prevTriggered, nextTriggered, fromTilt] = ReaderUtils::detectPageTurn(mappedInput);
  prevTriggered = prevTriggered || touch.prev;
  nextTriggered = nextTriggered || touch.next;
  if (!prevTriggered && !nextTriggered) {
    if (!inputActive) {
      runDeferredReaderWork();
    }
    return;
  }

  // At end of the book with no suggestion menu, forward button goes home and back
  // button returns to last page
  if (currentSpineIndex > 0 && currentSpineIndex >= epub->getSpineItemsCount()) {
    if (endOfBookOptions.menuActive()) {
      // Selection movement was handled above; absorb leftover page-turn triggers so
      // e.g. "previous" at the top of the list doesn't jump back into the book
      return;
    }
    if (nextTriggered) {
      onGoHome();
    } else {
      currentSpineIndex = epub->getSpineItemsCount() - 1;
      nextPageNumber = 0;
      pendingPageJump = std::numeric_limits<uint16_t>::max();
      requestUpdate();
    }
    return;
  }

  const unsigned long heldMs = (touch.prev || touch.next) ? touch.heldMs : mappedInput.getHeldTime();
  const bool longPress = !fromTilt && heldMs > ReaderUtils::SKIP_HOLD_MS;

  // Don't skip chapter after screenshot
  if (gpio.wasReleased(HalGPIO::BTN_POWER) && gpio.wasReleased(HalGPIO::BTN_DOWN)) {
    return;
  }

  if (longPress && SETTINGS.longPressButtonBehavior == SETTINGS.CHAPTER_SKIP) {
    if (!nextTriggered && section && section->currentPage > 0) {
      section->currentPage = 0;
      prioritizeNextReaderRender();
      requestUpdate();
      return;
    }

    // We don't want to delete the section mid-render, so grab the semaphore
    {
      RenderLock lock(*this);
      nextPageNumber = 0;
      if (nextTriggered) {
        currentSpineIndex++;
      } else if (currentSpineIndex > 0) {
        currentSpineIndex--;
      }
      resetSection();
    }
    prioritizeNextReaderRender();
    requestUpdate();
    return;
  }

  if (longPress && SETTINGS.longPressButtonBehavior == SETTINGS.ORIENTATION_CHANGE) {
    const uint8_t newOrientation =
        nextTriggered ? (SETTINGS.orientation - 1 + SETTINGS.ORIENTATION_COUNT) % SETTINGS.ORIENTATION_COUNT
                      : (SETTINGS.orientation + 1) % SETTINGS.ORIENTATION_COUNT;
    applyOrientation(newOrientation);
    prioritizeNextReaderRender();
    requestUpdate();
    return;
  }

  // No current section, attempt to rerender the book
  if (!section) {
    prioritizeNextReaderRender();
    requestUpdate();
    return;
  }

  if (prevTriggered) {
    pageTurn(false);
  } else {
    pageTurn(true);
  }
}

// Translate an absolute percent into a spine index plus a normalized position
// within that spine so we can jump after the section is loaded.
void EpubReaderActivity::jumpToPercent(int percent) {
  if (!epub) {
    return;
  }

  const size_t bookSize = epub->getBookSize();
  if (bookSize == 0) {
    return;
  }

  // Normalize input to 0-100 to avoid invalid jumps.
  percent = clampPercent(percent);

  // Convert percent into a byte-like absolute position across the spine sizes.
  // Use an overflow-safe computation: (bookSize / 100) * percent + (bookSize % 100) * percent / 100
  size_t targetSize =
      (bookSize / 100) * static_cast<size_t>(percent) + (bookSize % 100) * static_cast<size_t>(percent) / 100;
  if (percent >= 100) {
    // Ensure the final percent lands inside the last spine item.
    targetSize = bookSize - 1;
  }

  const int spineCount = epub->getSpineItemsCount();
  if (spineCount == 0) {
    return;
  }

  int targetSpineIndex = spineCount - 1;
  size_t prevCumulative = 0;

  for (int i = 0; i < spineCount; i++) {
    const size_t cumulative = epub->getCumulativeSpineItemSize(i);
    if (targetSize <= cumulative) {
      // Found the spine item containing the absolute position.
      targetSpineIndex = i;
      prevCumulative = (i > 0) ? epub->getCumulativeSpineItemSize(i - 1) : 0;
      break;
    }
  }

  const size_t cumulative = epub->getCumulativeSpineItemSize(targetSpineIndex);
  const size_t spineSize = (cumulative > prevCumulative) ? (cumulative - prevCumulative) : 0;
  // Store a normalized position within the spine so it can be applied once loaded.
  pendingSpineProgress =
      (spineSize == 0) ? 0.0f : static_cast<float>(targetSize - prevCumulative) / static_cast<float>(spineSize);
  if (pendingSpineProgress < 0.0f) {
    pendingSpineProgress = 0.0f;
  } else if (pendingSpineProgress > 1.0f) {
    pendingSpineProgress = 1.0f;
  }

  // Reset state so render() reloads and repositions on the target spine.
  {
    RenderLock lock(*this);
    currentSpineIndex = targetSpineIndex;
    nextPageNumber = 0;
    pendingPercentJump = true;
    resetSection();
  }
  prioritizeNextReaderRender();
}

void EpubReaderActivity::onReaderMenuConfirm(EpubReaderMenuActivity::MenuAction action) {
  auto progressChangeResultHandler = [this](const ActivityResult& result) {
    prioritizeNextReaderRender();
    loadCachedBookmarks();
    if (!result.isCancelled) {
      const auto& sync = std::get<ProgressChangeResult>(result.data);
      int targetSpineIndex = sync.spineIndex;
      int targetPage = sync.page;
      const int activeTotalPages = section ? section->estimatedTotalPages() : 0;
      const bool cachedPageMatchesActiveSection = section && sync.totalPages > 0 &&
                                                  currentSpineIndex == sync.spineIndex && sync.page >= 0 &&
                                                  sync.page < sync.totalPages && activeTotalPages == sync.totalPages;

      if (!cachedPageMatchesActiveSection && sync.hasSavedProgress) {
        const int totalPages = section ? section->estimatedTotalPages() : cachedChapterTotalPageCount;
        CrossPointPosition fallback =
            ProgressMapper::toCrossPoint(epub, {sync.xpath, sync.percentage}, renderer, currentSpineIndex, totalPages);
        targetSpineIndex = fallback.spineIndex;
        targetPage = fallback.pageNumber;
      }

      if (currentSpineIndex != targetSpineIndex) {
        RenderLock lock(*this);
        currentSpineIndex = targetSpineIndex;
        nextPageNumber = targetPage;
        resetSection();
      } else if (section && section->currentPage != targetPage) {
        RenderLock lock(*this);
        const int clampedTargetPage = std::max(0, targetPage);
        section->currentPage = clampedTargetPage;
      } else if (!section) {
        nextPageNumber = targetPage;
      }
    }
  };

  switch (action) {
    case EpubReaderMenuActivity::MenuAction::SELECT_CHAPTER: {
      const int spineIdx = currentSpineIndex;
      const std::string path = epub->getPath();
      startActivityForResult(
          std::make_unique<EpubReaderChapterSelectionActivity>(renderer, mappedInput, epub, path, spineIdx),
          [this](const ActivityResult& result) {
            prioritizeNextReaderRender();
            if (!result.isCancelled) {
              const auto& chapterResult = std::get<ChapterResult>(result.data);
              RenderLock lock(*this);

              currentSpineIndex = chapterResult.spineIndex;

              // If anchor is not empty, it will be used later to calculate the page number.
              pendingAnchor = chapterResult.anchor;

              // Otherwise page 0 will be used.
              nextPageNumber = 0;

              resetSection();
            }
          });
      break;
    }
    case EpubReaderMenuActivity::MenuAction::FOOTNOTES: {
      startActivityForResult(std::make_unique<EpubReaderFootnotesActivity>(renderer, mappedInput, currentPageFootnotes),
                             [this](const ActivityResult& result) {
                               if (!result.isCancelled) {
                                 const auto& footnoteResult = std::get<FootnoteResult>(result.data);
                                 navigateToHref(footnoteResult.href, true);
                               } else {
                                 prioritizeNextReaderRender();
                               }
                               requestUpdate();
                             });
      break;
    }
    case EpubReaderMenuActivity::MenuAction::GO_TO_PERCENT: {
      float bookProgress = 0.0f;
      // Navigation must use the live ratio: a frozen 4 for a 40-page chapter would clamp the
      // starting percentage to 100% and confirm would jump to the end of the book.
      const int liveTotal = liveTotalPages();
      if (epub && epub->getBookSize() > 0 && section && liveTotal > 0) {
        const float chapterProgress = static_cast<float>(section->currentPage + 1) / static_cast<float>(liveTotal);
        bookProgress = epub->calculateProgress(currentSpineIndex, chapterProgress) * 100.0f;
      }
      const int initialPercent = clampPercent(static_cast<int>(bookProgress + 0.5f));
      startActivityForResult(
          std::make_unique<EpubReaderPercentSelectionActivity>(renderer, mappedInput, initialPercent),
          [this](const ActivityResult& result) {
            if (!result.isCancelled) {
              jumpToPercent(std::get<PercentResult>(result.data).percent);
            }
          });
      break;
    }
    case EpubReaderMenuActivity::MenuAction::DICTIONARY: {
      openDictionaryWordSelect();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::DISPLAY_QR: {
      if (section && section->currentPage >= 0 && section->currentPage < section->pageCount) {
        std::string fullText = section->getTextFromSectionFile();
        if (!fullText.empty()) {
          startActivityForResult(std::make_unique<QrDisplayActivity>(renderer, mappedInput, fullText),
                                 [this](const ActivityResult& result) {});
          break;
        }
      }
      // If no text or page loading failed, just close menu
      requestUpdate();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::GO_HOME: {
      onGoHome();
      return;
    }
    case EpubReaderMenuActivity::MenuAction::DELETE_CACHE: {
      {
        RenderLock lock(*this);
        if (epub && section) {
          uint16_t backupSpine = currentSpineIndex;
          uint16_t backupPage = section->currentPage;
          uint16_t backupPageCount = section->pageCount;
          resetSection();
          epub->clearCache();
          epub->setupCacheDir();
          EpubReaderUtils::discardQueuedProgressSave(epub->getCachePath());
          if (!saveProgress(backupSpine, backupPage, backupPageCount)) {
            LOG_ERR("ERS", "Failed to save progress before cache clear");
          }
        }
      }
      onGoHome();
      return;
    }
    case EpubReaderMenuActivity::MenuAction::SCREENSHOT: {
      {
        RenderLock lock(*this);
        pendingScreenshot = true;
      }
      requestUpdate();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::SYNC: {
      launchKOReaderSync();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::BOOKMARKS: {
      startActivityForResult(
          std::make_unique<EpubReaderBookmarksActivity>(renderer, mappedInput, epub, epub->getPath()),
          progressChangeResultHandler);
      break;
    }
    case EpubReaderMenuActivity::MenuAction::TOGGLE_BOOKMARK: {
      addBookmark();
      break;
    }
  }
}

bool EpubReaderActivity::launchKOReaderSync() {
  if (!KOREADER_STORE.hasCredentials()) return false;  // no-op: nothing to launch

  const int currentPage = section ? section->currentPage : nextPageNumber;
  // Sync and progress persistence need the live value: a frozen display total (say 4 while
  // the real chapter has 40 pages) written into progress.bin or the KOReader payload makes
  // the remote side remap pages against the wrong length.
  const int totalPages = liveTotalPages();
  std::optional<uint16_t> paragraphIndex;
  if (section && currentPage >= 0 && currentPage < section->pageCount) {
    const uint16_t paragraphPage =
        currentPage > 0 ? static_cast<uint16_t>(currentPage - 1) : static_cast<uint16_t>(currentPage);
    if (const auto pIdx = section->getParagraphIndexForPage(paragraphPage)) {
      paragraphIndex = *pIdx;
    }
  }

  // Pre-compute local KO position and chapter name while Epub is still in RAM.
  CrossPointPosition localPos = getCurrentPosition();
  SavedProgressPosition localKoPos = ProgressMapper::toSavedProgress(epub, localPos);
  const int tocIdx = epub->getTocIndexForSpineIndex(currentSpineIndex);
  std::string localChapterName = (tocIdx >= 0) ? epub->getTocItem(tocIdx).title : "";
  const std::string savedEpubPath = epub->getPath();

  // Persist current position so the reader resumes at the right page on return.
  // goToReader() depends on this file, so abort the sync if the write fails.
  if (!saveProgress(currentSpineIndex, currentPage, totalPages)) {
    LOG_ERR("KOSync", "Aborting sync because current progress could not be saved");
    pendingSyncSaveError = true;
    requestUpdate();
    return true;  // acted: surfaced a save error to the user
  }
  EpubReaderUtils::discardQueuedProgressSave(epub->getCachePath());

  // Release Epub and Section to free ~65KB RAM for the TLS handshake.
  LOG_DBG("KOSync", "Releasing epub for sync (heap before: %u)", (unsigned)ESP.getFreeHeap());
  {
    RenderLock lock(*this);
    if (section) {
      nextPageNumber = section->currentPage;
    }
    // The image extractor holds a raw pointer into this epub (see onEnter);
    // clear it before the early release, mirroring onExit(), or a later image
    // render would call through a dangling context.
    ImageBlock::setExtractor(nullptr, nullptr);
    resetSection();
    epub.reset();
  }
  LOG_DBG("KOSync", "Epub released (heap after: %u)", (unsigned)ESP.getFreeHeap());

  activityManager.replaceActivity(std::make_unique<KOReaderSyncActivity>(
      renderer, mappedInput, savedEpubPath, currentSpineIndex, currentPage, totalPages, std::move(localKoPos),
      std::move(localChapterName), paragraphIndex));
  return true;  // acted: launched the sync activity
}

void EpubReaderActivity::applyOrientation(const uint8_t orientation) {
  // No-op if the selected orientation matches current settings.
  if (SETTINGS.orientation == orientation) {
    return;
  }

  // Preserve current reading position so we can restore after reflow.
  {
    RenderLock lock(*this);
    if (section) {
      cachedSpineIndex = currentSpineIndex;
      cachedChapterTotalPageCount = section->pageCount;
      nextPageNumber = section->currentPage;
    }

    // Persist the selection so the reader keeps the new orientation on next launch.
    SETTINGS.orientation = orientation;
    SETTINGS.saveToFile();

    // Update renderer orientation to match the new logical coordinate system.
    ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);

    // Reset section to force re-layout in the new orientation.
    resetSection();
  }
  prioritizeNextReaderRender();
}

void EpubReaderActivity::toggleAutoPageTurn(const uint8_t selectedPageTurnOption) {
  if (selectedPageTurnOption == 0 || selectedPageTurnOption >= std::size(PAGE_TURN_RATES)) {
    automaticPageTurnActive = false;
    return;
  }

  lastPageTurnTime = millis();
  // calculates page turn duration by dividing by number of pages
  pageTurnDuration = (1UL * 60 * 1000) / PAGE_TURN_RATES[selectedPageTurnOption];
  automaticPageTurnActive = true;

  const uint8_t statusBarHeight = UITheme::getInstance().getStatusBarHeight();
  // resets cached section so that space is reserved for auto page turn indicator when None or progress bar only
  if (statusBarHeight == 0 || statusBarHeight == UITheme::getInstance().getProgressBarHeight()) {
    // Preserve current reading position so we can restore after reflow.
    RenderLock lock(*this);
    if (section) {
      cachedSpineIndex = currentSpineIndex;
      cachedChapterTotalPageCount = section->pageCount;
      nextPageNumber = section->currentPage;
    }
    resetSection();
  }
}

void EpubReaderActivity::pageTurn(bool isForwardTurn) {
  const unsigned long now = millis();
  prioritizeNextReaderRender();
  // Once the user turns away from the temporary fallback page, their explicit
  // navigation takes precedence over the saved-page auto-resume.
  pendingResumePage.reset();
  fallbackPaintedFor = -1;
  waitingForCurrentPage.store(false, std::memory_order_release);

  if (isForwardTurn) {
    // Advance within the section while there are (or may still be) more pages: either a built
    // page ahead, or the section is still building (windowed), in which case more pages exist
    // beyond the current watermark and render()'s ensure-built pump will lay them out. Only when
    // the section is fully built AND we're on its last page do we move to the next spine -- using
    // the live pageCount alone would mistake the build watermark for the end of a giant spine.
    if (section->currentPage < section->pageCount - 1 || section->isBuilding() || section->isPartial()) {
      section->currentPage++;
    } else {
      // We don't want to delete the section mid-render, so grab the semaphore
      {
        RenderLock lock(*this);
        nextPageNumber = 0;
        currentSpineIndex++;
        resetSection();
      }
    }
  } else {
    if (section->currentPage > 0) {
      section->currentPage--;
    } else if (currentSpineIndex > 0) {
      // We don't want to delete the section mid-render, so grab the semaphore
      {
        RenderLock lock(*this);
        nextPageNumber = 0;
        pendingPageJump = std::numeric_limits<uint16_t>::max();
        currentSpineIndex--;
        resetSection();
      }
    }
  }
  lastPageTurnTime = now;
  lastReaderInputMs = lastPageTurnTime;
  requestUpdate();
}

// TODO: Failure handling
void EpubReaderActivity::render(RenderLock&& lock) {
  if (!epub) {
    return;
  }

  const auto showPendingSyncSaveError = [this]() {
    if (!pendingSyncSaveError) return;
    pendingSyncSaveError = false;
    GUI.drawPopup(renderer, tr(STR_SAVE_PROGRESS_FAILED));
  };

  // A section build failure (e.g. an invalid/corrupt EPUB that fails XML parsing) leaves the
  // "Indexing" popup on screen with no way forward. Surface an explicit error instead of hanging.
  // clearScreen first so the error popup doesn't overlay the stale "Indexing" popup.
  const auto showBuildError = [this]() {
    renderer.clearScreen();
    GUI.drawPopup(renderer, tr(STR_INDEX_FAILED));
    automaticPageTurnActive = false;
  };

  // A chapter switch whose first build fails must not throw the reader out of the book:
  // fall back to the last chapter that rendered a page, at the page it showed. Only used
  // for a section with no pages yet (a fresh chapter), never for the book's first open.
  const auto recoverToPreviousChapter = [&]() -> bool {
    if (!section || section->pageCount > 0) return false;
    if (lastRenderedSpine < 0 || lastRenderedSpine == currentSpineIndex) return false;
    LOG_ERR("ERS", "Section %d build failed; returning to chapter %d page %d", currentSpineIndex, lastRenderedSpine,
            lastPaintedPage < 0 ? 0 : lastPaintedPage);
    currentSpineIndex = lastRenderedSpine;
    nextPageNumber = lastPaintedPage < 0 ? 0 : lastPaintedPage;
    pendingPageJump.reset();
    pendingAnchor.clear();
    pendingPercentJump = false;
    resetSection();
    requestUpdate();
    return true;
  };

  // edge case handling for sub-zero spine index
  if (currentSpineIndex < 0) {
    currentSpineIndex = 0;
  }
  // based bounds of book, show end of book screen
  if (currentSpineIndex > epub->getSpineItemsCount()) {
    currentSpineIndex = epub->getSpineItemsCount();
  }

  // Show end of book screen
  if (currentSpineIndex == epub->getSpineItemsCount()) {
    // Sole load site: runs on the render task (serialized by RenderLock); the main
    // task only reads the suggestions once the loaded flag is published
    endOfBookOptions.loadOnce(epub->getPath());
    if (lock.isStale()) {
      return;
    }
    renderer.clearScreen();
    endOfBookOptions.render(renderer, mappedInput);
    if (renderer.isDarkMode()) {
      renderer.displayBufferDarkRedrive();
    } else {
      renderer.displayBuffer();
    }
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }

  // Apply screen viewable areas and additional padding
  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  orientedMarginTop += SETTINGS.screenMargin;
  orientedMarginLeft += SETTINGS.screenMargin;
  orientedMarginRight += SETTINGS.screenMargin;

  const uint8_t statusBarHeight = UITheme::getInstance().getStatusBarHeight();

  // reserves space for automatic page turn indicator when no status bar or progress bar only
  if (automaticPageTurnActive &&
      (statusBarHeight == 0 || statusBarHeight == UITheme::getInstance().getProgressBarHeight())) {
    orientedMarginBottom +=
        std::max(SETTINGS.screenMargin,
                 static_cast<uint8_t>(statusBarHeight + UITheme::getInstance().getMetrics().statusBarVerticalMargin));
  } else {
    orientedMarginBottom += std::max(SETTINGS.screenMargin, statusBarHeight);
  }

  const uint16_t viewportWidth = renderer.getScreenWidth() - orientedMarginLeft - orientedMarginRight;
  const uint16_t viewportHeight = renderer.getScreenHeight() - orientedMarginTop - orientedMarginBottom;
  // Capture for loop()'s lazy partial-extension start (must match this render's layout params).
  buildViewportWidth = viewportWidth;
  buildViewportHeight = viewportHeight;

  const ReaderRenderSpec renderSpec = SETTINGS.readerRenderSpec(viewportWidth, viewportHeight);

  if (!section) {
    const auto filepath = epub->getSpineItem(currentSpineIndex).href;
    LOG_DBG("ERS", "Loading file: %s, index: %d", filepath.c_str(), currentSpineIndex);
    section = std::unique_ptr<Section>(new Section(epub, currentSpineIndex, renderer));
    sectionBuildRetryCount_ = 0;
    waitingForCurrentPage.store(false, std::memory_order_release);
    // Fresh section, fresh chance: a failed lazy extension start in a previous
    // section must not suppress watermark-triggered rebuilds for this one.
    partialRebuildStartFailed = false;

    // A finalized cache serves every page as-is. A partial cache (suspended build from a
    // previous session) serves its pages instantly too, but a build must still run to lay
    // out the rest -- it re-parses from the top in the background (HTML already cached,
    // pages are deterministic) and finalizes, so the partial machinery retires itself.
    const bool cacheLoaded = section->loadSectionFile(renderSpec);
    if (lock.isStale()) {
      return;
    }
    if (cacheLoaded) {
      // Matching render params means identical pagination, so the saved page number is valid
      // as-is: consume any pending settings-change reposition. Without this, a chapter total
      // saved while the section was still building (i.e. a watermark, not the real count)
      // would remap the resume page against the finalized count and teleport the reader.
      cachedChapterTotalPageCount = 0;
    }
    const bool cacheComplete = cacheLoaded && !section->isPartial();
    const bool resumeBeyondPartial = cacheLoaded && section->isPartial() && !pendingPageJump && pendingAnchor.empty() &&
                                     !pendingPercentJump && nextPageNumber >= static_cast<int>(section->pageCount) &&
                                     section->pageCount > 0;
    if (resumeBeyondPartial) {
      pendingResumePage = static_cast<uint16_t>(nextPageNumber);
      // The fallback page is already readable. Treating this as a foreground wait
      // immediately rebuilds the whole chapter at foreground cadence and starves input.
      waitingForCurrentPage.store(false, std::memory_order_release);
      LOG_DBG("ERS", "Resume page %d exceeds partial cache; showing page %d and rebuilding when idle", nextPageNumber,
              section->pageCount - 1);
    }
    if (!cacheComplete) {
      if (section->isPartial()) {
        LOG_DBG("ERS", "Partial cache found (%d pages), resuming build...", section->pageCount);
      } else {
        LOG_DBG("ERS", "Cache not found, building...");
      }

      // Only a percent jump needs the final page count before it can resolve. Everything else
      // builds cooperatively: render() advances one bounded parser slice, and loop() continues
      // until the requested page or anchor is available. This keeps RenderLock available for
      // page turns, the reader menu, TOC, Back, and Home while a large section is indexing.
      // Only a percent jump truly needs the whole chapter up front (percent -> page needs the final
      // page count). Anchor jumps (TOC / chapter select / footnotes) resolve incrementally below --
      // the anchor is recorded as its page is laid out, so a chapter-top anchor lands on page 0
      // without indexing the whole chapter.
      const bool needsFullBuild = pendingPercentJump;
      if (needsFullBuild) {
        GUI.drawPopup(renderer, tr(STR_INDEXING));
        renderer.waitRefreshComplete();
        // The popup's own refresh is a plain FAST, so force the page that replaces it onto the HALF
        // ghost-cleanup path -- otherwise the "INDEXING" text ghosts under the rendered page.
        pagesUntilFullRefresh = 1;
        // No popup redraws while the framebuffer is lent to the build below;
        // the panel holds the popup displayed above (e-ink is persistent).
        const auto popupFn = [this]() {
          if (renderer.hasFrameBuffer()) GUI.drawPopup(renderer, tr(STR_INDEXING));
        };
        // Lend the framebuffer's 48 KB to the blocking full build; restored
        // (white) at scope exit, and the page render below redraws everything.
        GfxRenderer::FrameBufferLoan loan(renderer);
        const bool built = section->createSectionFile(renderSpec, popupFn, [&lock] { return lock.isStale(); });
        loan.end();  // Restore before handling cancellation or showing an error.
        if (lock.isStale()) {
          // A cancelled first build has no active context to resume. Recreate the
          // section when the reader comes back into focus instead of showing an
          // empty chapter after a menu or Back/Home interruption.
          resetSection();
          return;
        }
        if (!built) {
          const auto site = section->lastBuildFailSite();
          LOG_ERR("ERS", "Failed to persist page data to SD site=%s", section_build::name(site));
          if (recoverToPreviousChapter()) return;
          resetSection();
          showBuildError();
          return;
        }
      } else {
        // Begin the incremental build. startBuild() may synchronously inflate a previously uncached
        // EPUB item; subsequent layout is always short, resumable work in the main loop.
        const int target = pendingPageJump.has_value() ? *pendingPageJump : (nextPageNumber < 0 ? 0 : nextPageNumber);
        const bool anchorJump = !pendingAnchor.empty();

        // Landing well inside a partial: the page (or anchor, via the on-disk map) is already
        // servable, so don't restart the extension build now -- it re-lays out the WHOLE chapter
        // from page 0 (minutes of background CPU + SD writes on a giant spine), pure waste when
        // the reader never nears the watermark this session. loop() starts it lazily once the
        // reader is within PARTIAL_REBUILD_START_MARGIN pages of the watermark.
        if (resumeBeyondPartial) {
          // Do not inflate and restart the whole chapter while the first frame is
          // waiting. Render the cached fallback page now; loop() resumes the
          // incremental rebuild only after the reader has been idle.
        } else if (section->isPartial() &&
                   (anchorJump ? section->getPageForAnchor(pendingAnchor).has_value()
                               : target + PARTIAL_REBUILD_START_MARGIN < static_cast<int>(section->pageCount))) {
          LOG_DBG("ERS", "Partial covers target %d of %d; deferring extension build", target, section->pageCount);
        } else {
          const bool targetUnavailable = anchorJump ? !section->getPageForAnchor(pendingAnchor).has_value()
                                                    : target >= static_cast<int>(section->pageCount);
          if (targetUnavailable) {
            GUI.drawPopup(renderer, tr(STR_INDEXING));
            renderer.waitRefreshComplete();
            pagesUntilFullRefresh = 1;
          }
          bool started = false;
          for (int attempt = 0; attempt < kMaxSectionBuildRetries + 1 && !started; ++attempt) {
            if (attempt > 0) {
              LOG_ERR("ERS", "Retrying section build after site=%s", section_build::name(section->lastBuildFailSite()));
              delay(50);
            }
            // Lend the framebuffer's 48 KB to startBuild only (the spine HTML
            // inflation peak). Incremental layout never borrows it, so an
            // already-displayed page remains available while parsing continues.
            GfxRenderer::FrameBufferLoan loan(renderer);
            const auto startResult = section->startBuild(renderSpec, {}, [&lock] { return lock.isStale(); });
            if (startResult == Section::StartBuildResult::Cancelled) {
              resetSection();
              return;
            }
            started = startResult == Section::StartBuildResult::Started;
            if (!started && !section_build::isRetryable(section->lastBuildFailSite())) break;
          }
          if (lock.isStale()) {
            return;
          }
          if (!started) {
            LOG_ERR("ERS", "Failed to start section build site=%s", section_build::name(section->lastBuildFailSite()));
            resetSection();
            showBuildError();
            return;
          }
        }
      }
    } else {
      LOG_DBG("ERS", "Cache found, skipping build...");
    }

    if (pendingResumePage) {
      section->currentPage = section->pageCount - 1;
    } else if (pendingPageJump.has_value()) {
      section->currentPage = *pendingPageJump;
      pendingPageJump.reset();
    } else {
      section->currentPage = nextPageNumber;
      if (section->currentPage < 0) {
        section->currentPage = 0;
      }
    }

    resolvePendingAnchor();

    if (pendingPercentJump && section->pageCount > 0) {
      // Apply the pending percent jump now that we know the new section's page count.
      int newPage = static_cast<int>(pendingSpineProgress * static_cast<float>(section->pageCount));
      if (newPage >= section->pageCount) {
        newPage = section->pageCount - 1;
      }
      section->currentPage = newPage;
      pendingPercentJump = false;
    }
  }

  // Increment only once on the render task. Pages that need further parsing are
  // produced by runDeferredReaderWork() in short slices, leaving RenderLock free
  // between them for page turns, reader-menu pushes, TOC, Back, and Home.
  if (section->isPartial() && section->currentPage >= static_cast<int>(section->pageCount) && !section->isBuilding()) {
    bool started = false;
    for (int attempt = 0; attempt < kMaxSectionBuildRetries + 1 && !started; ++attempt) {
      const auto startResult = section->startBuild(renderSpec, {}, [&lock] { return lock.isStale(); });
      if (startResult == Section::StartBuildResult::Cancelled) {
        resetSection();
        return;
      }
      started = startResult == Section::StartBuildResult::Started;
      if (!started && !section_build::isRetryable(section->lastBuildFailSite())) break;
      if (!started) {
        LOG_ERR("ERS", "Retrying partial extension build after site=%s",
                section_build::name(section->lastBuildFailSite()));
        delay(50);
      }
    }
    if (lock.isStale()) {
      return;
    }
    if (!started) {
      LOG_ERR("ERS", "Failed to start partial extension build site=%s",
              section_build::name(section->lastBuildFailSite()));
      if (recoverToPreviousChapter()) return;
      if (section->pageCount > 0) {
        // The partial still has readable pages: keep them and let the next render retry.
        showBuildError();
        return;
      }
      resetSection();
      showBuildError();
      return;
    }
  }
  if (section->isBuilding() && section->currentPage >= static_cast<int>(section->pageCount)) {
    // A turn past the watermark can show the last built page while indexing continues; only an
    // empty build (or an anchor jump with no known destination) needs the blocking popup.
    if (section->pageCount == 0 || !pendingAnchor.empty()) {
      GUI.drawPopup(renderer, tr(STR_INDEXING));
      renderer.waitRefreshComplete();
      pagesUntilFullRefresh = 1;
    }
    Section::BuildResult buildResult = Section::BuildResult::Failed;
    {
      // The loan is scoped to the build itself: the failure path below draws an error popup,
      // and drawing while the framebuffer is lent leaves the renderer in the state the loan
      // exists to protect.
      GfxRenderer::FrameBufferLoan loan(renderer);
      buildResult = section->buildSomeMore(BUILD_PAGES_PER_CHUNK, FOREGROUND_BUILD_PARSE_STEPS_PER_TICK,
                                           FOREGROUND_BUILD_PARSE_BYTES_PER_TICK, [&lock] { return lock.isStale(); });
    }
    if (buildResult == Section::BuildResult::Cancelled || lock.isStale()) {
      return;
    }
    if (buildResult == Section::BuildResult::Failed) {
      const auto site = section->lastBuildFailSite();
      LOG_ERR("ERS", "Failed during incremental section build site=%s", section_build::name(site));
      if (section_build::isRetryable(site) && sectionBuildRetryCount_ < kMaxSectionBuildRetries) {
        // Keep the section and restart the build instead of declaring the book invalid;
        // the next render/look tick continues the fresh build.
        ++sectionBuildRetryCount_;
        section->discardBuild();
        GfxRenderer::FrameBufferLoan loan(renderer);
        if (section->startBuild(renderSpec, {}, [&lock] { return lock.isStale(); }) ==
            Section::StartBuildResult::Started) {
          LOG_ERR("ERS", "Restarted section build after retryable failure (attempt %u)",
                  static_cast<unsigned>(sectionBuildRetryCount_));
          requestUpdate();
          return;
        }
      }
      if (recoverToPreviousChapter()) return;
      if (section->pageCount > 0) {
        // Pages already laid out stay readable; the next render retries the rest.
        showBuildError();
        return;
      }
      resetSection();
      showBuildError();
      return;
    }
    resolvePendingAnchor();
  }

  // The requested page is now as built as it will get. If it still lands past the end,
  // clamp to the last real page: the UINT16_MAX "last page" sentinel from backward chapter
  // navigation, an explicit jump beyond a finished chapter, or a stale saved position.
  // Guarded on !isBuilding() because a still-building section's pageCount is only the current
  // watermark, not the chapter's final count.
  if (!section->isBuilding() && section->pageCount > 0 &&
      section->currentPage >= static_cast<int>(section->pageCount)) {
    section->currentPage = section->pageCount - 1;
  }

  const bool anchorPending = !pendingAnchor.empty();
  const bool pagePending = section->currentPage < 0 || section->currentPage >= static_cast<int>(section->pageCount);
  if (section->isBuilding() && (anchorPending || pagePending)) {
    waitingForCurrentPage.store(true, std::memory_order_release);
    // A legacy partial cache can contain fewer pages than the persisted resume
    // position. Keep the last valid cached page on screen while the incremental
    // builder catches up instead of leaving the previous activity visible for
    // tens of seconds. Anchor navigation still waits because no safe fallback
    // destination is known.
    if (pagePending && !anchorPending && section->isPartial() && section->pageCount > 0) {
      const int turnTarget = section->currentPage;
      if (turnTarget >= 0) {
        // User page turn (or jump) landed past the partial watermark while the
        // background rebuild is still catching up. Pump the incremental build to
        // the requested page in the foreground so the target renders immediately
        // (one frame) instead of drawing a dead fallback frame and waiting for
        // the idle loop. The budget cap keeps a very distant target from hogging
        // RenderLock; if we run out, fall back to the watermark page below and
        // let loop() finish the catch-up (which now runs at a far larger parse
        // budget, so it lands quickly).
        GfxRenderer::FrameBufferLoan loan(renderer);
        const uint32_t pumpStart = millis();
        LOG_DBG("ERS", "PUMP start target=%d pc=%d built=%d isBuilding=%d", turnTarget, section->pageCount,
                section->builtPageCount(), section->isBuilding() ? 1 : 0);
        while (section->isBuilding() && section->currentPage >= static_cast<int>(section->pageCount) &&
               millis() - pumpStart < FOREGROUND_BUILD_TIME_BUDGET_MS) {
          const Section::BuildResult pumpResult =
              section->buildSomeMore(BUILD_PAGES_PER_PUMP, FOREGROUND_BUILD_PARSE_STEPS_PER_PUMP,
                                     FOREGROUND_BUILD_PARSE_BYTES_PER_PUMP, [&lock] { return lock.isStale(); });
          LOG_DBG("ERS", "PUMP iter res=%d pc=%d built=%d elapsed=%lu", static_cast<int>(pumpResult),
                  section->pageCount, section->builtPageCount(), static_cast<unsigned long>(millis() - pumpStart));
          if (pumpResult == Section::BuildResult::Cancelled || lock.isStale()) {
            return;  // Superseded by newer input; a newer render takes over.
          }
          if (pumpResult == Section::BuildResult::Failed) {
            const auto site = section->lastBuildFailSite();
            LOG_ERR("ERS", "Failed during foreground turn build site=%s", section_build::name(site));
            if (section_build::isRetryable(site) && sectionBuildRetryCount_ < kMaxSectionBuildRetries) {
              ++sectionBuildRetryCount_;
              section->discardBuild();
              GfxRenderer::FrameBufferLoan loan(renderer);
              if (section->startBuild(renderSpec, {}, [&lock] { return lock.isStale(); }) ==
                  Section::StartBuildResult::Started) {
                requestUpdate();
                return;
              }
            }
            if (recoverToPreviousChapter()) return;
            if (section->pageCount > 0) {
              showBuildError();
              return;
            }
            resetSection();
            showBuildError();
            return;
          }
          if (pumpResult == Section::BuildResult::Completed) {
            break;
          }
        }
      }
      if (section->currentPage >= static_cast<int>(section->pageCount)) {
        if (turnTarget < 0) {
          return;
        }
        // Budget exhausted before the target was built: keep the watermark page on
        // screen and let loop() finish the catch-up.
        pendingResumePage = static_cast<uint16_t>(turnTarget);
        section->currentPage = section->pageCount - 1;
        LOG_DBG("ERS", "Turn target %d past watermark %d; showing page %d while catching up", turnTarget,
                section->currentPage, section->currentPage);
      } else {
        waitingForCurrentPage.store(false, std::memory_order_release);
      }
    } else {
      const ReaderBuildWaitPlan plan = planReaderBuildWait(anchorPending, static_cast<int>(section->pageCount));
      if (!plan.renderWatermarkPage || section->currentPage < 0) {
        return;
      }
      // Paint the last built page now and keep the turn pending: waiting for the watermark to
      // reach a saved or turned-to page left the panel frozen on the indexing popup for seconds.
      const int turnTarget = section->currentPage;
      pendingResumePage = static_cast<uint16_t>(turnTarget);
      fallbackPaintedFor = turnTarget;
      section->currentPage = section->pageCount - 1;
      LOG_DBG("ERS", "Turn target %d past watermark; showing page %d while indexing", turnTarget, section->currentPage);
    }
  }
  if (!pendingResumePage) {
    waitingForCurrentPage.store(false, std::memory_order_release);
  }

  // Apply a deferred settings-change reposition now that the real page count is known (a no-op for
  // a plain resume / unchanged pagination). If still building, this defers to loop() on completion.
  applyDeferredReposition();
  if (lock.isStale()) {
    return;
  }

  renderer.clearScreen();

  if (section->pageCount == 0) {
    LOG_DBG("ERS", "No pages to render");
    renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_EMPTY_CHAPTER), true, EpdFontFamily::BOLD);
    renderStatusBar();
    if (renderer.isDarkMode()) {
      renderer.displayBufferDarkRedrive();
    } else {
      renderer.displayBuffer();
    }
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }

  if (section->currentPage < 0 || section->currentPage >= section->pageCount) {
    LOG_DBG("ERS", "Page out of bounds: %d (max %d)", section->currentPage, section->pageCount);
    renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_OUT_OF_BOUNDS), true, EpdFontFamily::BOLD);
    renderStatusBar();
    if (renderer.isDarkMode()) {
      renderer.displayBufferDarkRedrive();
    } else {
      renderer.displayBuffer();
    }
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }

  updateBookmarkFlag();

  {
    // Unified page read: the in-progress build's in-RAM table if it has reached the page,
    // otherwise the on-disk file (finalized section, or a partial from a previous session).
    auto p = section->loadPage(section->currentPage);
    if (lock.isStale()) {
      return;
    }
    if (!p) {
      LOG_ERR("ERS", "Failed to load page from SD - clearing section cache");
      automaticPageTurnActive = false;
      // Retrying rebuilds a transiently corrupt section and usually recovers, but a page that keeps
      // failing would loop forever on a blank screen, so bound the retries before giving up.
      const bool giveUp = ++pageLoadRetryCount > MAX_PAGE_LOAD_RETRIES;
      // Abandon (not suspend) any active build BEFORE clearing: clearCache deletes the files,
      // and the destructor's suspend would otherwise commit tables into a deleted handle.
      section->abandonBuild();
      section->clearCache();
      resetSection();
      if (giveUp) {
        LOG_ERR("ERS", "Page load retry limit reached, aborting");
        pageLoadRetryCount = 0;  // Reset so a later user-initiated navigation can try afresh
        renderer.clearScreen();
        renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_PAGE_LOAD_ERROR), true, EpdFontFamily::BOLD);
        if (renderer.isDarkMode()) {
          renderer.displayBufferDarkRedrive();
        } else {
          renderer.displayBuffer();
        }
        showPendingSyncSaveError();
        return;
      }
      requestUpdate();  // Try again after clearing cache
      showPendingSyncSaveError();
      return;
    }
    pageLoadRetryCount = 0;  // Reset the retry counter once a page loads cleanly

    // Collect footnotes from the loaded page
    currentPageFootnotes = std::move(p->footnotes);

    const auto start = millis();
    lastPaintedPage = section->currentPage;
    lastRenderedSpine = currentSpineIndex;
    renderContents(std::move(p), orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft,
                   lock);
    // The page (and its arena) is released here, so this is the first point where a reserve that
    // the read could not take can be rebuilt before the next page turn starts without one.
    OomSafeNet::rearmReservation();
    if (lock.isStale()) {
      return;
    }
    uint32_t expectedInteractiveGeneration = interactiveRenderGeneration.load(std::memory_order_acquire);
    if (expectedInteractiveGeneration != 0 && expectedInteractiveGeneration <= lock.generation()) {
      interactiveRenderGeneration.compare_exchange_strong(expectedInteractiveGeneration, 0, std::memory_order_release,
                                                          std::memory_order_relaxed);
    }
    LOG_DBG("ERS", "Rendered page in %dms", millis() - start);
  }
  // Snapshot changed reader positions for the idle work loop. Atomic persistence
  // performs several FAT operations, so it cannot remain in this RenderLock-held
  // input path.
  if (lock.isStale()) {
    return;
  }
  queueProgressSave();

  if (lock.isStale()) {
    return;
  }
  showPendingSyncSaveError();

  if (pendingScreenshot) {
    if (lock.isStale()) {
      return;
    }
    pendingScreenshot = false;
    ScreenshotUtil::takeScreenshot(renderer);
  }

  if (lock.isStale()) {
    return;
  }
  if (showBookmarkMessage) {
    GUI.drawPopup(renderer, bookmarkRemoved ? tr(STR_BOOKMARK_REMOVED) : tr(STR_BOOKMARK_ADDED));
  }

  if (showDictionaryMessage) {
    GUI.drawPopup(renderer, tr(STR_DICT_NO_DICT_SET));
  }
}

bool EpubReaderActivity::applyDeferredReposition() {
  if (cachedChapterTotalPageCount == 0 || !section || section->isBuilding()) {
    return false;
  }
  bool changed = false;
  // Only remap when the chapter actually re-paginated (e.g. after a settings change). A plain
  // resume has identical pagination, so section->pageCount == cachedChapterTotalPageCount and
  // nothing moves.
  if (currentSpineIndex == cachedSpineIndex && section->pageCount != cachedChapterTotalPageCount) {
    const float progress = static_cast<float>(section->currentPage) / static_cast<float>(cachedChapterTotalPageCount);
    int newPage = static_cast<int>(progress * static_cast<float>(section->pageCount));
    if (newPage < 0) newPage = 0;
    if (section->pageCount > 0 && newPage >= static_cast<int>(section->pageCount)) {
      newPage = section->pageCount - 1;
    }
    if (newPage != section->currentPage) {
      section->currentPage = newPage;
      changed = true;
    }
  }
  cachedChapterTotalPageCount = 0;  // consumed; don't read cached progress again
  return changed;
}

bool EpubReaderActivity::saveProgress(int spineIndex, int currentPage, int pageCount) {
  return EpubReaderUtils::saveProgress(*epub, spineIndex, currentPage, pageCount);
}

void EpubReaderActivity::queueProgressSave() {
  if (!epub || !section || pendingResumePage) return;

  EpubReaderUtils::queueProgressSave(epub->getCachePath(), currentSpineIndex, section->currentPage,
                                     section->estimatedTotalPages());
}

void EpubReaderActivity::prioritizeNextReaderRender() {
  // Bind the priority request to the next render generation. The renderer and
  // input loop run on separate FreeRTOS tasks, so a plain boolean lets an old
  // render finish after this call and erase the next page turn's fast-path
  // request. The next successful reader paint consumes it only if no later
  // input has replaced the generation token.
  interactiveRenderGeneration.store(activityManager.nextRenderGeneration(), std::memory_order_release);
}

void EpubReaderActivity::renderContents(std::unique_ptr<Page> page, const int orientedMarginTop,
                                        const int orientedMarginRight, const int orientedMarginBottom,
                                        const int orientedMarginLeft, const RenderLock& lock) {
  const auto t0 = millis();
  HeapTrace::resetPage(static_cast<unsigned>(lastPaintedPage < 0 ? 0 : lastPaintedPage));
  HeapTrace::stage("enter");
  const int fontId = SETTINGS.getReaderFontId();
#if SDCF_OVERFLOW_INSTRUMENTATION
  // Overflow counters describe this render only. The guard emits the summary and
  // clears the counters on every exit path, including stale and cancelled renders.
  struct OverflowPageGuard {
    FontCacheManager* cache;
    ~OverflowPageGuard() {
      if (cache) cache->logOverflowStats();
    }
  } overflowPageGuard{renderer.getFontCacheManager()};
  if (auto* pageCache = renderer.getFontCacheManager()) pageCache->beginOverflowPage();
#endif
  const PageRenderCancellation cancellation{renderWasSuperseded, &lock};

  // The image pixel-cache RAM slot lives for exactly one page render (it feeds
  // the BW render and any manual grayscale band pass); release it on every
  // exit so nothing stays resident across page turns.
  struct PxcSlotGuard {
    ~PxcSlotGuard() { ImageBlock::releaseRenderCache(); }
  } pxcSlotGuard;

  const bool manualRefreshPending = forcedRefreshPending;
  const uint32_t pendingInteractiveGeneration = interactiveRenderGeneration.load(std::memory_order_acquire);
  const bool interactiveRender =
      pendingInteractiveGeneration != 0 && pendingInteractiveGeneration <= lock.generation() && !manualRefreshPending;
  if (interactiveRender) {
    LOG_DBG("ERS", "Interactive page render (generation %lu)", static_cast<unsigned long>(lock.generation()));
  }

  const bool pageHasImages = page->hasImages();
  if (pageHasImages && page->hasImagesNeedingDecode()) {
    // Release rebuildable font arenas before JPEG/ZIP work, then run the normal
    // page prewarm afterwards. Clearing them after prewarm would force the real
    // draw through per-glyph SD reads and can monopolize pagination/input.
    if (auto* fcm = renderer.getFontCacheManager()) {
      fcm->clearCache();
    }
    GfxRenderer::FrameBufferLoan loan(renderer);
    if (!page->prepareImages(&cancellation)) {
      return;
    }
    loan.end();
    if (lock.isStale()) {
      return;
    }
  }

  // External fonts keep glyphs on the SD card. Batch the current page's
  // distinct glyph reads before drawing so CJK page turns avoid hundreds of
  // random SD seeks. This scan does not lay out the page a second time, and
  // both the scan and preload stop when newer input supersedes this render.
  FontManager& fontManager = FontManager::getInstance();
  if (fontManager.isExternalFontEnabled()) {
    if (ExternalFont* externalFont = fontManager.getActiveFont()) {
      // Keep page prewarm allocation-free. The page has a bounded preload limit,
      // so a fixed buffer avoids reserve/sort allocations in the render task while
      // preserving the EFT bitmap cache and its visual glyph path under low heap.
      const size_t preloadLimit = std::min(externalFont->getPreloadLimit(), ExternalFontCachePolicy::kPreloadLimit);
      uint32_t codepoints[ExternalFontCachePolicy::kPreloadLimit] = {};
      size_t codepointCount = 0;
      if (preloadLimit > 0 && !page->collectCodepoints(codepoints, preloadLimit, codepointCount, &cancellation)) {
        return;
      }
      if (codepointCount > 0 &&
          !externalFont->preloadGlyphs(codepoints, codepointCount, cancellation.isCancelled, cancellation.context)) {
        return;
      }
    }
  }

  // SD-card glyphs benefit from a sequential prewarm pass. Interactive
  // SD-font page turns still batch-prewarm: otherwise CJK pages fall through
  // to the eight-slot overflow ring and perform one random SD read per glyph,
  // which turns a page change into several seconds of blocking I/O. The scan
  // and prewarm are cancellation-aware, so follow-up input can supersede them.
  std::optional<FontCacheManager::PrewarmScope> prewarmScope;
  if (renderer.isSdCardFont(fontId)) {
    if (auto* fcm = renderer.getFontCacheManager()) {
      prewarmScope.emplace(fcm->createPrewarmScope());
      if (!page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop, &cancellation)) {
        prewarmScope->cancel();
        return;
      }
      if (lock.isStale()) {
        prewarmScope->cancel();
        return;
      }
      const bool prewarmCompleted = prewarmScope->endScanAndPrewarm(cancellation.isCancelled, cancellation.context);
      if (lock.isStale() || cancellation.requested()) {
        prewarmScope->cancel();
        return;
      }
      if (!prewarmCompleted) {
        // Keep the selected SD font so every EPUB glyph remains available. Rendering
        // through the bounded overflow cache is slower, but avoids missing characters.
        prewarmScope->cancel();
        prewarmScope.reset();
        ++pagePrewarmFails_;
        LOG_INF("ERS", "SD font prewarm unavailable; rendering page through bounded overflow cache");
      }
    }
  }
  const auto tPrewarm = millis();
  HeapTrace::stage("prewarm");
  pagePrewarmFails_ = 0;

  const bool darkMode = renderer.isDarkMode();
  forcedRefreshPending = false;
  const bool usingSdCardFont = renderer.isSdCardFont(fontId);
  const bool lowMemory =
      ReaderRuntime::classifyReaderMemory(ESP.getFreeHeap()) != ReaderRuntime::MemoryDecision::Proceed;
  // The grayscale LUT uses FAST/HALF waveforms. In dark mode retain the BW page
  // and always re-drive it instead of issuing a visible FAST/HALF refresh. It
  // is optional image quality work, so only run it after an explicit manual
  // refresh; page turns must release RenderLock after their single BW render.
  const bool grayscaleAllowed =
      manualRefreshPending && !darkMode && SETTINGS.textAntiAliasing && !usingSdCardFont && !lowMemory;
  const bool needsTextGrayscale = grayscaleAllowed && pageHasImages;
  const bool needsAnyGrayscale = grayscaleAllowed && pageHasImages;
  const bool tiledGrayscale = needsAnyGrayscale && renderer.supportsStripGrayscale();
  // Grayscale follows a synchronous manual refresh, so there is no panel work
  // to overlap with its plane generation.
  const bool overlapRefresh = false;
  auto renderGrayscalePass = [&]() {
    if (needsTextGrayscale) {
      return page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop, &cancellation);
    }
    return page->renderImages(renderer, fontId, orientedMarginLeft, orientedMarginTop, &cancellation);
  };

  if (!page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop, &cancellation)) {
    return;
  }
  if (lock.isStale()) {
    return;
  }
  renderStatusBar();
  if (lock.isStale()) {
    return;
  }
  const auto tBwRender = millis();
  HeapTrace::stage("layout");

  if (lock.isStale()) {
    return;
  }
  if (darkMode) {
    renderer.displayBufferDarkRedrive();
    pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
  } else if (manualRefreshPending) {
    // The explicit manual refresh keeps the old clean image setup. This is the
    // only path allowed to block on multiple panel waveforms or run grayscale.
    int16_t imgX, imgY, imgW, imgH;
    if (pageHasImages && page->getImageBoundingBox(imgX, imgY, imgW, imgH)) {
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
      if (lock.isStale()) {
        return;
      }
      renderer.fillRect(imgX + orientedMarginLeft, imgY + orientedMarginTop, imgW, imgH, false);
      if (lock.isStale()) {
        return;
      }
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);

      // Status bar remains valid; redraw only the page to restore image pixels.
      if (!page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop, &cancellation)) {
        return;
      }
      if (lock.isStale()) {
        return;
      }
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    } else {
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
    pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
  } else {
    // Keep normal page turns on X4's responsive asynchronous FAST path, but
    // periodically run the ghost-cleanup HALF waveform synchronously. HALF is
    // not safe on the asynchronous page-turn path.
    if (pagesUntilFullRefresh <= 1) {
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
      pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
    } else {
      renderer.displayBufferAsync(HalDisplay::FAST_REFRESH);
      pagesUntilFullRefresh--;
    }
  }
  HeapTrace::stage("bitmap");
  const auto tDisplay = millis();
  HeapTrace::stage("display");

  if (lock.isStale()) {
    return;
  }

  // Tiled grayscale: render each plane band-by-band, leaving the BW
  // framebuffer intact so no full-frame storeBwBuffer is needed; controller
  // RAM is re-synced from the live framebuffer afterward. The page is
  // re-rendered ceil(H/STRIP_ROWS) times per plane, but renderCharImpl culls
  // out-of-band glyphs before decode so the cost stays close to one render.
  // Both text (drawPixel) and images (DirectPixelWriter) honor the active
  // strip target. This runs only after a manual refresh, so it never extends
  // the normal page-turn, menu, Back, or Home latency path.
  if (tiledGrayscale) {
    constexpr int STRIP_ROWS = 80;
    const int gh = renderer.getDisplayHeight();
    const int gwBytes = renderer.getDisplayWidthBytes();
    const size_t planeBytes = static_cast<size_t>(gwBytes) * gh;

    // Render one plane band-by-band into a whole-plane buffer without touching
    // the controller, so it can run while the refresh is still in flight.
    auto renderPlaneToBuffer = [&](const bool lsbPlane, uint8_t* buf) {
      renderer.setRenderMode(lsbPlane ? GfxRenderer::GRAYSCALE_LSB : GfxRenderer::GRAYSCALE_MSB);
      for (int y = 0; y < gh; y += STRIP_ROWS) {
        const int rows = (gh - y < STRIP_ROWS) ? (gh - y) : STRIP_ROWS;
        renderer.beginStripTarget(buf + static_cast<size_t>(y) * gwBytes, y, rows);
        renderer.clearScreen(0x00);
        const bool rendered = renderGrayscalePass();
        renderer.endStripTarget();
        if (!rendered || lock.isStale()) {
          return false;
        }
      }
      return true;
    };

    bool grayPlaneWritten = false;
    const auto cancelStaleGrayscale = [&]() {
      renderer.setRenderMode(GfxRenderer::BW);
      if (grayPlaneWritten) {
        renderer.cleanupGrayscaleWithFrameBuffer();
      }
      LOG_DBG("ERS", "Cancelled stale grayscale page render");
    };

    if (lock.isStale()) {
      cancelStaleGrayscale();
      return;
    }

    // Tiered on heap pressure: two plane buffers hide both plane renders
    // inside the refresh wait; one hides the LSB render (its buffer is reused
    // for MSB after streaming); none falls back to the strip-scratch flow with
    // no overlap. Each buffer is only attempted when it leaves ~60 KB free so
    // the pass never starves concurrent allocations: the next page re-render
    // allocates through throwing std::string paths that abort() on OOM under
    // -fno-exceptions, so a plane buffer that "fits" but eats the render
    // headroom is worse than the strip fallback. Blocking panels skip the
    // buffers entirely (nothing to overlap).
    constexpr size_t PLANE_BUF_HEADROOM = 60000;
    // Free-heap alone ignores fragmentation: taking the largest block for a
    // plane can leave only slivers behind even when total headroom looks fine.
    // Require the block to fit the plane with 16 KB contiguous to spare, which
    // also keeps the advance-table batch scratch viable mid-render (same
    // rationale as BACKGROUND_BUILD_MIN_MAX_ALLOC).
    constexpr size_t PLANE_BUF_MAX_ALLOC_RESERVE = 16 * 1024;
    const auto planeBufFits = [planeBytes] {
      return ESP.getFreeHeap() >= planeBytes + PLANE_BUF_HEADROOM &&
             ESP.getMaxAllocHeap() >= planeBytes + PLANE_BUF_MAX_ALLOC_RESERVE;
    };
    auto lsbPlaneBuf = (overlapRefresh && planeBufFits()) ? makeUniqueNoThrow<uint8_t[]>(planeBytes) : nullptr;
    auto msbPlaneBuf = (lsbPlaneBuf && planeBufFits()) ? makeUniqueNoThrow<uint8_t[]>(planeBytes) : nullptr;

    if (lsbPlaneBuf) {
      if (!renderPlaneToBuffer(true, lsbPlaneBuf.get())) {
        cancelStaleGrayscale();
        return;
      }
      if (msbPlaneBuf && !renderPlaneToBuffer(false, msbPlaneBuf.get())) {
        cancelStaleGrayscale();
        return;
      }
      const auto tGrayRender = millis();

      renderer.waitRefreshComplete();
      const auto tWait = millis();

      if (lock.isStale()) {
        cancelStaleGrayscale();
        return;
      }

      renderer.writeGrayscalePlaneStrip(true, lsbPlaneBuf.get(), 0, gh);
      grayPlaneWritten = true;
      if (lock.isStale()) {
        cancelStaleGrayscale();
        return;
      }
      if (msbPlaneBuf) {
        renderer.writeGrayscalePlaneStrip(false, msbPlaneBuf.get(), 0, gh);
      } else {
        if (!renderPlaneToBuffer(false, lsbPlaneBuf.get())) {
          cancelStaleGrayscale();
          return;
        }
        renderer.writeGrayscalePlaneStrip(false, lsbPlaneBuf.get(), 0, gh);
      }
      if (lock.isStale()) {
        cancelStaleGrayscale();
        return;
      }
      const auto tGrayWrite = millis();

      if (lock.isStale()) {
        cancelStaleGrayscale();
        return;
      }
      renderer.setRenderMode(GfxRenderer::BW);
      renderer.displayGrayBuffer();
      const auto tGrayDisplay = millis();

      // BW framebuffer is intact; re-sync controller RAM for the next
      // differential page turn directly from it.
      renderer.cleanupGrayscaleWithFrameBuffer();
      const auto tEnd = millis();
      HeapTrace::stage("exit");
      HeapTrace::endPage();

      LOG_DBG("ERS",
              "Page render (tiled async): prewarm=%lums bw_render=%lums display=%lums gray_render=%lums "
              "wait=%lums gray_write=%lums gray_display=%lums cleanup=%lums total=%lums (planes buffered: %d)",
              tPrewarm - t0, tBwRender - tPrewarm, tDisplay - tBwRender, tGrayRender - tDisplay, tWait - tGrayRender,
              tGrayWrite - tWait, tGrayDisplay - tGrayWrite, tEnd - tGrayDisplay, tEnd - t0, msbPlaneBuf ? 2 : 1);
    } else {
      // Per-strip scratch tier: blocking panels (X3) and the OOM fallback.
      // The strip writes below need the panel idle, so wait out any pending
      // async refresh first (no-op on blocking panels).
      auto scratch = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(gwBytes) * STRIP_ROWS);
      renderer.waitRefreshComplete();
      if (lock.isStale()) {
        cancelStaleGrayscale();
        return;
      }
      if (!scratch) {
        LOG_ERR("ERS", "OOM: grayscale strip scratch (%d bytes); skipping AA this page", gwBytes * STRIP_ROWS);
        if (overlapRefresh) {
          // The BW refresh ran the shadow-free async path, so controller RAM's
          // differential baseline was never rebuilt. Even with AA skipped it must
          // be re-synced from the intact BW framebuffer, or the next differential
          // update diffs against stale contents.
          renderer.cleanupGrayscaleWithFrameBuffer();
        }
      } else {
        // Bands may be streamed in any order: X4 windows each via setRamArea,
        // X3 via PTL.
        renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
        for (int y = 0; y < gh; y += STRIP_ROWS) {
          const int rows = (gh - y < STRIP_ROWS) ? (gh - y) : STRIP_ROWS;
          renderer.beginStripTarget(scratch.get(), y, rows);
          renderer.clearScreen(0x00);
          const bool rendered = renderGrayscalePass();
          renderer.endStripTarget();
          if (!rendered || lock.isStale()) {
            cancelStaleGrayscale();
            return;
          }
          renderer.writeGrayscalePlaneStrip(true, scratch.get(), y, rows);
          grayPlaneWritten = true;
          if (lock.isStale()) {
            cancelStaleGrayscale();
            return;
          }
        }
        const auto tGrayLsb = millis();

        // MSB plane.
        renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
        for (int y = 0; y < gh; y += STRIP_ROWS) {
          const int rows = (gh - y < STRIP_ROWS) ? (gh - y) : STRIP_ROWS;
          renderer.beginStripTarget(scratch.get(), y, rows);
          renderer.clearScreen(0x00);
          const bool rendered = renderGrayscalePass();
          renderer.endStripTarget();
          if (!rendered || lock.isStale()) {
            cancelStaleGrayscale();
            return;
          }
          renderer.writeGrayscalePlaneStrip(false, scratch.get(), y, rows);
          grayPlaneWritten = true;
          if (lock.isStale()) {
            cancelStaleGrayscale();
            return;
          }
        }
        const auto tGrayMsb = millis();

        if (lock.isStale()) {
          cancelStaleGrayscale();
          return;
        }
        renderer.setRenderMode(GfxRenderer::BW);
        renderer.displayGrayBuffer();
        const auto tGrayDisplay = millis();

        // BW framebuffer is intact; re-sync controller RAM for the next
        // differential page turn directly from it.
        renderer.cleanupGrayscaleWithFrameBuffer();
        const auto tCleanup = millis();

        const auto tEnd = millis();
        HeapTrace::stage("exit");
        HeapTrace::endPage();
        LOG_DBG("ERS",
                "Page render (tiled): prewarm=%lums bw_render=%lums display=%lums gray_lsb=%lums "
                "gray_msb=%lums gray_display=%lums cleanup=%lums total=%lums",
                tPrewarm - t0, tBwRender - tPrewarm, tDisplay - tBwRender, tGrayLsb - tDisplay, tGrayMsb - tGrayLsb,
                tGrayDisplay - tGrayMsb, tCleanup - tGrayDisplay, tEnd - t0);
      }
    }
  } else {
    // Fallback path for a controller without strip support. grayscale rendering
    // TODO: Only do this if font supports it
    if (needsAnyGrayscale) {
      // Save the BW frame before the grayscale passes overwrite it, restore
      // after. Only needed when grayscale actually renders.
      if (!renderer.storeBwBuffer()) {
        LOG_ERR("ERS", "Failed to store BW buffer for grayscale render; skipping grayscale this page");
        const auto tEnd = millis();
        HeapTrace::stage("exit");
        HeapTrace::endPage();
        LOG_INF("PW", "page=%d prewarm_ms=%lu fails=%u render_ms=%lu free=%u max=%u", lastPaintedPage,
                static_cast<unsigned long>(tPrewarm - t0), pagePrewarmFails_,
                static_cast<unsigned long>(tEnd - tPrewarm), static_cast<unsigned>(ESP.getFreeHeap()),
                static_cast<unsigned>(ESP.getMaxAllocHeap()));
        LOG_DBG("ERS", "Page render: prewarm=%lums bw_render=%lums display=%lums total=%lums", tPrewarm - t0,
                tBwRender - tPrewarm, tDisplay - tBwRender, tEnd - t0);
        return;
      }
      const auto tBwStore = millis();

      const auto cancelStaleFallbackGrayscale = [&]() {
        renderer.setRenderMode(GfxRenderer::BW);
        renderer.restoreBwBuffer();
        LOG_DBG("ERS", "Cancelled stale grayscale page render");
      };

      if (lock.isStale()) {
        cancelStaleFallbackGrayscale();
        return;
      }

      renderer.clearScreen(0x00);
      renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
      if (!renderGrayscalePass()) {
        cancelStaleFallbackGrayscale();
        return;
      }
      if (lock.isStale()) {
        cancelStaleFallbackGrayscale();
        return;
      }
      renderer.copyGrayscaleLsbBuffers();
      const auto tGrayLsb = millis();

      if (lock.isStale()) {
        cancelStaleFallbackGrayscale();
        return;
      }

      // Render and copy to MSB buffer
      renderer.clearScreen(0x00);
      renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
      if (!renderGrayscalePass()) {
        cancelStaleFallbackGrayscale();
        return;
      }
      if (lock.isStale()) {
        cancelStaleFallbackGrayscale();
        return;
      }
      renderer.copyGrayscaleMsbBuffers();
      const auto tGrayMsb = millis();

      if (lock.isStale()) {
        cancelStaleFallbackGrayscale();
        return;
      }

      // display grayscale part
      renderer.displayGrayBuffer();
      const auto tGrayDisplay = millis();
      renderer.setRenderMode(GfxRenderer::BW);
      renderer.restoreBwBuffer();
      const auto tBwRestore = millis();

      if (lock.isStale()) {
        LOG_DBG("ERS", "Cancelled stale grayscale page render");
        return;
      }

      const auto tEnd = millis();
      HeapTrace::stage("exit");
      HeapTrace::endPage();
      LOG_DBG("ERS",
              "Page render: prewarm=%lums bw_render=%lums display=%lums bw_store=%lums "
              "gray_lsb=%lums gray_msb=%lums gray_display=%lums bw_restore=%lums total=%lums",
              tPrewarm - t0, tBwRender - tPrewarm, tDisplay - tBwRender, tBwStore - tDisplay, tGrayLsb - tBwStore,
              tGrayMsb - tGrayLsb, tGrayDisplay - tGrayMsb, tBwRestore - tGrayDisplay, tEnd - t0);
    } else {
      // No text AA and no images: BW frame already displayed above, no grayscale
      // to render, so no save/restore.
      const auto tEnd = millis();
      HeapTrace::stage("exit");
      HeapTrace::endPage();
      LOG_DBG("ERS", "Page render: prewarm=%lums bw_render=%lums display=%lums total=%lums", tPrewarm - t0,
              tBwRender - tPrewarm, tDisplay - tBwRender, tEnd - t0);
    }
  }
}

void EpubReaderActivity::renderStatusBar() const {
  // Calculate progress in book. Use the estimated total while a giant spine is still building so
  // "page X of Y" and the progress bar don't read off the small build watermark.
  // Display values are clamped so transient rebuild/OOM states cannot show negative counters.
  int currentPage = section ? section->currentPage + 1 : 0;
  // The footer must show the same frozen total as the menu, otherwise the denominator keeps
  // growing while a chapter is still being built ("1/4" then "2/6").
  int pageCount = section ? displayTotalPages() : 0;
  if (currentPage < 0) currentPage = 0;
  if (pageCount < 0) pageCount = 0;
  if (pageCount > 0 && currentPage > pageCount) currentPage = pageCount;
  if (pageCount == 0 && currentPage > 0) pageCount = currentPage;
  const float sectionChapterProg =
      (pageCount > 0) ? (static_cast<float>(currentPage) / static_cast<float>(pageCount)) : 0;
  const float bookProgress = epub->calculateProgress(currentSpineIndex, sectionChapterProg) * 100;
#ifdef ENABLE_SERIAL_LOG
  // Proof for the device log that the percentage shares the frozen denominator.
  LOG_INF("PCT", "spine=%d page=%d shownTotal=%d pct=%d", currentSpineIndex, currentPage, pageCount,
          clampPercent(static_cast<int>(bookProgress + 0.5f)));
#endif

  std::string title;

  int textYOffset = 0;
  const auto sb = SETTINGS.statusBarSpec();

  if (automaticPageTurnActive) {
    title = tr(STR_AUTO_TURN_ENABLED) + std::to_string(60 * 1000 / pageTurnDuration);

    // calculates textYOffset when rendering title in status bar
    const uint8_t statusBarHeight = UITheme::getInstance().getStatusBarHeight();

    // offsets text if no status bar or progress bar only
    if (statusBarHeight == 0 || statusBarHeight == UITheme::getInstance().getProgressBarHeight()) {
      textYOffset += UITheme::getInstance().getMetrics().statusBarVerticalMargin;
    }

  } else if (sb.titleMode == CrossPointSettings::STATUS_BAR_TITLE::CHAPTER_TITLE) {
    title = tr(STR_UNNAMED);
    const int tocIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
    if (tocIndex != -1) {
      const auto tocItem = epub->getTocItem(tocIndex);
      title = tocItem.title;
    }

  } else if (sb.titleMode == CrossPointSettings::STATUS_BAR_TITLE::BOOK_TITLE) {
    title = epub->getTitle();
  }

  GUI.drawStatusBar(renderer, bookProgress, currentPage, pageCount, title, 0, textYOffset, true, currentPageBookmarked,
                    section->isBuilding());
}

void EpubReaderActivity::navigateToHref(const std::string& hrefStr, const bool savePosition) {
  if (!epub) return;

  // Push current position onto saved stack
  if (savePosition && section && footnoteDepth < MAX_FOOTNOTE_DEPTH) {
    savedPositions[footnoteDepth] = {currentSpineIndex, section->currentPage};
    footnoteDepth++;
    LOG_DBG("ERS", "Saved position [%d]: spine %d, page %d", footnoteDepth, currentSpineIndex, section->currentPage);
  }

  // Extract fragment anchor (e.g. "#note1" or "chapter2.xhtml#note1")
  std::string anchor;
  const auto hashPos = hrefStr.find('#');
  if (hashPos != std::string::npos && hashPos + 1 < hrefStr.size()) {
    anchor = hrefStr.substr(hashPos + 1);
  }

  // Check for same-file anchor reference (#anchor only)
  bool sameFile = !hrefStr.empty() && hrefStr[0] == '#';

  int targetSpineIndex;
  if (sameFile) {
    targetSpineIndex = currentSpineIndex;
  } else {
    targetSpineIndex = epub->resolveHrefToSpineIndex(hrefStr);
  }

  if (targetSpineIndex < 0) {
    LOG_DBG("ERS", "Could not resolve href: %s", hrefStr.c_str());
    if (savePosition && footnoteDepth > 0) footnoteDepth--;  // undo push
    return;
  }

  {
    RenderLock lock(*this);
    pendingAnchor = std::move(anchor);
    currentSpineIndex = targetSpineIndex;
    nextPageNumber = 0;
    resetSection();
  }
  prioritizeNextReaderRender();
  requestUpdate();
  LOG_DBG("ERS", "Navigated to spine %d for href: %s", targetSpineIndex, hrefStr.c_str());
}

void EpubReaderActivity::restoreSavedPosition() {
  if (footnoteDepth <= 0) return;
  footnoteDepth--;
  const auto& pos = savedPositions[footnoteDepth];
  LOG_DBG("ERS", "Restoring position [%d]: spine %d, page %d", footnoteDepth, pos.spineIndex, pos.pageNumber);

  {
    RenderLock lock(*this);
    currentSpineIndex = pos.spineIndex;
    nextPageNumber = pos.pageNumber;
    resetSection();
  }
  prioritizeNextReaderRender();
  requestUpdate();
}

void EpubReaderActivity::loadCachedBookmarks() {
  cachedBookmarks.clear();
  if (!epub) {
    currentPageBookmarked = false;
    return;
  }

  BookmarkFile::load(epub->getPath(), cachedBookmarks);
  updateBookmarkFlag();
}

void EpubReaderActivity::addBookmark() {
  if (!section || !epub) {
    return;
  }
  LOG_DBG("ERS", "Toggle bookmark at spine %d, page %d", currentSpineIndex, section ? section->currentPage : -1);
  int currentPage;
  int pageCount;
  {
    RenderLock lock(*this);
    pageCount = section->estimatedTotalPages();
    currentPage = section->currentPage;
  }

  SavedProgressPosition progress = ProgressMapper::toSavedProgress(epub, getCurrentPosition());
  const ProgressRange pageRange = getPageProgressRange(epub, currentSpineIndex, currentPage, pageCount);

  const size_t bookmarkCountBeforeToggle = cachedBookmarks.size();
  cachedBookmarks.erase(std::remove_if(cachedBookmarks.begin(), cachedBookmarks.end(),
                                       [&](const BookmarkEntry& b) {
                                         return bookmarkMatchesProgress(b, currentSpineIndex, currentPage, pageCount,
                                                                        pageRange);
                                       }),
                        cachedBookmarks.end());
  if (cachedBookmarks.size() != bookmarkCountBeforeToggle) {
    bookmarkRemoved = true;
    currentPageBookmarked = false;
  } else {
    std::string pageText;
    if (currentPage >= 0 && currentPage < pageCount) {
      pageText = section->getTextFromSectionFile();
    }
    BookmarkEntry entry;
    entry.percentage = progress.percentage;
    entry.xpath = progress.xpath;
    entry.summary = BookmarkUtil::sanitizeBookmarkSummary(pageText);
    entry.computedSpineIndex = currentSpineIndex;
    entry.computedChapterPageCount = pageCount;
    entry.computedChapterProgress = currentPage;
    cachedBookmarks.insert(cachedBookmarks.begin(), entry);
    bookmarkRemoved = false;
    currentPageBookmarked = true;
  }

  if (!BookmarkFile::save(epub->getPath(), cachedBookmarks)) {
    LOG_ERR("ERS", "Failed to save bookmarks");
  }
  prioritizeNextReaderRender();
  requestUpdate();
}

void EpubReaderActivity::updateBookmarkFlag() {
  if (!section || !epub || cachedBookmarks.empty()) {
    currentPageBookmarked = false;
    return;
  }
  const int pageCount = section->estimatedTotalPages();
  const ProgressRange pageRange = getPageProgressRange(epub, currentSpineIndex, section->currentPage, pageCount);
  currentPageBookmarked = std::any_of(cachedBookmarks.begin(), cachedBookmarks.end(), [&](const BookmarkEntry& b) {
    return bookmarkMatchesProgress(b, currentSpineIndex, section->currentPage, pageCount, pageRange);
  });
}

ScreenshotInfo EpubReaderActivity::getScreenshotInfo() const {
  ScreenshotInfo info;
  info.readerType = ScreenshotInfo::ReaderType::Epub;
  if (epub) {
    snprintf(info.title, sizeof(info.title), "%s", epub->getTitle().c_str());
    info.spineIndex = currentSpineIndex;
  }
  if (section) {
    info.currentPage = section->currentPage + 1;
    // Screenshot metadata is user-visible, so it shows the same frozen total as the footer.
    info.totalPages = displayTotalPages();
    if (epub && epub->getBookSize() > 0 && info.totalPages > 0) {
      const float chapterProgress = static_cast<float>(section->currentPage) / static_cast<float>(info.totalPages);
      int pct = static_cast<int>(epub->calculateProgress(currentSpineIndex, chapterProgress) * 100.0f + 0.5f);
      if (pct < 0) pct = 0;
      if (pct > 100) pct = 100;
      info.progressPercent = pct;
    }
  }
  return info;
}

CrossPointPosition EpubReaderActivity::getCurrentPosition() const {
  const int currentPage = section ? section->currentPage : nextPageNumber;
  const int totalPages = section ? section->estimatedTotalPages() : cachedChapterTotalPageCount;
  std::optional<uint16_t> paragraphIndex;
  if (section && currentPage >= 0 && currentPage < section->pageCount) {
    const uint16_t paragraphPage =
        currentPage > 0 ? static_cast<uint16_t>(currentPage - 1) : static_cast<uint16_t>(currentPage);
    if (const auto pIdx = section->getParagraphIndexForPage(paragraphPage)) {
      paragraphIndex = *pIdx;
    }
  }

  CrossPointPosition localPos = {currentSpineIndex, currentPage, totalPages};
  if (paragraphIndex.has_value()) {
    localPos.paragraphIndex = *paragraphIndex;
    localPos.hasParagraphIndex = true;
  }
  return localPos;
}
