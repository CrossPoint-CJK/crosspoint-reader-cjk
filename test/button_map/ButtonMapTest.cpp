#include <cassert>
#include <cstdint>

#include "ButtonMapGolden.h"
#include "input/ButtonMap.h"

using ButtonMap::Button;
using ButtonMap::Context;
using ButtonMap::resolve;

namespace {

constexpr Button kButtons[] = {Button::Back,        Button::Confirm, Button::Left,       Button::Right,
                               Button::Up,          Button::Down,    Button::Power,      Button::PageBack,
                               Button::PageForward, Button::NavNext, Button::NavPrevious};
constexpr SideButtonMap::Layout kLayouts[] = {SideButtonMap::Layout::PrevNext, SideButtonMap::Layout::NextPrev,
                                              SideButtonMap::Layout::Disabled};
constexpr FrontButtonOrientation::Orientation kOrientations[] = {
    FrontButtonOrientation::Orientation::Portrait, FrontButtonOrientation::Orientation::PortraitInverted,
    FrontButtonOrientation::Orientation::LandscapeClockwise,
    FrontButtonOrientation::Orientation::LandscapeCounterClockwise};

}  // namespace

int main() {
  // Every combination must reproduce the pre-refactor behaviour recorded in the golden table.
  for (int i = 0; i < kGoldenRowCount; ++i) {
    const GoldenRow& row = kGoldenRows[i];
    Context context;
    context.layout = kLayouts[row.layout];
    context.followOrientation = row.follow != 0;
    context.orientation = kOrientations[row.orientation];
    context.frontBack = 0;
    context.frontConfirm = 1;
    context.frontLeft = 2;
    context.frontRight = 3;
    assert(resolve(kButtons[row.button], context) == row.mask);
  }

  // The Nav composition must name both physical keys, not just the side one.
  Context portrait;
  assert(resolve(Button::NavNext, portrait) == (ButtonMap::maskBit(4) | ButtonMap::maskBit(3)));
  assert(resolve(Button::NavPrevious, portrait) == (ButtonMap::maskBit(5) | ButtonMap::maskBit(2)));
  Context ccw;
  ccw.orientation = FrontButtonOrientation::Orientation::LandscapeCounterClockwise;
  assert(resolve(Button::NavNext, ccw) == (ButtonMap::maskBit(4) | ButtonMap::maskBit(2)));
  assert(resolve(Button::NavPrevious, ccw) == (ButtonMap::maskBit(5) | ButtonMap::maskBit(3)));

  // Portrait inversion mirrors the four front roles once.
  Context inverted;
  inverted.orientation = FrontButtonOrientation::Orientation::PortraitInverted;
  assert(resolve(Button::Back, inverted) == ButtonMap::maskBit(3));
  assert(resolve(Button::Left, inverted) == ButtonMap::maskBit(1));
  return 0;
}
