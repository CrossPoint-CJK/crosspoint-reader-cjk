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
for needle in ("ButtonMap::resolve(", "ButtonMap::maskBit(",
               "ASSERT_BUTTON_MATCH(Up);"):
    if needle not in mapper:
        raise SystemExit(f"the mapping switch does not use the extracted button map: {needle}")
map_button_body = mapper[mapper.index("bool MappedInputManager::mapButton("):]
map_button_body = map_button_body[: map_button_body.index("\n}\n")]
for banned_logic in ("SideButtonMap::resolve(", "side.up", "side.down", "side.previous", "side.next"):
    if banned_logic in map_button_body:
        raise SystemExit(f"mapButton still holds side-table logic ({banned_logic})")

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
    "  if (!followOrientation || !isInverted(orientation)) return kPhysicalUpper;\n  return kPhysicalLower;",
    "  (void)followOrientation;\n  (void)orientation;\n  return kPhysicalUpper;",
).replace(
    "  if (!followOrientation || !isInverted(orientation)) return kPhysicalLower;\n  return kPhysicalUpper;",
    "  (void)followOrientation;\n  (void)orientation;\n  return kPhysicalLower;",
)
if mirror_removed == header_text:
    raise SystemExit("mutation self-check could not remove the inverted mirror")
run_mutated(mirror_removed, "mirror_removed")

# Mutation 3: reconnecting sideButtonLayout to the menu axis must fail the S2 invariant.
layout_in_menus = header_text.replace(
    "  roles.up = spatialUp(followOrientation, orientation);",
    "  roles.up = layout == Layout::NextPrev ? kPhysicalLower : spatialUp(followOrientation, orientation);",
).replace(
    "  roles.down = spatialDown(followOrientation, orientation);",
    "  roles.down = layout == Layout::NextPrev ? kPhysicalUpper : spatialDown(followOrientation, orientation);",
)
if layout_in_menus == header_text:
    raise SystemExit("mutation self-check could not reconnect the layout to menus")
run_mutated(layout_in_menus, "layout_in_menus")

print("SIDE_BUTTON_POLARITY_OK")
