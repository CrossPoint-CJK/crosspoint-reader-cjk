#!/usr/bin/env python3
"""Hint strip and input must agree on which front button does what.

The mapping policy is pure, so the check is an exhaustive table: for every
orientation and every follow setting, the slot that the hint strip uses to
describe a physical button must be the slot that button physically occupies once
the device is rotated, and the action behind that slot must be the action the
button performs. A second mirroring pass anywhere in that chain breaks the
equality.
"""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

SOURCE = r'''
#include <cassert>
#include <cstdint>
#include <initializer_list>

#include "input/FrontButtonOrientation.h"

using FrontButtonOrientation::Orientation;
using FrontButtonOrientation::hintHardwareIndex;
using FrontButtonOrientation::inputHardwareIndex;
using FrontButtonOrientation::navigationSwapped;

namespace {

// Configured roles are the factory mapping: hardware 0..3 = Back, Confirm, Left, Right.
constexpr uint8_t kBack = 0;
constexpr uint8_t kConfirm = 1;
constexpr uint8_t kLeft = 2;
constexpr uint8_t kRight = 3;

// Where a physical button sits on the strip once the device is rotated. The reader's
// hint strip is drawn by BaseTheme, which lays entries out in hardware order and only
// moves the strip to another edge, so landscape keeps the order; portrait inverted
// reverses it. This is geometry, not policy: nothing here mirrors on its own.
constexpr uint8_t rotatedPosition(const Orientation orientation, const uint8_t hardwareIndex) {
  return orientation == Orientation::PortraitInverted ? 3 - hardwareIndex : hardwareIndex;
}

// What a strip slot advertises. This is exactly what production calls: mapLabels()
// resolves every screen slot through hintHardwareIndex() and prints that role.
constexpr uint8_t roleShownAtSlot(const bool follow, const Orientation orientation, const uint8_t slot) {
  return hintHardwareIndex(follow, orientation, slot);
}

enum class Action : uint8_t { Back, Confirm, Previous, Next };

constexpr Action actionOfRole(const bool follow, const Orientation orientation, const uint8_t role) {
  if (role == kBack) return Action::Back;
  if (role == kConfirm) return Action::Confirm;
  const bool swap = navigationSwapped(follow, orientation);
  const uint8_t left = swap ? kRight : kLeft;
  return role == left ? Action::Previous : Action::Next;
}

// What the physical button at `hardwareIndex` does: its role comes from the same
// policy function production uses for input.
constexpr Action actionOfButton(const bool follow, const Orientation orientation, const uint8_t hardwareIndex) {
  return actionOfRole(follow, orientation, inputHardwareIndex(follow, orientation, hardwareIndex));
}

}  // namespace

int main() {
  constexpr Orientation kOrientations[] = {Orientation::Portrait, Orientation::PortraitInverted,
                                           Orientation::LandscapeClockwise, Orientation::LandscapeCounterClockwise};

  for (const Orientation orientation : kOrientations) {
    for (const bool follow : {false, true}) {
      // 1. The role advertised at a slot is the role of the button that sits there.
      for (uint8_t slot = 0; slot < 4; ++slot) {
        const uint8_t advertised = roleShownAtSlot(follow, orientation, slot);
        for (uint8_t button = 0; button < 4; ++button) {
          if (rotatedPosition(orientation, button) != slot) continue;
          assert(actionOfRole(follow, orientation, advertised) == actionOfButton(follow, orientation, button));
        }
      }

      // 2. Every physical button is advertised exactly once: the slots are a bijection.
      bool seen[4] = {false, false, false, false};
      for (uint8_t slot = 0; slot < 4; ++slot) {
        const uint8_t advertised = roleShownAtSlot(follow, orientation, slot);
        assert(advertised < 4 && !seen[advertised]);
        seen[advertised] = true;
      }

      // 3. Follow disabled keeps raw input roles; in inverted portrait only the hint moves.
      if (!follow) {
        for (uint8_t button = 0; button < 4; ++button) {
          assert(inputHardwareIndex(follow, orientation, button) == button);
        }
        if (orientation == Orientation::PortraitInverted) {
          for (uint8_t slot = 0; slot < 4; ++slot) assert(roleShownAtSlot(follow, orientation, slot) == 3 - slot);
        }
      }

      // 4. Follow enabled in inverted portrait mirrors exactly once: input roles and
      //    advertised roles both flip, so a doubled mirror would disagree with geometry.
      if (follow && orientation == Orientation::PortraitInverted) {
        for (uint8_t button = 0; button < 4; ++button) {
          assert(inputHardwareIndex(follow, orientation, button) == 3 - button);
          assert(roleShownAtSlot(follow, orientation, rotatedPosition(orientation, button)) == 3 - button);
        }
      }

      // 5. Landscape CCW keeps the semantic page-turn swap; nothing else swaps.
      assert(navigationSwapped(follow, orientation) ==
             (follow && orientation == Orientation::LandscapeCounterClockwise));

      // 6. Previous and next stay distinguishable and keep their physical buttons.
      assert(actionOfRole(follow, orientation, kLeft) != actionOfRole(follow, orientation, kRight));
    }
  }
}
'''

with tempfile.TemporaryDirectory() as tmp:
    tmp_path = Path(tmp)
    source = tmp_path / "orientation_hint_consistency_test.cpp"
    binary = tmp_path / "orientation_hint_consistency_test"
    source.write_text(SOURCE)
    subprocess.run(
        ["c++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-Isrc", str(source), "-o", str(binary)],
        cwd=ROOT,
        check=True,
    )
    subprocess.run([str(binary)], check=True)

# Reader and UI orientation are independent persisted settings. The front-button
# policy may only consume the renderer's current orientation (which the reader sets
# from SETTINGS.orientation), never the UI orientation setting.
HEADER = (ROOT / "src" / "input" / "FrontButtonOrientation.h").read_text(encoding="utf-8")
MAPPED = (ROOT / "src" / "MappedInputManager.cpp").read_text(encoding="utf-8")
if "uiOrientation" in HEADER or "uiOrientation" in MAPPED:
    raise SystemExit("front-button policy must not read the UI orientation setting")
if "renderer->getOrientation()" not in MAPPED:
    raise SystemExit("input mapping must follow the live renderer orientation")
print("ORIENTATION_HINT_CONSISTENCY_OK")
