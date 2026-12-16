#include <cassert>
#include <cstdint>
#include <initializer_list>

#include "input/SideButtonMap.h"

using FrontButtonOrientation::Orientation;
using SideButtonMap::kNone;
using SideButtonMap::kPhysicalLower;  // 4 = HalGPIO::BTN_UP
using SideButtonMap::kPhysicalUpper;  // 5 = HalGPIO::BTN_DOWN
using SideButtonMap::Layout;

namespace {

constexpr Orientation kOrientations[] = {Orientation::Portrait, Orientation::PortraitInverted,
                                         Orientation::LandscapeClockwise, Orientation::LandscapeCounterClockwise};
constexpr Layout kLayouts[] = {Layout::PrevNext, Layout::NextPrev, Layout::Disabled};

// Reader paging is semantic: the layout picks the physical pair, landscape CCW swaps it,
// portrait inversion never does, and Disabled turns it off.
void readerPaging() {
  const auto prevNextPortrait = SideButtonMap::resolve(Layout::PrevNext, true, Orientation::Portrait);
  assert(prevNextPortrait.previous == kPhysicalUpper && prevNextPortrait.next == kPhysicalLower);

  const auto prevNextInverted = SideButtonMap::resolve(Layout::PrevNext, true, Orientation::PortraitInverted);
  assert(prevNextInverted.previous == kPhysicalUpper && prevNextInverted.next == kPhysicalLower);  // no swap

  const auto prevNextCcw = SideButtonMap::resolve(Layout::PrevNext, true, Orientation::LandscapeCounterClockwise);
  assert(prevNextCcw.previous == kPhysicalLower && prevNextCcw.next == kPhysicalUpper);  // semantic swap

  const auto nextPrevPortrait = SideButtonMap::resolve(Layout::NextPrev, true, Orientation::Portrait);
  assert(nextPrevPortrait.previous == kPhysicalLower && nextPrevPortrait.next == kPhysicalUpper);

  const auto nextPrevCcw = SideButtonMap::resolve(Layout::NextPrev, true, Orientation::LandscapeCounterClockwise);
  assert(nextPrevCcw.previous == kPhysicalUpper && nextPrevCcw.next == kPhysicalLower);

  for (const Layout layout : kLayouts) {
    if (layout != Layout::Disabled) continue;
    for (const Orientation orientation : kOrientations) {
      const auto roles = SideButtonMap::resolve(layout, true, orientation);
      assert(roles.previous == kNone && roles.next == kNone);
    }
  }
}

// Menus are spatial: the physical upper key is up, mirrored once when the screen is upside down.
void menusAreSpatial() {
  for (const bool follow : {true, false}) {
    for (const Orientation orientation : kOrientations) {
      const bool mirrored = follow && orientation == Orientation::PortraitInverted;
      const uint8_t expectedUp = mirrored ? kPhysicalLower : kPhysicalUpper;
      const uint8_t expectedDown = mirrored ? kPhysicalUpper : kPhysicalLower;
      for (const Layout layout : kLayouts) {
        const auto roles = SideButtonMap::resolve(layout, follow, orientation);
        assert(roles.up == expectedUp);
        assert(roles.down == expectedDown);
      }
    }
  }
}

// S2 invariant: sideButtonLayout must not reach the menu axis in any combination.
void menusIgnoreSideButtonLayout() {
  for (const bool follow : {true, false}) {
    for (const Orientation orientation : kOrientations) {
      const auto base = SideButtonMap::resolve(Layout::PrevNext, follow, orientation);
      for (const Layout layout : kLayouts) {
        const auto roles = SideButtonMap::resolve(layout, follow, orientation);
        assert(roles.up == base.up && roles.down == base.down);
      }
    }
  }
}

}  // namespace

int main() {
  // The SDK hands the physically upper key to BTN_DOWN; the app layer must not inherit that.
  assert(kPhysicalUpper == 5);
  assert(kPhysicalLower == 4);

  readerPaging();
  menusAreSpatial();
  menusIgnoreSideButtonLayout();
  return 0;
}
