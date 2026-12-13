#!/usr/bin/env python3

import pathlib
import shutil
import subprocess
import tempfile


root = pathlib.Path(__file__).resolve().parents[1]
source = root / "test" / "reader_build_wait_policy" / "ReaderBuildWaitPolicyTest.cpp"
compiler = next((path for name in ("clang++", "g++", "c++") if (path := shutil.which(name))), None)

if compiler is None:
    raise SystemExit("No host C++ compiler found")

with tempfile.TemporaryDirectory() as temp_dir:
    binary = pathlib.Path(temp_dir) / "ReaderBuildWaitPolicyTest.exe"
    subprocess.run(
        [compiler, "-std=c++20", "-O2", "-Wall", "-Wextra", "-pedantic", f"-I{root}", str(source), "-o",
         str(binary)],
        check=True,
    )
    subprocess.run([str(binary)], check=True)

activity = (root / "src" / "activities" / "reader" / "EpubReaderActivity.cpp").read_text(encoding="utf-8")
required = [
    '#include "ReaderBuildWaitPolicy.h"',
    "const ReaderBuildWaitPlan plan = planReaderBuildWait(anchorPending",
    "if (section->pageCount == 0 || !pendingAnchor.empty()) {",
]
for needle in required:
    if needle not in activity:
        raise SystemExit(f"reader build-wait policy is not wired into the render path: {needle}")
if "showing page %d while indexing" not in activity:
    raise SystemExit("turn fallback does not log the watermark page it shows")

print("READER_BUILD_WAIT_POLICY_OK")
