#include <cassert>
#include <cstdint>
#include <initializer_list>

#include "input/SideButtonMap.h"

using FrontButtonOrientation::Orientation;
using SideButtonMap::kNone;
using SideButtonMap::kPhysicalLower;  // 4 = HalGPIO::BTN_UP
using SideButtonMap::kPhysicalUpper;  // 5 = HalGPIO::BTN_DOWN
using SideButtonMap::Layout;
using SideButtonMap::SideRoles;

namespace {

constexpr Orientation kOrientations[] = {Orientation::Portrait, Orientation::PortraitInverted,
                                         Orientation::LandscapeClockwise, Orientation::LandscapeCounterClockwise};
constexpr Layout kLayouts[] = {Layout::PrevNext, Layout::NextPrev, Layout::Disabled};

// Independent expectation, written as a table rather than derived from resolve().
struct Expected {
  Layout layout;
  bool follow;
  Orientation orientation;
  uint8_t up;
  uint8_t down;
  uint8_t previous;
  uint8_t next;
};

constexpr Expected kTable[] = {
    // PREV_NEXT (default): upper = up/previous, lower = down/next.
    {Layout::PrevNext, true, Orientation::Portrait, kPhysicalUpper, kPhysicalLower, kPhysicalUpper, kPhysicalLower},
    // Portrait inversion mirrors the spatial axis once; paging must NOT swap again (§8).
    {Layout::PrevNext, true, Orientation::PortraitInverted, kPhysicalLower, kPhysicalUpper, kPhysicalUpper,
     kPhysicalLower},
    {Layout::PrevNext, false, Orientation::PortraitInverted, kPhysicalUpper, kPhysicalLower, kPhysicalUpper,
     kPhysicalLower},
    // Landscape counter-clockwise keeps the semantic paging swap only.
    {Layout::PrevNext, true, Orientation::LandscapeCounterClockwise, kPhysicalUpper, kPhysicalLower, kPhysicalLower,
     kPhysicalUpper},
    {Layout::PrevNext, true, Orientation::LandscapeClockwise, kPhysicalUpper, kPhysicalLower, kPhysicalUpper,
     kPhysicalLower},
    // NEXT_PREV: the layout swap applies to menus and paging, the mirror still applies afterwards.
    {Layout::NextPrev, true, Orientation::Portrait, kPhysicalLower, kPhysicalUpper, kPhysicalLower, kPhysicalUpper},
    {Layout::NextPrev, true, Orientation::PortraitInverted, kPhysicalUpper, kPhysicalLower, kPhysicalLower,
     kPhysicalUpper},
    {Layout::NextPrev, false, Orientation::PortraitInverted, kPhysicalLower, kPhysicalUpper, kPhysicalLower,
     kPhysicalUpper},
    {Layout::NextPrev, true, Orientation::LandscapeCounterClockwise, kPhysicalLower, kPhysicalUpper, kPhysicalUpper,
     kPhysicalLower},
    // SIDE_BUTTONS_DISABLED: paging off, menus keep the default pair (mirrored when inverted).
    {Layout::Disabled, true, Orientation::Portrait, kPhysicalUpper, kPhysicalLower, kNone, kNone},
    {Layout::Disabled, true, Orientation::PortraitInverted, kPhysicalLower, kPhysicalUpper, kNone, kNone},
};

void expect(const Expected& e) {
  const SideRoles roles = SideButtonMap::resolve(e.layout, e.follow, e.orientation);
  assert(roles.up == e.up);
  assert(roles.down == e.down);
  assert(roles.previous == e.previous);
  assert(roles.next == e.next);
}

}  // namespace

int main() {
  // The SDK hands the physically upper key to BTN_DOWN; the app layer must not inherit that.
  assert(kPhysicalUpper == 5);
  assert(kPhysicalLower == 4);

  for (const Expected& e : kTable) expect(e);

  // Enumerate every combination so a regression cannot hide in an untested corner.
  for (const Layout layout : kLayouts) {
    for (const bool follow : {true, false}) {
      for (const Orientation orientation : kOrientations) {
        const SideRoles roles = SideButtonMap::resolve(layout, follow, orientation);
        assert(roles.up != roles.down);  // two distinct physical keys
        assert(roles.up == kPhysicalUpper || roles.up == kPhysicalLower);
        if (layout == Layout::Disabled) {
          assert(roles.previous == kNone && roles.next == kNone);            // paging off
          assert(roles.up == kPhysicalUpper || roles.up == kPhysicalLower);  // menus still navigable
        } else {
          assert(roles.previous != kNone && roles.next != kNone && roles.previous != roles.next);
        }
        if (follow && orientation == Orientation::PortraitInverted) {
          // The spatial axis is mirrored, so it differs from the upright pairing.
          assert(roles.up == SideButtonMap::resolve(layout, true, Orientation::Portrait).down);
          assert(roles.down == SideButtonMap::resolve(layout, true, Orientation::Portrait).up);
        }
      }
    }
  }
  return 0;
}
