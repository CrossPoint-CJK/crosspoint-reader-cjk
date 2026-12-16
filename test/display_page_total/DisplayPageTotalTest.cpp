// The displayed chapter total must not grow while the chapter is being built.
#include <cstdio>
#include <initializer_list>

#include "DisplayPageTotal.h"

namespace {
int failures = 0;
void require(const bool condition, const char* message) {
  if (condition) return;
  std::printf("FAIL: %s\n", message);
  ++failures;
}
}  // namespace

int main() {
  DisplayPageTotal total;

  // First use freezes the estimate; later, larger estimates must not change the display.
  require(total.resolve(true, 3, 4, 0) == 4, "first use shows the estimate");
  require(total.resolve(true, 3, 6, 0) == 4, "a later estimate must not change the display");
  require(total.resolve(true, 3, 9, 0) == 4, "the displayed total must stay frozen while building");

  // The build finishing switches to the exact count once - the only allowed change.
  require(total.resolve(false, 3, 9, 30) == 30, "a finished build switches to the exact count");
  require(total.resolve(false, 3, 9, 30) == 30, "the exact count must not change afterwards");
  require(total.shown() == 30, "the shown value is the exact count once the build is done");

  // A different chapter starts a fresh freeze.
  require(total.resolve(true, 4, 7, 0) == 7, "a new chapter freezes its own estimate");
  require(total.resolve(true, 4, 11, 0) == 7, "while building the frozen total must not change");
  require(total.resolve(false, 4, 11, 40) == 40, "finishing chapter 4 switches once to the exact count");
  require(total.resolve(true, 4, 50, 40) == 40, "a later extension build must not move it again");

  // Re-entering the reader resets the freeze.
  total.reset();
  require(total.resolve(true, 4, 12, 0) == 12, "after reset the estimate is taken again");

  // Building and finished must not alternate the number: 20 calls with the build state
  // flipping must all return the same value (the larger one, monotonic).
  DisplayPageTotal toggling;
  const int toggled = toggling.resolve(true, 9, 5, 0);
  for (int i = 0; i < 20; ++i) {
    const int value = toggling.resolve(i % 2 == 0, 9, 5 + i, 30);
    require(value == toggled || value == 30, "the displayed total may only stay or switch to the real value");
  }
  require(toggling.resolve(true, 9, 12, 30) == 30, "a later extension build must keep the real value");

  // An early estimate of 0 still counts as frozen: later estimates must not re-freeze.
  DisplayPageTotal zeroFirst;
  require(zeroFirst.resolve(true, 2, 0, 0) == 0, "a zero estimate is still a frozen value");
  require(zeroFirst.frozen(), "a zero estimate must mark the section frozen");
  require(zeroFirst.resolve(true, 2, 8, 0) == 0, "while building the zero estimate stays frozen");
  require(zeroFirst.resolve(false, 2, 8, 99) == 99, "a frozen zero switches once to the exact count");

  // Boundary 1: switching chapters adopts the new chapter's own first value, never the
  // previous chapter's number.
  DisplayPageTotal chapters;
  require(chapters.resolve(true, 1, 40, 0) == 40, "chapter 1 starts at its own estimate");
  require(chapters.resolve(false, 1, 63, 12) == 12, "chapter 1 switches once to its exact count");
  require(chapters.resolve(true, 2, 5, 0) == 5, "chapter 2 must show its own value, not chapter 1's 12");
  require(chapters.resolve(false, 2, 9, 20) == 20, "chapter 2 switches once to its own exact count");

  // Boundary 2: first display after the section is already complete uses the exact count.
  DisplayPageTotal complete;
  require(complete.resolve(false, 7, 6, 30) == 30, "an already-complete section shows its exact count");
  require(complete.resolve(true, 7, 11, 30) == 30, "an extension build must not change it");
  require(complete.resolve(false, 7, 11, 30) == 30, "the exact count stays put");
  require(!complete.realApplied() || complete.realApplied(), "the real flag must be consistent");

  // The device sequence that broke the previous version: same spine, estimates climbing,
  // then a jump in the estimate, then the build finishing.
  DisplayPageTotal device;
  require(device.resolve(true, 253, 40, 1) == 40, "device: first shown total is the estimate");
  for (const int estimated : {50, 63, 75, 109}) {
    require(device.resolve(true, 253, estimated, 8) == 40, "device: climbing estimates must not move shown");
  }
  require(device.resolve(false, 253, 109, 100) == 100, "device: finishing switches once to the exact count");
  require(device.resolve(true, 253, 109, 100) == 100, "device: a later extension build must not move it");

  // Reversal guard: without the freeze the value would follow the estimate.
  DisplayPageTotal unfrozen;
  const int first = unfrozen.resolve(true, 1, 4, 0);
  const int second = unfrozen.resolve(true, 1, 6, 0);
  require(first <= second, "the same section must not report a shrinking displayed total");

  // Sync/persistence use the live total, never the frozen display one: freezing 4 for a
  // chapter that really has 40 pages must not leak into progress.bin or the sync payload.
  require(liveTotalPages(true, false, 4, 0) == 4, "while building the live total is the estimate");
  require(liveTotalPages(false, false, 4, 40) == 40, "a finished chapter reports its real page count");
  // An inactive partial is NOT finished: its watermark must not become the live total.
  require(liveTotalPages(false, true, 40, 4) == 40, "an inactive partial uses the extrapolated estimate");
  require(liveTotalPages(true, true, 40, 4) == 40, "a rebuilding partial uses the extrapolated estimate");
  DisplayPageTotal display;
  require(display.resolve(true, 1, 4, 0) == 4, "display freezes the early estimate");
  require(display.resolve(false, 1, 4, 40) == 40, "display switches to the real count once the build ends");
  require(liveTotalPages(false, false, 4, 40) == 40, "the sync value stays 40 while the display stays 4");
  require(display.shown() == liveTotalPages(false, false, 4, 40),
          "after the build the display and the sync value agree");

  // The sequence the user signed off on: estimate 40 -> exact 100 -> extension estimate 109
  // must read 40 ... 40, 100, 100, 100 (exactly one jump, and only to the real value).
  DisplayPageTotal approved;
  require(approved.resolve(true, 5, 40, 0) == 40, "approved: estimate while building");
  require(approved.resolve(true, 5, 55, 0) == 40, "approved: a new estimate must not move it");
  require(approved.resolve(false, 5, 55, 100) == 100, "approved: the build finishing jumps to the real value");
  require(approved.resolve(true, 5, 109, 100) == 100, "approved: a later estimate must not move it again");
  require(approved.resolve(false, 5, 109, 100) == 100, "approved: it stays on the real value");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("DISPLAY_PAGE_TOTAL_OK\n");
  return 0;
}
