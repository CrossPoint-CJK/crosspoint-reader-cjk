#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <cassert>
#include <memory>
#include <string>
#include <vector>

#include "GfxRenderer.h"
#include "MappedInputManager.h"

class Activity;    // forward declaration
class RenderLock;  // forward declaration

enum class HomeMenuItem { NONE, FILE_BROWSER, RECENTS, OPDS_BROWSER, FILE_TRANSFER, SETTINGS_MENU };

/**
 * ActivityManager
 *
 * This mirrors the same concept of Activity in Android, where an activity represents a single screen of the UI. The
 * manager is responsible for launching activities, and ensuring that only one activity is active at a time.
 *
 * It also provides a stack mechanism to allow activities to launch sub-activities and get back the results when the
 * sub-activity is done. For example, the WebServer activity can launch a WifiSelect activity to let the user choose a
 * wifi network, and get back the selected network when the user is done.
 *
 * Main differences from Android's ActivityManager:
 * - No onPause/onResume, since we don't have a concept of background activities
 * - onActivityResult is implemented via a callback instead of a separate method, for simplicity
 */
class ActivityManager {
  friend class RenderLock;

 protected:
  GfxRenderer& renderer;
  MappedInputManager& mappedInput;
  std::vector<std::unique_ptr<Activity>> stackActivities;
  std::unique_ptr<Activity> currentActivity;

  void exitActivity(const RenderLock& lock);

  // Pending activity to be launched on next loop iteration
  std::unique_ptr<Activity> pendingActivity;
  enum class PendingAction { None, Push, Pop, Replace };
  PendingAction pendingAction = PendingAction::None;

  bool appStateSavePending = false;
  unsigned long lastUserInputMs = 0UL;
  unsigned long lastDeferredPersistenceAttemptMs = 0UL;
  static constexpr unsigned long DEFERRED_PERSIST_IDLE_MS = 3000UL;
  static constexpr unsigned long DEFERRED_PERSIST_RETRY_MS = 1000UL;

  void flushDeferredPersistence();

  // Task to render and display the activity
  TaskHandle_t renderTaskHandle = nullptr;
  static void renderTaskTrampoline(void* param);
  [[noreturn]] virtual void renderTaskLoop();
  void updateReaderUiGlyphCacheMode();

  // Set by requestUpdateAndWait(); read and cleared by the render task after render completes.
  // Note: only one waiting task is supported at a time
  TaskHandle_t waitingTaskHandle = nullptr;

  // Mutex to protect rendering operations from race conditions
  // Must only be used via RenderLock
  SemaphoreHandle_t renderingMutex = nullptr;

  // Bumped whenever new input supersedes the render currently in progress.
  // Long-running render paths use this through RenderLock to stop at a safe
  // boundary instead of making activity transitions wait for stale work.
  std::atomic<uint32_t> renderGeneration{0};

  void invalidateRender() { renderGeneration.fetch_add(1, std::memory_order_relaxed); }

  // Whether to trigger a render after the current loop(). Both the main and
  // render tasks may set it; atomic access coalesces concurrent requests.
  std::atomic<bool> requestedUpdate{false};

  // State/completion serials let loop() distinguish a staged current frame
  // from one that input has already superseded. A boolean can lose the race
  // where a new notification arrives as the render task clears it.
  std::atomic<uint32_t> renderRequestSerial{0};
  std::atomic<uint32_t> completedRenderSerial{0};

  // Protected by activityManagerSpinlock together with waitingTaskHandle.
  uint32_t waitingRenderSerial = 0;

  // UI faces are released once when a reader activity takes over and restored once when it
  // hands back, so the reader never pays for the 12pt/10pt menu faces. Tracked here because
  // needsReaderFontMemory() alone flips during a single reading session and would thrash.
  bool uiFacesReleasedForReading = false;
  bool uiFaceRestoreDeferred = false;

  void notifyRenderTask();

 public:
  explicit ActivityManager(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : renderer(renderer), mappedInput(mappedInput), renderingMutex(xSemaphoreCreateMutex()) {
    assert(renderingMutex != nullptr && "Failed to create rendering mutex");
    stackActivities.reserve(10);
  }
  ~ActivityManager() { assert(false); /* should never be called */ };

  void begin();
  void loop();

  // Will replace currentActivity and drop all activities on stack
  void replaceActivity(std::unique_ptr<Activity>&& newActivity);

  // goTo... functions are convenient wrapper for replaceActivity()
  void goToFileTransfer();
  void goToSettings();
  void goToFileBrowser(std::string path = {});
  void goToRecentBooks();
  void goToBrowser();
  void goToReader(std::string path);
  void goToFontDownload();
  void goToSleep(bool fromTimeout = false);
  void goToBoot();
  void goToFullScreenMessage(std::string message, EpdFontFamily::Style style = EpdFontFamily::REGULAR);
  void goToCrashReport();
  void goHome(HomeMenuItem initialMenuItem = HomeMenuItem::NONE);

  // Reader teardown updates crash-recovery state while ActivityManager holds
  // RenderLock. Delay its SD write until the UI has been idle instead.
  void queueAppStateSave() { appStateSavePending = true; }

  // Sleep is an explicit persistence boundary. Normal interaction stays
  // asynchronous, but after the outgoing activity has exited this commits its
  // queued progress and crash-recovery state before deep sleep starts.
  void flushDeferredPersistenceBeforeSleep();

  // This will move current activity to stack instead of deleting it
  void pushActivity(std::unique_ptr<Activity>&& activity);

  // Remove the currentActivity, returning the last one on stack
  // Note: if popActivity() on last activity on the stack, we will goHome()
  void popActivity();

  bool preventAutoSleep() const;
  bool isReaderActivity() const;
  bool handleForcedRefresh();
  bool skipLoopDelay() const;

  // Mark the active render and any staged framebuffer as stale without
  // scheduling a replacement. Input paths use this to let an in-progress
  // reader render release RenderLock before the action is finalized on
  // button/touch release.
  void cancelCurrentRender() {
    invalidateRender();
    renderRequestSerial.fetch_add(1, std::memory_order_relaxed);
  }

  // Reader interaction marks the generation requested immediately afterward,
  // so optional quality work can stay out of the user-visible path.
  uint32_t nextRenderGeneration() const { return renderGeneration.load(std::memory_order_relaxed) + 1; }

  // If immediate is true, the update will be triggered immediately.
  // Otherwise, it will be deferred until the end of the current loop iteration.
  void requestUpdate(bool immediate = false);

  // Trigger a render and block until it completes.
  // Must NOT be called from the render task or while holding a RenderLock.
  // timeoutMs == 0 waits indefinitely (default); otherwise returns after the
  // given timeout even if the paint has not landed (caller must retry or
  // proceed — used on the boot path so a stuck first paint can never strand
  // the device before input handling starts).
  void requestUpdateAndWait(uint32_t timeoutMs = 0);
};

extern ActivityManager activityManager;  // singleton, to be defined in main.cpp
