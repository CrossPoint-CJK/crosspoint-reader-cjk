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
  require(total.frozenForTest() == -1, "the freeze must be dropped once the exact count is known");

  // A different chapter starts a fresh freeze.
  require(total.resolve(true, 4, 7, 0) == 7, "a new chapter freezes its own estimate");
  require(total.resolve(true, 4, 11, 0) == 7, "the new chapter's total must stay frozen too");

  // Re-entering the reader resets the freeze.
  total.reset();
  require(total.resolve(true, 4, 12, 0) == 12, "after reset the estimate is taken again");

  // Reversal guard: without the freeze the value would follow the estimate.
  DisplayPageTotal unfrozen;
  const int first = unfrozen.resolve(true, 1, 4, 0);
  const int second = unfrozen.resolve(true, 1, 6, 0);
  require(first == second, "the same section must report the same displayed total");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("DISPLAY_PAGE_TOTAL_OK\n");
  return 0;
}
