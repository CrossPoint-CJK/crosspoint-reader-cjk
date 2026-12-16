#!/usr/bin/env python3
"""Section build failures must be named, classified, and retried when transient.

Compiles the classification unit test and pins every instrumentation point in the real
sources: all Section failure sites call failBuild(), the parser keeps smaller buffer
fallbacks and reports the read/buffer/xml reason, and the reader retries retryable sites
instead of declaring the book invalid.
"""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST_DIR = ROOT / "test" / "section_build_failure"

# StartActive is handled without failing (an active build is kept), so it has no
# failBuild() call site; the rest must each record their site.
SITES = [
    "StreamContents",
    "OpenTmpFile",
    "BuildContextOom",
    "ParserOom",
    "BeginParse",
    "NoActiveBuild",
    "BufferOom",
    "ReadError",
    "ParseError",
    "PageWrite",
    "FinalizeCommit",
    "ZeroPages",
]


def check_contracts() -> list[str]:
    failures = []
    section = (ROOT / "lib" / "Epub" / "Epub" / "Section.cpp").read_text(encoding="utf-8")
    if 'build fail site=%s spine=%d free=%u max=%u' not in section:
        failures.append("Section.cpp: failBuild must log site + spine + free + max")
    for site in SITES:
        if f"failBuild(section_build::FailSite::{site})" not in section:
            failures.append(f"Section.cpp: missing failBuild(section_build::FailSite::{site})")
    # A dropped page line must fail the build, not be committed as a reusable cache.
    parser = (ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.cpp").read_text(encoding="utf-8")
    if "pageBuildFailed_ = true;" not in parser:
        failures.append("ChapterHtmlSlimParser.cpp: a failed page line must set pageBuildFailed_")
    if "ParseErrorReason::PageLineOom" not in parser:
        failures.append("ChapterHtmlSlimParser.cpp: a dropped line must report PageLineOom")
    if "ParseErrorReason::PageLineOom" not in section:
        failures.append("Section.cpp: PageLineOom must map to a fail site")
    # The layout layer must report a refused line too, not only the page layer.
    parsed = (ROOT / "lib" / "Epub" / "Epub" / "ParsedText.cpp").read_text(encoding="utf-8")
    if "bool ParsedText::extractLine(" not in parsed:
        failures.append("ParsedText.cpp: extractLine must report whether it produced the line")
    if "lineDropped_ = true;" not in parsed:
        failures.append("ParsedText.cpp: a refused line must set lineDropped_")
    # Width/line-break table refusals must set the same failure signal as extractLine.
    for needle, why in (
        ("Word widths incomplete; leaving tokens for a later pass", "width table"),
        ("Line break table incomplete; leaving tokens for a later pass", "line break table"),
    ):
        if needle not in parsed:
            failures.append(f"ParsedText.cpp: a refused {why} must bail out of layout")
    if parsed.count("lineDropped_ = true;") < 4:
        failures.append("ParsedText.cpp: every refused layout table must set lineDropped_")
    if "currentTextBlock->lineDropped()" not in parser and "currentTextBlock->lineDropped()" not in parser.replace("self->", ""):
        failures.append("ChapterHtmlSlimParser.cpp: the layout drop must set pageBuildFailed_")
    # A chapter switch must not fail because a build is already running: keep it and
    # report Started. The tmp .bin open is retried after removing a stale file.
    if "build already active for spine" not in section or "return StartBuildResult::Started;" not in section:
        failures.append("Section.cpp: startBuild must keep an already-active build instead of failing")
    if "for (int attempt = 0; !binOpened && attempt < 3; ++attempt)" not in section:
        failures.append("Section.cpp: the tmp .bin open must be retried")
    parser = (ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.cpp").read_text(encoding="utf-8")
    if "PARSE_BUFFER_FALLBACKS[] = {512, 256, 128, 64};" not in parser:
        failures.append("ChapterHtmlSlimParser.cpp: parse buffer fallbacks must reach 64 bytes")
    for needle in ("ParseErrorReason::BufferAlloc", "ParseErrorReason::FileRead", "ParseErrorReason::Xml"):
        if needle not in parser:
            failures.append(f"ChapterHtmlSlimParser.cpp: missing {needle}")
    reader = (ROOT / "src" / "activities" / "reader" / "EpubReaderActivity.cpp").read_text(encoding="utf-8")
    for needle in ("kMaxSectionBuildRetries", "section_build::isRetryable(site)", "lastBuildFailSite()"):
        if needle not in reader:
            failures.append(f"EpubReaderActivity.cpp: missing retry wiring {needle}")
    # A failed chapter-switch build must not throw the reader out of the book.
    for needle in ("recoverToPreviousChapter", "lastRenderedSpine"):
        if needle not in reader:
            failures.append(f"EpubReaderActivity.cpp: missing chapter-switch fallback {needle}")
    # The three non-fatal parser sites must log the heap state so the layer is visible.
    if parser.count("free=%u max=%u") < 6:
        failures.append("ChapterHtmlSlimParser.cpp: element/anchor failures must log free/max")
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
    with tempfile.TemporaryDirectory(prefix="section-build-failure-") as temp_dir:
        binary = Path(temp_dir) / "SectionBuildFailureTest"
        command = [
            compiler,
            "-std=c++20",
            "-O0",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'lib' / 'Epub' / 'Epub'}",
            str(TEST_DIR / "SectionBuildFailureTest.cpp"),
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
