// Host test: a Home menu move must clear the row the last render highlighted, even when the
// recent-books count changed between renders. The model keeps a framebuffer of menu rows and
// applies each render's decision; after every render exactly one row (the current selection)
// may be filled. The old derivation (selector - current recentBooks size) leaves the previous
// row filled next to the new one, which is the reported "multiple active rows".
#include <algorithm>
#include <cstdio>
#include <vector>

#include "HomeMenuUpdate.h"

static int failures = 0;
static void require(const bool condition, const char* message) {
  if (condition) return;
  std::printf("FAIL: %s\n", message);
  ++failures;
}

namespace {

struct RowState {
  HomeMenuRenderState last;
  std::vector<bool> filled;
  bool coverSelected = false;
  int menuIndex = -1;
};

// Apply one render using the fixed decision; returns the decision for inspection.
HomeMenuUpdateDecision applyFixed(RowState& state, const bool coverSelected, const int menuIndex, const int recentCount,
                                  const bool continueInMenu, const int menuItemCount) {
  const HomeMenuUpdateDecision decision = decideHomeMenuUpdate(
      state.last, /*firstRenderDone=*/state.last.lastRenderedMenuIndex >= 0 || state.last.lastRenderedCoverSelected,
      /*fullRedrawRequired=*/false, coverSelected, menuIndex, recentCount, continueInMenu, menuItemCount);
  if (decision.menuOnlyPartial) {
    const int first = std::min(decision.previousMenuIndex, decision.currentMenuIndex);
    const int lastRow = std::max(decision.previousMenuIndex, decision.currentMenuIndex);
    for (int i = first; i <= lastRow; ++i) state.filled[static_cast<size_t>(i)] = i == decision.currentMenuIndex;
  } else {
    for (auto&& row : state.filled) row = false;
    if (decision.currentMenuIndex >= 0) state.filled[static_cast<size_t>(decision.currentMenuIndex)] = true;
  }
  state.last.lastRenderedMenuIndex = decision.currentMenuIndex;
  state.last.lastRenderedCoverSelected = coverSelected;
  state.last.lastRenderedRecentCount = recentCount;
  state.last.lastRenderedContinueInMenu = continueInMenu;
  state.last.lastRenderedMenuItemCount = menuItemCount;
  return decision;
}

// The pre-fix derivation: previous row = lastRenderedSelectorIndex - current recentBooks size,
// and the cover test uses the current recentBooks size too.
void applyOld(RowState& state, const bool coverSelected, const int menuIndex, const int recentCount,
              const bool continueInMenu, const int lastSelectorIndex, const int currentSelectorIndex) {
  const bool fromCover = !continueInMenu && lastSelectorIndex < recentCount;
  const bool toCover = !continueInMenu && coverSelected;
  const bool partial = state.last.lastRenderedMenuIndex >= 0 && !fromCover && !toCover && menuIndex >= 0 &&
                       lastSelectorIndex != currentSelectorIndex;
  if (partial) {
    const int previousMenuIndex = lastSelectorIndex - recentCount;
    const int first = std::min(previousMenuIndex, menuIndex);
    const int lastRow = std::max(previousMenuIndex, menuIndex);
    for (int i = first; i <= lastRow; ++i) state.filled[static_cast<size_t>(i)] = i == menuIndex;
  } else {
    for (auto&& row : state.filled) row = false;
    if (menuIndex >= 0) state.filled[static_cast<size_t>(menuIndex)] = true;
  }
  state.last.lastRenderedMenuIndex = menuIndex;
  state.last.lastRenderedRecentCount = recentCount;
}

int filledCount(const RowState& state) {
  int count = 0;
  for (const bool row : state.filled) count += row ? 1 : 0;
  return count;
}

}  // namespace

int main() {
  constexpr int kRows = 6;

  // Steady menu move (0 -> 1) with an unchanged layout takes the partial path and clears row 0.
  {
    RowState state;
    state.filled.assign(kRows, false);
    applyFixed(state, /*coverSelected=*/false, /*menuIndex=*/0, /*recentCount=*/3, /*continueInMenu=*/false, kRows);
    const auto decision =
        applyFixed(state, /*coverSelected=*/false, /*menuIndex=*/1, /*recentCount=*/3, /*continueInMenu=*/false, kRows);
    require(decision.menuOnlyPartial, "a steady menu move must use the partial path");
    require(decision.previousMenuIndex == 0, "the previous row must be the last rendered row");
    require(filledCount(state) == 1 && state.filled[1], "exactly the new row stays filled");
  }

  // The reported bug: the recent-books count shrinks between renders and the menu row shifts.
  // The fixed decision refuses the partial path, so the old row is cleared.
  {
    RowState state;
    state.filled.assign(kRows, false);
    applyFixed(state, /*coverSelected=*/false, /*menuIndex=*/0, /*recentCount=*/3, /*continueInMenu=*/false, kRows);
    const auto decision =
        applyFixed(state, /*coverSelected=*/false, /*menuIndex=*/2, /*recentCount=*/2, /*continueInMenu=*/false, kRows);
    require(!decision.menuOnlyPartial, "a recent-books count change must force a full redraw");
    require(filledCount(state) == 1 && state.filled[2], "the previously filled row must be cleared");
  }

  // Negative control: the old derivation leaves both rows filled after the same change.
  {
    RowState state;
    state.filled.assign(kRows, false);
    applyOld(state, /*coverSelected=*/false, /*menuIndex=*/0, /*recentCount=*/3, /*continueInMenu=*/false,
             /*lastSelectorIndex=*/3, /*currentSelectorIndex=*/3);
    applyOld(state, /*coverSelected=*/false, /*menuIndex=*/2, /*recentCount=*/2, /*continueInMenu=*/false,
             /*lastSelectorIndex=*/3, /*currentSelectorIndex=*/4);
    require(filledCount(state) > 1, "the old derivation must leave multiple rows filled");
  }

  // Continue-reading-in-menu changing moves the cover/menu split.
  {
    RowState state;
    state.filled.assign(kRows, false);
    applyFixed(state, /*coverSelected=*/false, /*menuIndex=*/0, /*recentCount=*/3, /*continueInMenu=*/false, kRows);
    const auto decision =
        applyFixed(state, /*coverSelected=*/false, /*menuIndex=*/1, /*recentCount=*/3, /*continueInMenu=*/true, kRows);
    require(!decision.menuOnlyPartial, "a continue-in-menu change must force a full redraw");
  }

  // A cover selection never shares a window with a menu row.
  {
    RowState state;
    state.filled.assign(kRows, false);
    applyFixed(state, /*coverSelected=*/true, /*menuIndex=*/-3, /*recentCount=*/3, /*continueInMenu=*/false, kRows);
    const auto decision =
        applyFixed(state, /*coverSelected=*/false, /*menuIndex=*/0, /*recentCount=*/3, /*continueInMenu=*/false, kRows);
    require(!decision.menuOnlyPartial, "cover -> menu must force a full redraw");
  }

  // Same row again (a render with no selection change) is not a partial window.
  {
    RowState state;
    state.filled.assign(kRows, false);
    applyFixed(state, /*coverSelected=*/false, /*menuIndex=*/1, /*recentCount=*/3, /*continueInMenu=*/false, kRows);
    const auto decision =
        applyFixed(state, /*coverSelected=*/false, /*menuIndex=*/1, /*recentCount=*/3, /*continueInMenu=*/false, kRows);
    require(!decision.menuOnlyPartial, "an unchanged selection must not use the partial window");
  }

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("HOME_MENU_UPDATE_OK\n");
  return 0;
}
