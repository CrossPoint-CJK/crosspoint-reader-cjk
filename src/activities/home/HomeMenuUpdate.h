#pragma once

// Decides whether a Home selection move may repaint only the menu rows whose selected
// state changed.
//
// The previous menu row must be the row the last completed render actually highlighted,
// recorded then, not re-derived from the selector at the next render: recentBooks grows and
// shrinks while thumbnails load and missing files are pruned, so `selector - recentBooks.size()`
// maps the same selector to a different row between renders. The old code re-derived it, and
// the previously filled row then fell outside the dirty window and stayed filled next to the
// new one. Any menu-layout change since the last render therefore forces a full redraw.
struct HomeMenuRenderState {
  int lastRenderedMenuIndex = -1;  // menu row the last completed render highlighted, -1 = none
  bool lastRenderedCoverSelected = false;
  int lastRenderedRecentCount = 0;
  bool lastRenderedContinueInMenu = false;
  int lastRenderedMenuItemCount = 0;
};

struct HomeMenuUpdateDecision {
  bool menuOnlyPartial = false;
  int previousMenuIndex = -1;  // menu row to clear (the one the last render highlighted)
  int currentMenuIndex = -1;   // menu row to fill
};

inline HomeMenuUpdateDecision decideHomeMenuUpdate(const HomeMenuRenderState& last, const bool firstRenderDone,
                                                   const bool fullRedrawRequired, const bool coverSelected,
                                                   const int menuIndex, const int recentCount,
                                                   const bool continueInMenu, const int menuItemCount) {
  HomeMenuUpdateDecision decision;
  decision.currentMenuIndex = menuIndex;
  decision.previousMenuIndex = last.lastRenderedMenuIndex;

  if (!firstRenderDone || fullRedrawRequired) return decision;
  // Cover tiles and menu rows carry separate selection chrome: switching between them
  // needs the full menu, and the previous cover/menu mode decides which one is on screen.
  if (coverSelected || last.lastRenderedCoverSelected) return decision;
  if (menuIndex < 0 || last.lastRenderedMenuIndex < 0) return decision;
  if (menuIndex == last.lastRenderedMenuIndex) return decision;
  // The menu layout must be identical to the last render, or the previously highlighted row
  // is not where the last render left it.
  if (recentCount != last.lastRenderedRecentCount || continueInMenu != last.lastRenderedContinueInMenu ||
      menuItemCount != last.lastRenderedMenuItemCount) {
    return decision;
  }

  decision.menuOnlyPartial = true;
  return decision;
}
