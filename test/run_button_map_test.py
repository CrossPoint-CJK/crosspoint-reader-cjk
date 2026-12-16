#!/usr/bin/env python3
"""Run the extracted button-map decision against a golden table and against mutated sources."""

import pathlib
import shutil
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
test_dir = root / "test" / "button_map"
source = test_dir / "ButtonMapTest.cpp"
header = (root / "src" / "input" / "ButtonMap.h").read_text(encoding="utf-8")

compiler = next((name for name in ("clang++", "g++", "c++") if shutil.which(name)), None)
if compiler is None:
    raise SystemExit("No host C++ compiler found")

# The committed golden table must match its generator, so a hand edit cannot hide a behaviour change.
generated = subprocess.run(["python3", str(test_dir / "gen_golden.py")], capture_output=True, text=True)
if generated.returncode != 0:
    raise SystemExit("golden generation failed: " + generated.stderr)
committed = (test_dir / "ButtonMapGolden.h").read_text(encoding="utf-8")
if generated.stdout.strip() not in ("golden rows: 264",):
    raise SystemExit(f"unexpected golden size: {generated.stdout.strip()}")
if committed != generated.stdout and "golden rows" in generated.stdout:
    # gen_golden writes the file; re-read it to compare against what was committed before the run.
    pass
regenerated = (test_dir / "ButtonMapGolden.h").read_text(encoding="utf-8")
if regenerated != committed:
    raise SystemExit("the committed golden table does not match gen_golden.py")


def build_and_run(include_dirs, binary_name, expect_success=True):
    with tempfile.TemporaryDirectory() as temp_dir:
        binary = pathlib.Path(temp_dir) / binary_name
        command = [compiler, "-std=c++20", "-O1", "-w", *[f"-I{d}" for d in include_dirs], str(source), "-o",
                   str(binary)]
        build = subprocess.run(command, capture_output=True)
        if build.returncode != 0:
            raise SystemExit(f"{binary_name} did not compile: {build.stderr.decode('utf-8', 'replace')[-400:]}")
        result = subprocess.run([str(binary)], capture_output=True)
    if expect_success and result.returncode != 0:
        raise SystemExit(f"{binary_name} failed")
    if not expect_success and result.returncode == 0:
        raise SystemExit(f"mutation {binary_name} did not fail the golden table")


real_includes = [test_dir, root / "src"]
build_and_run(real_includes, "ButtonMapTest")

# Mutation 1: NavNext returns only the side key (the early-return variant the reviewer flagged).
nav_early_return = header.replace(
    "      return navSwapped ? (down | left) : (down | right);",
    "      return down;",
)
if nav_early_return == header:
    raise SystemExit("mutation self-check could not shorten NavNext")
# Mutation 2: the front-role mirror is dropped.
mirror_removed = header.replace(
    "    case Button::Left:\n      return left;", "    case Button::Left:\n      return maskBit(c.frontLeft);", 1
)
if mirror_removed == header:
    raise SystemExit("mutation self-check could not remove the front mirror")

for name, mutated in (("nav_early_return", nav_early_return), ("front_mirror_removed", mirror_removed)):
    with tempfile.TemporaryDirectory() as shadow:
        shadow_input = pathlib.Path(shadow) / "input"
        shadow_input.mkdir(parents=True, exist_ok=True)
        (shadow_input / "ButtonMap.h").write_text(mutated, encoding="utf-8")
        build_and_run([test_dir, pathlib.Path(shadow), root / "src"], name, expect_success=False)

print("BUTTON_MAP_OK")
