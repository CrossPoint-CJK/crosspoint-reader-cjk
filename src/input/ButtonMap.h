#pragma once

#include <cstdint>

#include "input/FrontButtonOrientation.h"
#include "input/SideButtonMap.h"

// The single decision point for logical-button -> hardware-index mapping. MappedInputManager::mapButton
// only turns the returned mask into (gpio.*fn)(index) calls; every rule (side polarity, spatial menu
// axis, paging polarity, front-role mirroring, and the NavNext/NavPrevious composition) lives here.
namespace ButtonMap {

// Mirrors MappedInputManager::Button; a static_assert in MappedInputManager.cpp keeps the order tied.
enum class Button : uint8_t {
  Back = 0,
  Confirm,
  Left,
  Right,
  Up,
  Down,
  Power,
  PageBack,
  PageForward,
  NavNext,
  NavPrevious,
};

constexpr uint8_t kNone = 0xFF;
constexpr uint8_t kHardwareCount = 7;  // HalGPIO indices 0..6

// Bit i is set when hardware index i triggers the logical button.
using HardwareMask = uint8_t;
constexpr HardwareMask maskBit(const uint8_t index) { return index < 8 ? static_cast<HardwareMask>(1u << index) : 0; }

struct Context {
  SideButtonMap::Layout layout = SideButtonMap::Layout::PrevNext;
  bool followOrientation = true;
  FrontButtonOrientation::Orientation orientation = FrontButtonOrientation::Orientation::Portrait;
  uint8_t frontBack = 0;
  uint8_t frontConfirm = 1;
  uint8_t frontLeft = 2;
  uint8_t frontRight = 3;
};

constexpr HardwareMask resolve(const Button button, const Context& c) {
  const SideButtonMap::SideRoles side = SideButtonMap::resolve(c.layout, c.followOrientation, c.orientation);
  const bool navSwapped = FrontButtonOrientation::navigationSwapped(c.followOrientation, c.orientation);
  const HardwareMask up = side.up == SideButtonMap::kNone ? 0 : maskBit(side.up);
  const HardwareMask down = side.down == SideButtonMap::kNone ? 0 : maskBit(side.down);
  const HardwareMask left =
      maskBit(FrontButtonOrientation::inputHardwareIndex(c.followOrientation, c.orientation, c.frontLeft));
  const HardwareMask right =
      maskBit(FrontButtonOrientation::inputHardwareIndex(c.followOrientation, c.orientation, c.frontRight));

  switch (button) {
    case Button::Back:
      return maskBit(FrontButtonOrientation::inputHardwareIndex(c.followOrientation, c.orientation, c.frontBack));
    case Button::Confirm:
      return maskBit(FrontButtonOrientation::inputHardwareIndex(c.followOrientation, c.orientation, c.frontConfirm));
    case Button::Left:
      return left;
    case Button::Right:
      return right;
    case Button::Up:
      return up;
    case Button::Down:
      return down;
    case Button::Power:
      return maskBit(6);  // HalGPIO::BTN_POWER bypasses remapping
    case Button::PageBack:
      return side.previous == SideButtonMap::kNone ? 0 : maskBit(side.previous);
    case Button::PageForward:
      return side.next == SideButtonMap::kNone ? 0 : maskBit(side.next);
    case Button::NavNext:
      // Menus: side "down" plus the front key on the same axis; the front pair swaps in Landscape CCW.
      return navSwapped ? (down | left) : (down | right);
    case Button::NavPrevious:
      return navSwapped ? (up | right) : (up | left);
  }
  return 0;
}

}  // namespace ButtonMap
