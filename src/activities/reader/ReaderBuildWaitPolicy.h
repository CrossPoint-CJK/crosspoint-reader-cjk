#pragma once

// Decides what a page render does when the requested page is still being laid out.
// A building section's pageCount is a watermark, not the chapter total, so a turn past
// it used to block on the indexing popup until the watermark caught up.
struct ReaderBuildWaitPlan {
  bool renderWatermarkPage = false;  // paint the last built page instead of waiting
  bool deferTargetPage = false;      // keep the turn pending and jump once it is built
  bool drawIndexingPopup = false;    // no safe page to show yet
};

inline ReaderBuildWaitPlan planReaderBuildWait(const bool anchorPending, const int pageCount) {
  ReaderBuildWaitPlan plan;
  if (anchorPending || pageCount <= 0) {
    plan.drawIndexingPopup = true;
    return plan;
  }
  plan.renderWatermarkPage = true;
  plan.deferTargetPage = true;
  return plan;
}
