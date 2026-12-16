#include <cassert>
#include <cstdint>
#include <initializer_list>

#include "input/SideButtonMap.h"

using FrontButtonOrientation::Orientation;
using SideButtonMap::kNone;
using SideButtonMap::kPhysicalLower;
using SideButtonMap::kPhysicalUpper;
using SideButtonMap::Layout;

namespace {

constexpr auto resolve = SideButtonMap::resolve;

void readerPaging() {
  // PREV_NEXT: physical upper = previous, physical lower = next, in every orientation.
  for (const auto orientation : {Orientation::Portrait, Orientation::PortraitInverted, Orientation::LandscapeClockwise,
                                 Orientation::LandscapeCounterClockwise}) {
    const auto roles = resolve(Layout::PrevNext, true, orientation);
    if (orientation == Orientation::LandscapeCounterClockwise) {
      // Landscape CCW keeps its semantic previous/next swap.
      assert(roles.previous == kPhysicalLower && roles.next == kPhysicalUpper);
    } else {
      // Portrait inversion is handled by front-role mirroring: paging must NOT swap again.
      assert(roles.previous == kPhysicalUpper && roles.next == kPhysicalLower);
    }
  }

  // NEXT_PREV flips the pair.
  const auto flipped = resolve(Layout::NextPrev, true, Orientation::Portrait);
  assert(flipped.previous == kPhysicalLower && flipped.next == kPhysicalUpper);

  // SIDE_BUTTONS_DISABLED turns reader paging off entirely.
  const auto disabled = resolve(Layout::Disabled, true, Orientation::Portrait);
  assert(disabled.previous == kNone && disabled.next == kNone);
}

void menuNavigation() {
  // PREV_NEXT: physical upper moves up, physical lower moves down.
  const auto normal = resolve(Layout::PrevNext, true, Orientation::Portrait);
  assert(normal.up == kPhysicalUpper && normal.down == kPhysicalLower);

  // NEXT_PREV flips the menu axis with the same mapping as paging.
  const auto flipped = resolve(Layout::NextPrev, true, Orientation::Portrait);
  assert(flipped.up == kPhysicalLower && flipped.down == kPhysicalUpper);

  // SIDE_BUTTONS_DISABLED only stops paging: menus must stay navigable.
  const auto disabled = resolve(Layout::Disabled, true, Orientation::Portrait);
  assert(disabled.up == kPhysicalUpper && disabled.down == kPhysicalLower);

  // Inverted portrait with following mirrors the side pair once, like the four front roles.
  const auto inverted = resolve(Layout::PrevNext, true, Orientation::PortraitInverted);
  assert(inverted.up == kPhysicalLower && inverted.down == kPhysicalUpper);
  // Without following, the raw roles stay put.
  const auto raw = resolve(Layout::PrevNext, false, Orientation::PortraitInverted);
  assert(raw.up == kPhysicalUpper && raw.down == kPhysicalLower);
}

void polarityIsNotTheSdkOrder() {
  // The whole point: the physically upper key is the SDK's BTN_DOWN (5), not BTN_UP (4).
  assert(kPhysicalUpper == 5);
  assert(kPhysicalLower == 4);
  assert(kPhysicalUpper != kPhysicalLower);
}

}  // namespace

int main() {
  polarityIsNotTheSdkOrder();
  readerPaging();
  menuNavigation();
  return 0;
}
