#!/usr/bin/env python3
"""DisplayPageTotal: frozen per section, replaced once by the exact count."""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def main() -> int:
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
    with tempfile.TemporaryDirectory(prefix="display-total-") as temp_dir:
        binary = Path(temp_dir) / "DisplayPageTotalTest"
        build = subprocess.run(
            [
                compiler,
                "-std=c++20",
                "-O0",
                "-Wall",
                "-Wextra",
                f"-I{ROOT / 'lib' / 'Epub' / 'Epub'}",
                str(ROOT / "test" / "display_page_total" / "DisplayPageTotalTest.cpp"),
                "-o",
                str(binary),
            ],
            cwd=ROOT,
            text=True,
            capture_output=True,
        )
        sys.stderr.write(build.stderr)
        if build.returncode != 0:
            return build.returncode
        run = subprocess.run([str(binary)], cwd=ROOT, text=True, capture_output=True)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        if run.returncode != 0:
            return run.returncode

    # Contract: the user-visible percentages must divide by the frozen total, not by the
    # live estimate, or the menu's "n/m" and its percentage would disagree and drift.
    activity = (ROOT / "src" / "activities" / "reader" / "EpubReaderActivity.cpp").read_text(encoding="utf-8")
    if "float bookProgress = 0.0f;\n  // Same denominator as the \"n/m\" shown next to it" not in activity:
        raise SystemExit("the reader menu percentage must use the frozen denominator")
    if 'LOG_INF("PCT", "spine=%d page=%d shownTotal=%d pct=%d"' not in activity:
        raise SystemExit("the status bar must log its percentage with the frozen total")
    # The internal real-time consumers must keep the live estimate.
    if "const int totalPages = liveTotalPages();" not in activity:
        raise SystemExit("KOReader sync must use the live total, not the frozen display total")
    if "if (const auto page = displayTotalPages())" in activity:
        raise SystemExit("sync must never read the frozen display total")
    if "const int activeTotalPages = section ? section->estimatedTotalPages() : 0;" not in activity:
        raise SystemExit("KOReader sync must keep the live estimate")
    if "CrossPointPosition EpubReaderActivity::getCurrentPosition() const {" not in activity or \
            "const int totalPages = section ? section->estimatedTotalPages() : cachedChapterTotalPageCount;" not in activity:
        raise SystemExit("position persistence must keep the live estimate")

    hyph = (ROOT / "lib" / "Epub" / "Epub" / "hyphenation" / "HyphenationCommon.cpp").read_text(encoding="utf-8")
    if "needed > heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)" not in hyph:
        raise SystemExit("collectCodepoints must refuse a reserve that cannot fit")
    if "cps.reserve(word.size());\n" in hyph and hyph.index("cps.reserve(word.size());") < hyph.index("needed > heap_caps"):
        raise SystemExit("collectCodepoints must check headroom before reserving")

    print("DISPLAY_PAGE_TOTAL_OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
