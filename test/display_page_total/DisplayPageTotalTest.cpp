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

  // The build finishing must NOT change the number: a moving denominator is exactly the
  // behaviour the user reported.
  require(total.resolve(false, 3, 9, 30) == 4, "a finished build must keep the frozen total");
  require(total.resolve(false, 3, 9, 30) == 4, "the frozen total must not change afterwards");
  require(total.shown() == 4, "the shown value stays what was first displayed");

  // A different chapter starts a fresh freeze.
  require(total.resolve(true, 4, 7, 0) == 7, "a new chapter freezes its own estimate");
  require(total.resolve(true, 4, 11, 0) == 7, "while building the frozen total must not change");
  require(total.resolve(false, 4, 11, 40) == 7, "finishing chapter 4 must not move its shown total");

  // Re-entering the reader resets the freeze.
  total.reset();
  require(total.resolve(true, 4, 12, 0) == 12, "after reset the estimate is taken again");

  // Building and finished must not alternate the number: 20 calls with the build state
  // flipping must all return the same value (the larger one, monotonic).
  DisplayPageTotal toggling;
  const int toggled = toggling.resolve(true, 9, 5, 0);
  for (int i = 0; i < 20; ++i) {
    const int value = toggling.resolve(i % 2 == 0, 9, 5 + i, 30);
    require(value >= toggled, "the displayed total must never shrink");
    require(value == toggled, "the displayed total must stay exactly what was first shown");
  }
  require(toggling.resolve(true, 9, 12, 30) == toggled, "a later extension build must not move the shown total");

  // An early estimate of 0 still counts as frozen: later estimates must not re-freeze.
  DisplayPageTotal zeroFirst;
  require(zeroFirst.resolve(true, 2, 0, 0) == 0, "a zero estimate is still a frozen value");
  require(zeroFirst.frozen(), "a zero estimate must mark the section frozen");
  require(zeroFirst.resolve(true, 2, 8, 0) == 0, "while building the zero estimate stays frozen");
  require(zeroFirst.resolve(false, 2, 8, 99) == 0, "even the exact count must not move a frozen zero");

  // Boundary 1: switching chapters adopts the new chapter's own first value, never the
  // previous chapter's number.
  DisplayPageTotal chapters;
  require(chapters.resolve(true, 1, 40, 0) == 40, "chapter 1 starts at its own estimate");
  require(chapters.resolve(false, 1, 63, 12) == 40, "chapter 1 keeps its frozen total");
  require(chapters.resolve(true, 2, 5, 0) == 5, "chapter 2 must show its own value, not chapter 1's 40");
  require(chapters.resolve(false, 2, 9, 20) == 5, "chapter 2 keeps its own frozen total");

  // Boundary 2: first display after the section is already complete uses the exact count.
  DisplayPageTotal complete;
  require(complete.resolve(false, 7, 6, 30) == 30, "an already-complete section shows its exact count");
  require(complete.resolve(true, 7, 11, 30) == 30, "an extension build must not change it");
  require(complete.resolve(false, 7, 11, 30) == 30, "the exact count stays put");

  // The device sequence that broke the previous version: same spine, estimates climbing,
  // then a jump in the estimate, then the build finishing.
  DisplayPageTotal device;
  require(device.resolve(true, 253, 40, 1) == 40, "device: first shown total is the estimate");
  for (const int estimated : {50, 63, 75, 109}) {
    require(device.resolve(true, 253, estimated, 8) == 40, "device: climbing estimates must not move shown");
  }
  require(device.resolve(false, 253, 1, 1) == 40, "device: finishing the build must not move shown");

  // Reversal guard: without the freeze the value would follow the estimate.
  DisplayPageTotal unfrozen;
  const int first = unfrozen.resolve(true, 1, 4, 0);
  const int second = unfrozen.resolve(true, 1, 6, 0);
  require(first <= second, "the same section must not report a shrinking displayed total");

  // Sync/persistence use the live total, never the frozen display one: freezing 4 for a
  // chapter that really has 40 pages must not leak into progress.bin or the sync payload.
  require(liveTotalPages(true, 4, 0) == 4, "while building the live total is the estimate");
  require(liveTotalPages(false, 4, 40) == 40, "a finished chapter reports its real page count");
  DisplayPageTotal display;
  require(display.resolve(true, 1, 4, 0) == 4, "display freezes the early estimate");
  require(display.resolve(false, 1, 4, 40) == 4, "display keeps showing the frozen 4");
  require(liveTotalPages(false, 4, 40) == 40, "the sync value stays 40 while the display stays 4");
  require(display.shown() != liveTotalPages(false, 4, 40), "display and sync must be allowed to differ");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("DISPLAY_PAGE_TOTAL_OK\n");
  return 0;
}
