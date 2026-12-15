#!/usr/bin/env python3
"""The Home cover pipeline must decide on the heap before decoding, and give up for good.

Compiles the admission unit test and pins the real sources: Epub::generateThumbBmp checks
the decoder headroom before touching the zip/SD and leaves a persistent no-thumbnail
marker on failure (it must not delete the thumb, which made Home retry every entry);
HomeActivity checks the cover-snapshot headroom, stops retrying once it failed, and
releases the pipeline before entering the reader.
"""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST_DIR = ROOT / "test" / "cover_pipeline_heap"


def check_contracts() -> list[str]:
    failures = []
    epub = (ROOT / "lib" / "Epub" / "Epub.cpp").read_text(encoding="utf-8")
    for needle in (
        "JpegToBmpConverter::requiredHeapBytes()",
        "cover_pipeline::heapAllowsDecode(ESP.getFreeHeap(), requiredBytes)",
        "writeNoThumbnailMarker(getThumbBmpPath(height))",
    ):
        if needle not in epub:
            failures.append(f"Epub.cpp: missing cover heap admission {needle}")
    if "Storage.remove(getThumbBmpPath(height).c_str())" in epub:
        failures.append("Epub.cpp: a failed thumbnail must leave the no-thumbnail marker, not delete it")

    converter = (ROOT / "lib" / "JpegToBmpConverter" / "JpegToBmpConverter.h").read_text(encoding="utf-8")
    if "static size_t requiredHeapBytes();" not in converter:
        failures.append("JpegToBmpConverter.h: requiredHeapBytes() must expose the real need")

    epub_h = (ROOT / "lib" / "Epub" / "Epub.h").read_text(encoding="utf-8")
    if "void markThumbnailUnavailable(int height) const;" not in epub_h:
        failures.append("Epub.h: markThumbnailUnavailable() must exist so Home can skip without loading")

    home = (ROOT / "src" / "activities" / "home" / "HomeActivity.cpp").read_text(encoding="utf-8")
    for needle in (
        "cover_pipeline::heapAllowsCoverBuffer(largest, needed)",
        "coverBufferUnavailable = true;",
        "stopRecentCoverPipeline();",
        "cover_pipeline::heapAllowsDecode(ESP.getFreeHeap(), requiredBytes)",
        "epub.markThumbnailUnavailable(coverHeight)",
        'HeapTrace::mark("cover-gen-done")',
    ):
        if needle not in home:
            failures.append(f"HomeActivity.cpp: missing cover-buffer admission {needle}")
    if home.count("stopRecentCoverPipeline();") < 2:
        failures.append("HomeActivity.cpp: onExit and onSelectBook must stop the cover pipeline")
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
    with tempfile.TemporaryDirectory(prefix="cover-pipeline-heap-") as temp_dir:
        binary = Path(temp_dir) / "CoverPipelineHeapTest"
        command = [
            compiler,
            "-std=c++20",
            "-O0",
            "-Wall",
            "-Wextra",
            f"-I{ROOT / 'lib' / 'Epub'}",
            str(TEST_DIR / "CoverPipelineHeapTest.cpp"),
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
