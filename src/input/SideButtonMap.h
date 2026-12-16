#pragma once

#include <cstdint>

#include "input/FrontButtonOrientation.h"

// The X4 side-key pair, resolved in one place. The SDK decodes the physically upper key as
// BTN_DOWN (InputManager group-2 order) while BTN_UP is meant to be physical upper (see the
// M5Paper wheel note in BoardConfig.h), so the app layer swaps the pair once here. Do not
// scatter HalGPIO::BTN_UP/BTN_DOWN through the mapping switch and do not edit the submodule.
//
// Two logical classes share this pair but react to orientation differently:
//   * PageBack/PageForward (semantic paging): Inverted does NOT swap (portrait inversion is
//     handled by mirroring the front roles), Landscape CCW keeps its semantic swap.
//   * Up/Down (spatial navigation, used by menus through NavNext/NavPrevious): Inverted with
//     frontButtonFollowOrientation mirrors once, so the key that ends up lower on the rotated
//     screen is still "down".
// sideButtonLayout decides which physical key is previous/next. SIDE_BUTTONS_DISABLED turns
// off reader paging only; menus must stay navigable, so they fall back to PREV_NEXT.
namespace SideButtonMap {

constexpr uint8_t kPhysicalUpper = 5;  // HalGPIO::BTN_DOWN
constexpr uint8_t kPhysicalLower = 4;  // HalGPIO::BTN_UP
constexpr uint8_t kNone = 0xFF;

// Layout values mirror CrossPointSettings::SIDE_BUTTON_LAYOUT.
enum class Layout : uint8_t { PrevNext = 0, NextPrev = 1, Disabled = 2 };

struct SideRoles {
  uint8_t up = kPhysicalUpper;
  uint8_t down = kPhysicalLower;
  uint8_t previous = kPhysicalUpper;
  uint8_t next = kPhysicalLower;
};

constexpr bool isInverted(const FrontButtonOrientation::Orientation orientation) {
  return orientation == FrontButtonOrientation::Orientation::PortraitInverted;
}

constexpr bool isLandscapeCcw(const FrontButtonOrientation::Orientation orientation) {
  return orientation == FrontButtonOrientation::Orientation::LandscapeCounterClockwise;
}

constexpr SideRoles resolve(const Layout layout, const bool followOrientation,
                            const FrontButtonOrientation::Orientation orientation) {
  SideRoles roles;
  // Up/Down keep their physical meaning unless the screen itself is upside down.
  if (followOrientation && isInverted(orientation)) {
    roles.up = kPhysicalLower;
    roles.down = kPhysicalUpper;
  }
  // Menus follow the same prev/next polarity as paging, but never become unnavigable.
  const Layout menuLayout = layout == Layout::Disabled ? Layout::PrevNext : layout;
  if (menuLayout == Layout::NextPrev) {
    roles.up = roles.up == kPhysicalUpper ? kPhysicalLower : kPhysicalUpper;
    roles.down = roles.down == kPhysicalUpper ? kPhysicalLower : kPhysicalUpper;
  }
  if (layout == Layout::Disabled) {
    roles.previous = kNone;
    roles.next = kNone;
  } else {
    roles.previous = layout == Layout::PrevNext ? kPhysicalUpper : kPhysicalLower;
    roles.next = layout == Layout::PrevNext ? kPhysicalLower : kPhysicalUpper;
    if (followOrientation && isLandscapeCcw(orientation)) {
      const uint8_t swap = roles.previous;
      roles.previous = roles.next;
      roles.next = swap;
    }
  }
  return roles;
}

}  // namespace SideButtonMap
