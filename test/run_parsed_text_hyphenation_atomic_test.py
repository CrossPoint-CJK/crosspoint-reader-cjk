#!/usr/bin/env python3
"""The hyphenation split must reserve every column and both arena halves before mutating.

Reversing the order (or dropping a reserve) lets a refused allocation leave the token
columns at different lengths, which the layout then indexes past the end. The host test
also drives the real ParsedText: healthy heap splits the word, a refused arena block and
a refused token growth both keep the word whole.
"""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST_DIR = ROOT / "test" / "parsed_text_hyphenation_atomic"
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
    TEST_DIR / "HyphenationAtomicTest.cpp",
    ROOT / "lib" / "Epub" / "Epub" / "ParsedText.cpp",
    ROOT / "lib" / "Epub" / "Epub" / "WordArena.cpp",
    ROOT / "lib" / "hal" / "HeapInventory.cpp",
    ROOT / "lib" / "Utf8" / "Utf8.cpp",
]

PARSED = (ROOT / "lib" / "Epub" / "Epub" / "ParsedText.cpp").read_text(encoding="utf-8")


def hyphenate_body() -> str:
    start = PARSED.index("bool ParsedText::hyphenateWordAtIndex")
    end = PARSED.index("bool ParsedText::extractLine", start)
    return PARSED[start:end]


def check_contracts() -> list[str]:
    failures = []
    body = hyphenate_body()

    width_reserve = "if (!wordWidths.reserve(wordWidths.size() + 1))"
    token_reserve = "if (!reserveTokens(size() + 1)) return false;"
    arena_reserve = "if (!wordArena.reserve(prefix.size() + remainder.size() + 2))"
    for needle in (width_reserve, token_reserve, arena_reserve):
        if needle not in body:
            failures.append(f"hyphenateWordAtIndex is missing {needle!r}")

    # Every reserve must precede the first column mutation.
    if all(needle in body for needle in (width_reserve, token_reserve, arena_reserve)):
        first_mutation = body.index("wordOffsets[wordIndex] = prefixOffset;")
        for needle in (width_reserve, token_reserve, arena_reserve):
            if body.index(needle) > first_mutation:
                failures.append(f"hyphenateWordAtIndex mutates a column before {needle!r}")

    # The old shapes must be gone: replaceWord swallowed a refused arena append, and the
    # width slot was inserted after the token columns.
    if "replaceWord" in PARSED:
        failures.append("replaceWord must be gone (it swallowed a refused arena append)")
    if "heapAllowsGrowth" in PARSED:
        failures.append("heapAllowsGrowth must be gone (the reserves now admit growth)")
    if "wordWidths.canAppendOne()" in body:
        failures.append("the width slot must be reserved, not only probed")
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

    with tempfile.TemporaryDirectory(prefix="hyphenation-atomic-") as temp_dir:
        binary = Path(temp_dir) / "HyphenationAtomicTest"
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
        if run.returncode != 0:
            return run.returncode

    # Counter-proof is the contract check above: deleting the width reserve from production
    # makes check_contracts() fail. (A runtime mutation build was tried and did not distinguish,
    # because the later column inserts still refuse the same block.)
    return 0


if __name__ == "__main__":
    sys.exit(main())
