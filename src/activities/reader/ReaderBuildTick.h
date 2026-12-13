#pragma once

#include <cstddef>

// One deferred reader work tick while a section build is in flight.
// Ordering contract: paint the freshest available page before laying out more, run at most
// one bounded build slice, then serve the pending page the build may have unlocked.
struct ReaderBuildTickPlan {
  bool paint = false;
  int paintPage = -1;
  bool build = false;
  int pages = 0;
  int parseSteps = 0;
  size_t parseBytes = 0;
  bool servePending = false;
};

struct ReaderBuildTickInput {
  bool building = false;
  bool waiting = false;
  bool heapOk = false;
  bool targetPending = false;   // a turn or resume is waiting for a page past the watermark
  bool alreadyPainted = false;  // this pending target already got its fallback frame
  bool anchorPending = false;
  int targetPage = 0;  // page the reader wants; painted first when the watermark covers it
  int displayedPage = -1;
  int pageCount = 0;
  int foregroundPages = 0;
  int foregroundParseSteps = 0;
  size_t foregroundParseBytes = 0;
  int backgroundPages = 0;
  int backgroundParseSteps = 0;
  size_t backgroundParseBytes = 0;
};

inline ReaderBuildTickPlan planReaderBuildTick(const ReaderBuildTickInput& in) {
  ReaderBuildTickPlan plan;
  if (!in.building) return plan;
  // A waiting turn repaints as soon as the wanted page is covered, or the watermark page if not.
  if (!in.anchorPending && in.targetPending && !in.alreadyPainted && in.pageCount > 0) {
    const int page = in.targetPage < in.pageCount ? in.targetPage : in.pageCount - 1;
    plan.paint = page != in.displayedPage;
    plan.paintPage = plan.paint ? page : -1;
  }
  plan.build = in.waiting || in.heapOk;
  if (plan.build) {
    plan.pages = in.waiting ? in.foregroundPages : in.backgroundPages;
    plan.parseSteps = in.waiting ? in.foregroundParseSteps : in.backgroundParseSteps;
    plan.parseBytes = in.waiting ? in.foregroundParseBytes : in.backgroundParseBytes;
  }
  plan.servePending = plan.build && in.targetPending;
  return plan;
}

// Executes a plan: paint (once), then one build slice, then the pending-page service hook.
// Returns the build result so callers keep their existing error handling.
template <typename PaintFn, typename BuildFn, typename ServeFn>
bool runReaderBuildTick(const ReaderBuildTickPlan& plan, PaintFn&& paint, BuildFn&& build, ServeFn&& serve) {
  if (plan.paint && plan.paintPage >= 0) paint(plan.paintPage);
  if (!plan.build) return false;
  const bool progressed = build(plan.pages, plan.parseSteps, plan.parseBytes);
  // A cancelled or failed slice leaves the pending page untouched for the caller's error path.
  if (progressed && plan.servePending) serve();
  return progressed;
}
