#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "src/activities/reader/ReaderBuildTick.h"

namespace {

// Minimal build-loop fixture: a watermark page count, one page per slice, and a log of the
// calls the deferred tick makes so the ordering can be asserted.
struct BuildLoopFixture {
  int pageCount = 3;    // watermark
  int currentPage = 2;  // page on screen
  int lastPainted = 2;
  int fallbackPaintedFor = -1;
  std::optional<uint16_t> pending;
  std::vector<std::string> calls;
  int buildCalls = 0;
  int lastPages = -1;
  int lastSteps = -1;
  size_t lastBytes = 0;

  void paint(const int page) {
    calls.push_back("paint:" + std::to_string(page));
    currentPage = page;
    lastPainted = page;
    fallbackPaintedFor = pending ? static_cast<int>(*pending) : page;
    if (pending && static_cast<int>(*pending) == page) pending.reset();
  }

  bool build(const int pages, const int parseSteps, const size_t parseBytes) {
    calls.push_back("build");
    ++buildCalls;
    lastPages = pages;
    lastSteps = parseSteps;
    lastBytes = parseBytes;
    pageCount += pages > 0 ? 1 : 0;
    return true;
  }

  void serve() {
    calls.push_back("serve");
    if (pending && static_cast<int>(*pending) < pageCount) {
      pending.reset();
      fallbackPaintedFor = -1;
    }
  }

  ReaderBuildTickInput input(const bool waiting) const {
    ReaderBuildTickInput in;
    in.building = true;
    in.waiting = waiting;
    in.heapOk = true;
    in.targetPending = true;
    in.targetPage = pending ? static_cast<int>(*pending) : currentPage;
    in.alreadyPainted = pending && in.targetPage == fallbackPaintedFor;
    in.displayedPage = lastPainted;
    in.pageCount = pageCount;
    in.foregroundPages = 1;
    in.foregroundParseSteps = 4;
    in.foregroundParseBytes = 1024;
    in.backgroundPages = 1;
    in.backgroundParseSteps = 8;
    in.backgroundParseBytes = 1024;
    return in;
  }

  void tick(const bool waiting, const bool buildBeforePaint = false) {
    const ReaderBuildTickPlan plan = planReaderBuildTick(input(waiting));
    if (buildBeforePaint) {
      // The pre-change order: lay out first, paint afterwards.
      if (plan.build) build(plan.pages, plan.parseSteps, plan.parseBytes);
      if (plan.paint) paint(plan.paintPage);
      return;
    }
    runReaderBuildTick(
        plan, [this](int page) { paint(page); },
        [this](int pages, int steps, size_t bytes) { return build(pages, steps, bytes); }, [this] { serve(); });
  }
};

int countCalls(const std::vector<std::string>& calls, const std::string& value) {
  int count = 0;
  for (const auto& call : calls) {
    if (call == value) ++count;
  }
  return count;
}

// Target inside the watermark: paint it first, then one bounded slice.
void targetInsideWatermark() {
  BuildLoopFixture fixture;
  fixture.pageCount = 6;
  fixture.currentPage = 3;
  fixture.lastPainted = 2;
  fixture.tick(true);

  assert((fixture.calls == std::vector<std::string>{"paint:3", "build", "serve"}));
  assert(countCalls(fixture.calls, "build") == 1);
  assert(countCalls(fixture.calls, "serve") == 1);
  assert(fixture.lastPages == 1 && fixture.lastSteps == 4 && fixture.lastBytes == 1024);
  assert(fixture.currentPage == 3 && fixture.lastPainted == 3);
  assert(!fixture.pending);
}

// Target beyond the watermark: paint the last built page first, keep the target pending for
// exactly one fallback frame, and only drop it once the build reaches it.
void targetBeyondWatermark() {
  BuildLoopFixture fixture;
  fixture.pageCount = 4;
  fixture.currentPage = 2;
  fixture.lastPainted = 2;
  fixture.pending = 9;
  fixture.tick(true);

  assert((fixture.calls == std::vector<std::string>{"paint:3", "build", "serve"}));
  assert(fixture.lastPages == 1 && fixture.lastSteps == 4 && fixture.lastBytes == 1024);
  assert(fixture.pending && *fixture.pending == 9);  // not yet reached, still pending

  for (int i = 0; i < 6 && fixture.pending; ++i) {
    fixture.calls.clear();
    fixture.tick(true);
    // Exactly one slice per tick, and it comes after any repaint of this turn.
    assert(countCalls(fixture.calls, "build") == 1);
    assert(countCalls(fixture.calls, "serve") == 1);
    assert(fixture.calls.front() != "serve" && fixture.calls.back() == "serve");
  }
  assert(!fixture.pending);  // served once the watermark covered it
}

// Background ticks keep the background budget; a served target stops the repaint.
void backgroundBudgetAndServedTarget() {
  BuildLoopFixture fixture;
  fixture.pageCount = 5;
  fixture.currentPage = 4;
  fixture.lastPainted = 4;
  fixture.tick(false);
  assert(fixture.buildCalls == 1);
  assert(fixture.lastPages == 1 && fixture.lastSteps == 8 && fixture.lastBytes == 1024);
  assert((fixture.calls == std::vector<std::string>{"build", "serve"}));  // nothing to repaint

  fixture.calls.clear();
  fixture.pending = 2;
  fixture.fallbackPaintedFor = -1;
  fixture.tick(true);
  assert((fixture.calls == std::vector<std::string>{"paint:2", "build", "serve"}));
  assert(!fixture.pending);
}

// An anchor jump has no fallback destination, so it never repaints a watermark page.
void anchorPendingNeverPaints() {
  BuildLoopFixture fixture;
  fixture.pageCount = 6;
  fixture.currentPage = 3;
  fixture.lastPainted = 2;
  ReaderBuildTickInput in = fixture.input(true);
  in.anchorPending = true;
  const ReaderBuildTickPlan plan = planReaderBuildTick(in);
  assert(!plan.paint && plan.paintPage == -1);
  assert(plan.build);
}

// The assertion has teeth: the pre-change order (build, then paint) fails the same check.
void preChangeOrderFails() {
  BuildLoopFixture fixture;
  fixture.pageCount = 6;
  fixture.currentPage = 3;
  fixture.lastPainted = 2;
  fixture.tick(true, true);
  assert(fixture.calls.size() == 2);
  assert(fixture.calls[0] == "build");  // wrong order, as before the fix
  assert(fixture.calls[1] == "paint:3");
}

}  // namespace

int main() {
  targetInsideWatermark();
  targetBeyondWatermark();
  backgroundBudgetAndServedTarget();
  anchorPendingNeverPaints();
  preChangeOrderFails();
  return 0;
}
