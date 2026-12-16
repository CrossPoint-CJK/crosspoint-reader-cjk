#!/usr/bin/env python3
"""A Home menu move must clear the row the last render actually highlighted.

The previous row is recorded at render time, not re-derived from the selector and the
current recent-books count: thumbnails load asynchronously and missing files are pruned, so
that count changes between renders and the re-derived row no longer points at the filled one.
The host test models the framebuffer and proves the fix (one filled row) and the old bug
(multiple filled rows); the source contracts pin the wiring and the diagnostic log.
"""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST_DIR = ROOT / "test" / "home_menu_update"
INCLUDES = [TEST_DIR, ROOT / "src" / "activities" / "home"]
SOURCES = [TEST_DIR / "HomeMenuUpdateTest.cpp"]

HOME_CPP = (ROOT / "src" / "activities" / "home" / "HomeActivity.cpp").read_text(encoding="utf-8")
HOME_H = (ROOT / "src" / "activities" / "home" / "HomeActivity.h").read_text(encoding="utf-8")


def check_contracts() -> list[str]:
    failures = []
    required_cpp = [
        "decideHomeMenuUpdate(",
        "HomeMenuRenderState{lastRenderedMenuIndex, lastRenderedCoverSelected, lastRenderedRecentCount,",
        "const int previousMenuIndex = lastRenderedMenuIndex;",
        'LOG_INF("HOME", "menu-dirty prev=%d cur=%d rows=%d..%d rect=%d,%d %dx%d selected=%d"',
        "lastRenderedMenuIndex = selectedMenuIndex;",
        "lastRenderedCoverSelected = isCoverSelectionIndex(renderedSelectorIndex);",
        "lastRenderedRecentCount = static_cast<int>(recentBooks.size());",
        "lastRenderedContinueInMenu = metrics.homeContinueReadingInMenu;",
        "lastRenderedMenuItemCount = menuItemCount;",
        "GUI.getHomeMenuDirtyRect(menuRect, previousMenuIndex, currentMenuIndex)",
        "renderer.setPartialUpdateRect(dirtyRect.x, dirtyRect.y, dirtyRect.width, dirtyRect.height);",
    ]
    for needle in required_cpp:
        if needle not in HOME_CPP:
            failures.append(f"HomeActivity.cpp is missing {needle!r}")

    required_h = [
        "int lastRenderedMenuIndex = -1;",
        "bool lastRenderedCoverSelected = false;",
        "int lastRenderedRecentCount = 0;",
        "bool lastRenderedContinueInMenu = false;",
        "int lastRenderedMenuItemCount = 0;",
    ]
    for needle in required_h:
        if needle not in HOME_H:
            failures.append(f"HomeActivity.h is missing {needle!r}")

    # The re-derivation that caused the drift must be gone.
    if "lastRenderedSelectorIndex - static_cast<int>(recentBooks.size())" in HOME_CPP:
        failures.append("HomeActivity.cpp must not re-derive the previous menu row from the selector")
    if "canUseMenuOnlyPartialUpdate" in HOME_CPP or "canUseMenuOnlyPartialUpdate" in HOME_H:
        failures.append("the old canUseMenuOnlyPartialUpdate helper must be gone")
    return failures


def main() -> int:
    failures = check_contracts()
    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1

    compiler = next(
        (
            name
            for name in ("g++", "clang++", "c++")
            if subprocess.run(["sh", "-c", f"command -v {name}"], capture_output=True).returncode == 0
        ),
        None,
    )
    if compiler is None:
        print("No host C++ compiler found", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory(prefix="home-menu-update-") as temp_dir:
        binary = Path(temp_dir) / "HomeMenuUpdateTest"
        command = [
            compiler,
            "-std=c++20",
            "-O0",
            "-Wall",
            "-Wextra",
            *[f"-I{path}" for path in INCLUDES],
            *[str(path) for path in SOURCES],
            "-o",
            str(binary),
        ]
        build = subprocess.run(command, cwd=ROOT, text=True, capture_output=True)
        sys.stdout.write(build.stdout)
        sys.stderr.write(build.stderr)
        if build.returncode != 0:
            return build.returncode
        run = subprocess.run([str(binary)], cwd=ROOT, text=True, capture_output=True)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        return run.returncode


if __name__ == "__main__":
    sys.exit(main())
