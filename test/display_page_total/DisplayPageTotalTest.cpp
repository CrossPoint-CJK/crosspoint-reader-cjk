// The displayed chapter total must not grow while the chapter is being built.
#include <cstdio>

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

  // The build finishing switches to the exact count, and stays there.
  require(total.resolve(false, 3, 9, 30) == 30, "a finished build shows the exact count");
  require(total.resolve(false, 3, 9, 30) == 30, "the exact count must not change");
  require(total.shown() == 30, "the shown value must be the exact count once the build is done");

  // A different chapter starts a fresh freeze.
  require(total.resolve(true, 4, 7, 0) == 7, "a new chapter freezes its own estimate");
  require(total.resolve(true, 4, 11, 0) == 7, "while building the frozen total must not change");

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
    require(value == 30 || value == toggled, "the displayed total must stay one of the known values");
  }
  require(toggling.resolve(true, 9, 12, 30) == 30, "a later extension build must not shrink the shown total");

  // An early estimate of 0 still counts as frozen: later estimates must not re-freeze.
  DisplayPageTotal zeroFirst;
  require(zeroFirst.resolve(true, 2, 0, 0) == 0, "a zero estimate is still a frozen value");
  require(zeroFirst.frozen(), "a zero estimate must mark the section frozen");
  require(zeroFirst.resolve(true, 2, 8, 0) == 0, "while building the zero estimate stays frozen");

  // Boundary 1: switching chapters must adopt the new chapter's own first value, never
  // the previous chapter's number.
  DisplayPageTotal chapters;
  require(chapters.resolve(true, 1, 40, 0) == 40, "chapter 1 starts at its own estimate");
  require(chapters.resolve(false, 1, 63, 12) == 12, "chapter 1 switches to its exact count");
  require(chapters.resolve(true, 2, 5, 0) == 5, "chapter 2 must show its own estimate, not chapter 1's 12");
  require(chapters.resolve(false, 2, 9, 20) == 20, "chapter 2 switches to its own exact count");

  // Boundary 2: once the exact count is known, a later extension build must not change it.
  DisplayPageTotal finished;
  require(finished.resolve(true, 7, 4, 0) == 4, "chapter freezes its estimate");
  require(finished.resolve(false, 7, 6, 30) == 30, "chapter switches to the exact count");
  require(finished.resolve(true, 7, 11, 30) == 30, "an extension build must keep the exact count");
  require(finished.resolve(false, 7, 11, 30) == 30, "the exact count stays put");

  // Reversal guard: without the freeze the value would follow the estimate.
  DisplayPageTotal unfrozen;
  const int first = unfrozen.resolve(true, 1, 4, 0);
  const int second = unfrozen.resolve(true, 1, 6, 0);
  require(first <= second, "the same section must not report a shrinking displayed total");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("DISPLAY_PAGE_TOTAL_OK\n");
  return 0;
}
