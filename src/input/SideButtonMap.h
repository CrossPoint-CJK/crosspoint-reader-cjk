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

// Spatial axis only (no sideButtonLayout): the physically upper key is "up", mirrored once when
// the screen is upside down. Configuration screens that name a physical side key use this.
constexpr uint8_t spatialUp(const bool followOrientation, const FrontButtonOrientation::Orientation orientation) {
  if (!followOrientation || !isInverted(orientation)) return kPhysicalUpper;
  return kPhysicalLower;
}

constexpr uint8_t spatialDown(const bool followOrientation, const FrontButtonOrientation::Orientation orientation) {
  if (!followOrientation || !isInverted(orientation)) return kPhysicalLower;
  return kPhysicalUpper;
}

constexpr uint8_t mirrorIfInverted(const bool followOrientation, const FrontButtonOrientation::Orientation orientation,
                                   const uint8_t physical) {
  if (!followOrientation || !isInverted(orientation)) return physical;
  return physical == kPhysicalUpper ? kPhysicalLower : kPhysicalUpper;
}

// Layout (which physical key the user calls next) and orientation mirroring (which side of the
// rotated screen is "down") are orthogonal, so the layout is resolved first and the mirror is
// applied to that result. Both operations are swaps on a two-element set, so the composition is
// order-independent; keeping the layout first makes the intent readable.
constexpr SideRoles resolve(const Layout layout, const bool followOrientation,
                            const FrontButtonOrientation::Orientation orientation) {
  const bool disabled = layout == Layout::Disabled;
  // SIDE_BUTTONS_DISABLED only stops reader paging: menus stay navigable with the default pair.
  const Layout effective = disabled ? Layout::PrevNext : layout;
  const uint8_t layoutNext = effective == Layout::NextPrev ? kPhysicalUpper : kPhysicalLower;
  const uint8_t layoutPrev = effective == Layout::NextPrev ? kPhysicalLower : kPhysicalUpper;

  SideRoles roles;
  // Spatial axis (Up/Down): mirror the physical pair once when the screen is upside down.
  roles.up = mirrorIfInverted(followOrientation, orientation, layoutPrev);
  roles.down = mirrorIfInverted(followOrientation, orientation, layoutNext);
  // Semantic paging: portrait inversion is handled by the mirror above and must not swap again;
  // landscape counter-clockwise keeps its semantic previous/next swap.
  if (disabled) {
    roles.previous = kNone;
    roles.next = kNone;
  } else if (followOrientation && isLandscapeCcw(orientation)) {
    roles.previous = layoutNext;
    roles.next = layoutPrev;
  } else {
    roles.previous = layoutPrev;
    roles.next = layoutNext;
  }
  return roles;
}

}  // namespace SideButtonMap
