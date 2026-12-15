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

SITES = [
    "StartActive",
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
