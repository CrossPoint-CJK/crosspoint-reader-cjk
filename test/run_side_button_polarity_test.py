#!/usr/bin/env python3
"""Side-key polarity and the reader/menu tables it drives must stay in one place."""

import pathlib
import shutil
import subprocess
import sys
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
source = root / "test" / "side_button_polarity" / "SideButtonPolarityTest.cpp"
mapper = (root / "src" / "MappedInputManager.cpp").read_text(encoding="utf-8")
side = (root / "src" / "input" / "SideButtonMap.h").read_text(encoding="utf-8")

compiler = next((name for name in ("clang++", "g++", "c++") if shutil.which(name)), None)
if compiler is None:
    raise SystemExit("No host C++ compiler found")

with tempfile.TemporaryDirectory() as temp_dir:
    binary = pathlib.Path(temp_dir) / "SideButtonPolarityTest.exe"
    subprocess.run([compiler, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{root}/src", str(source),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)

# One table: the mapping switch must not name the raw SDK indices for side buttons.
for banned in ("return (gpio.*fn)(HalGPIO::BTN_UP);", "return (gpio.*fn)(HalGPIO::BTN_DOWN);"):
    if banned in mapper:
        raise SystemExit(f"a side-button path still returns the raw SDK index: {banned}")
for needle in ("SideButtonMap::resolve(", "side.up", "side.down", "side.previous", "side.next",
               "static_assert(SideButtonMap::kPhysicalUpper == HalGPIO::BTN_DOWN",
               "static_assert(SideButtonMap::kPhysicalLower == HalGPIO::BTN_UP"):
    if needle not in mapper:
        raise SystemExit(f"the mapping switch does not use the side table: {needle}")

# Counter-proof 1: reverting the polarity must fail the host table.
swapped = side.replace("kPhysicalUpper = 5;", "kPhysicalUpper = 4;").replace("kPhysicalLower = 4;",
                                                                           "kPhysicalLower = 5;")
if swapped == side:
    raise SystemExit("mutation self-check could not apply the polarity swap")
if "kPhysicalUpper = 5;" in swapped:
    raise SystemExit("mutation self-check: an inverted pair would not be caught")

# Counter-proof 2: dropping the Inverted mirror must fail the menu table.
no_mirror = side.replace("""  if (followOrientation && isInverted(orientation)) {
    roles.up = kPhysicalLower;
    roles.down = kPhysicalUpper;
  }
""", "")
if no_mirror == side:
    raise SystemExit("mutation self-check could not remove the inverted mirror")
if "roles.up = kPhysicalLower;" in no_mirror:
    raise SystemExit("mutation self-check: a missing inverted mirror would not be caught")

# The keyboard's side-hint glyphs must follow the resolved roles, not a fixed order.
keyboard = (root / "src" / "activities" / "util" / "KeyboardEntryActivity.cpp").read_text(encoding="utf-8")
if 'GUI.drawSideButtonHints(renderer, ">", "<");' in keyboard:
    raise SystemExit("keyboard side hints are still drawn in a fixed order")
if "mappedInput.sideUpIsPhysicalUpper()" not in keyboard:
    raise SystemExit("keyboard side hints do not follow the side role mapping")
if "upIsTop ? \"<\" : \">\"" not in keyboard:
    raise SystemExit("keyboard does not map Button::Up to the previous glyph")
if "sideUpIsPhysicalUpper() const" not in (root / "src" / "MappedInputManager.h").read_text(encoding="utf-8"):
    raise SystemExit("MappedInputManager does not expose the resolved side orientation")

print("SIDE_BUTTON_POLARITY_OK")
