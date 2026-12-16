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

# Counter-proofs run the mutated source for real: a shadow include directory holds a broken
# header, and the host test must fail when it is compiled against it.
def run_mutated(mutation: str, name: str) -> None:
    with tempfile.TemporaryDirectory() as shadow:
        shadow_input = pathlib.Path(shadow) / "input"
        shadow_input.mkdir(parents=True, exist_ok=True)
        (shadow_input / "SideButtonMap.h").write_text(mutation, encoding="utf-8")
        binary = pathlib.Path(shadow) / f"{name}.exe"
        subprocess.run(
            [compiler, "-std=c++20", "-O2", "-w", f"-I{shadow}", f"-I{root}/src", str(source), "-o", str(binary)],
            check=True,
        )
        result = subprocess.run([str(binary)], capture_output=True)
    if result.returncode == 0:
        raise SystemExit(f"mutation {name} did not fail the host table")


header_text = (root / "src" / "input" / "SideButtonMap.h").read_text(encoding="utf-8")
polarity_swap = header_text.replace("kPhysicalUpper = 5;", "kPhysicalUpper = 4;").replace("kPhysicalLower = 4;",
                                                                                        "kPhysicalLower = 5;")
if polarity_swap == header_text:
    raise SystemExit("mutation self-check could not apply the polarity swap")
run_mutated(polarity_swap, "polarity_swap")

mirror_removed = header_text.replace(
    "  if (!followOrientation || !isInverted(orientation)) return physical;\n  return physical == kPhysicalUpper ? kPhysicalLower : kPhysicalUpper;",
    "  (void)followOrientation;\n  (void)orientation;\n  return physical;",
)
if mirror_removed == header_text:
    raise SystemExit("mutation self-check could not remove the inverted mirror")
run_mutated(mirror_removed, "mirror_removed")

layout_ignored = header_text.replace(
    "const uint8_t layoutNext = effective == Layout::NextPrev ? kPhysicalUpper : kPhysicalLower;",
    "const uint8_t layoutNext = kPhysicalLower;",
).replace(
    "const uint8_t layoutPrev = effective == Layout::NextPrev ? kPhysicalLower : kPhysicalUpper;",
    "const uint8_t layoutPrev = kPhysicalUpper;",
)
if layout_ignored == header_text:
    raise SystemExit("mutation self-check could not ignore the layout")
run_mutated(layout_ignored, "layout_ignored")

# The remap configuration screen must name physical keys, not layout-relative ones.
remap = (root / "src" / "activities" / "settings" / "ButtonRemapActivity.cpp").read_text(encoding="utf-8")
if "wasPressedPhysicalSideUpper()" not in remap or "wasPressedPhysicalSideLower()" not in remap:
    raise SystemExit("the remap screen does not use physical side identity")
if "wasPressed(MappedInputManager::Button::Up)" in remap or "wasPressed(MappedInputManager::Button::Down)" in remap:
    raise SystemExit("the remap screen still follows the layout-relative side buttons")
spatial = (root / "src" / "input" / "SideButtonMap.h").read_text(encoding="utf-8")
if "spatialUp(" not in spatial or "spatialDown(" not in spatial:
    raise SystemExit("the side table does not expose the layout-independent spatial axis")

print("SIDE_BUTTON_POLARITY_OK")
