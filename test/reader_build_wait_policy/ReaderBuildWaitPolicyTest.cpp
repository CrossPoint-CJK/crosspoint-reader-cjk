#include <cassert>

#include "src/activities/reader/ReaderBuildWaitPolicy.h"

int main() {
  // A turn past the watermark of a section that already has pages: show the last built page
  // and keep the requested page pending instead of blocking on the indexing popup.
  {
    const ReaderBuildWaitPlan plan = planReaderBuildWait(false, 12);
    assert(plan.renderWatermarkPage);
    assert(plan.deferTargetPage);
    assert(!plan.drawIndexingPopup);
  }

  // Nothing laid out yet: there is no page to show, so the popup is the only option.
  {
    const ReaderBuildWaitPlan plan = planReaderBuildWait(false, 0);
    assert(!plan.renderWatermarkPage);
    assert(!plan.deferTargetPage);
    assert(plan.drawIndexingPopup);
  }

  // An anchor jump has no safe fallback destination even when pages exist.
  {
    const ReaderBuildWaitPlan plan = planReaderBuildWait(true, 12);
    assert(!plan.renderWatermarkPage);
    assert(!plan.deferTargetPage);
    assert(plan.drawIndexingPopup);
  }

  // Anchor pending wins over a non-empty watermark, and a negative watermark is treated as empty.
  {
    const ReaderBuildWaitPlan plan = planReaderBuildWait(true, 0);
    assert(plan.drawIndexingPopup);
    const ReaderBuildWaitPlan negative = planReaderBuildWait(false, -1);
    assert(negative.drawIndexingPopup);
    assert(!negative.renderWatermarkPage);
  }

  return 0;
}
