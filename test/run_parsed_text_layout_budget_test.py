#!/usr/bin/env python3
"""Paragraph layout must not make any single heap request larger than 512 B.

A 500-word paragraph needs 84 break indices and DP tables long enough to span several
blocks. The host test measures every allocation inside layoutAndExtractLines; a 1 KiB
chunk size or a flat vector growing past 512 B fails the maxRequest assertion.
"""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST_DIR = ROOT / "test" / "parsed_text_layout_budget"
STUBS = ROOT / "test" / "support" / "host_stubs"
INCLUDES = [
    TEST_DIR,
    STUBS,
    ROOT / "lib" / "Epub" / "Epub",
    ROOT / "lib" / "Epub",
    ROOT / "lib" / "EpdFont",
    ROOT / "lib" / "GfxRenderer",
    ROOT / "lib" / "Utf8",
    ROOT / "lib" / "MiniBidi",
    ROOT / "lib" / "hal",
    ROOT / "lib",
]
SOURCES = [
    TEST_DIR / "LayoutBudgetTest.cpp",
    ROOT / "lib" / "Epub" / "Epub" / "ParsedText.cpp",
    ROOT / "lib" / "Epub" / "Epub" / "WordArena.cpp",
    ROOT / "lib" / "hal" / "HeapInventory.cpp",
    ROOT / "lib" / "Utf8" / "Utf8.cpp",
]


CONTRACTS = [
    (ROOT / "lib" / "Epub" / "Epub" / "ParsedText.h",
     "const std::function<void(std::unique_ptr<TextBlock>)>& processLine"),
    (ROOT / "lib" / "Epub" / "Epub" / "ParsedText.cpp", "std::unique_ptr<TextBlock>(new (std::nothrow) TextBlock("),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.h", "std::unique_ptr<TextBlock> ownedBlock;"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.h", "PageLine(std::unique_ptr<TextBlock> block, const int16_t xPos"),
    (ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.h",
     "void addLineToPage(std::unique_ptr<TextBlock> line);"),
    (ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.cpp",
     "[self](std::unique_ptr<TextBlock> textBlock) { self->addLineToPage(std::move(textBlock)); }"),
    (ROOT / "src" / "activities" / "settings" / "TextSettingsPreview.h",
     "std::vector<std::unique_ptr<TextBlock>> lines;"),
]


def check_contracts() -> list[str]:
    failures = []
    for path, needle in CONTRACTS:
        if needle not in path.read_text(encoding="utf-8"):
            failures.append(f"missing contract in {path.relative_to(ROOT)}: {needle}")
    # No shared_ptr<TextBlock> may remain anywhere in production or test sources.
    for path in list((ROOT / "lib").rglob("*.h")) + list((ROOT / "lib").rglob("*.cpp")) + \
            list((ROOT / "src").rglob("*.h")) + list((ROOT / "src").rglob("*.cpp")):
        if "shared_ptr<TextBlock>" in path.read_text(encoding="utf-8", errors="ignore"):
            failures.append(f"shared_ptr<TextBlock> must not remain in {path.relative_to(ROOT)}")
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

    with tempfile.TemporaryDirectory(prefix="parsed-text-layout-budget-") as temp_dir:
        binary = Path(temp_dir) / "LayoutBudgetTest"
        command = [
            compiler,
            "-std=c++20",
            "-O0",
            "-Wall",
            "-Wextra",
            "-Wno-mismatched-new-delete",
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
