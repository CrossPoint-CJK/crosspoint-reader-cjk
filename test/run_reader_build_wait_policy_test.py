#!/usr/bin/env python3

import pathlib
import shutil
import subprocess
import tempfile


root = pathlib.Path(__file__).resolve().parents[1]
cases = [
    ("ReaderBuildWaitPolicyTest", "test/reader_build_wait_policy/ReaderBuildWaitPolicyTest.cpp"),
    ("ReaderBuildLoopFixtureTest", "test/reader_build_wait_policy/ReaderBuildLoopFixtureTest.cpp"),
]
compiler = next((path for name in ("clang++", "g++", "c++") if (path := shutil.which(name))), None)

if compiler is None:
    raise SystemExit("No host C++ compiler found")

with tempfile.TemporaryDirectory() as temp_dir:
    for name, relative in cases:
        binary = pathlib.Path(temp_dir) / f"{name}.exe"
        subprocess.run(
            [compiler, "-std=c++20", "-O2", "-Wall", "-Wextra", "-pedantic", f"-I{root}", str(root / relative),
             "-o", str(binary)],
            check=True,
        )
        subprocess.run([str(binary)], check=True)

activity = (root / "src" / "activities" / "reader" / "EpubReaderActivity.cpp").read_text(encoding="utf-8")
required = [
    '#include "ReaderBuildTick.h"',
    '#include "ReaderBuildWaitPolicy.h"',
    "const ReaderBuildWaitPlan plan = planReaderBuildWait(anchorPending",
    "if (section->pageCount == 0 || !pendingAnchor.empty()) {",
    "runReaderBuildTick(",
    "planReaderBuildTick(tick)",
    "tick.targetPage = pendingResumePage ? static_cast<int>(*pendingResumePage) : section->currentPage;",
]
for needle in required:
    if needle not in activity:
        raise SystemExit(f"reader build scheduling is not wired into the activity: {needle}")
if "showing page %d while indexing" not in activity:
    raise SystemExit("turn fallback does not log the watermark page it shows")

# The executor's serve stage must be the real pending-page logic, not a placeholder.
start = activity.index("runReaderBuildTick(")
end = activity.index("if (buildResult == Section::BuildResult::Cancelled", start)
serve_block = activity[start:end]
for needle in (
    "resolvePendingAnchor();",
    "resolvePendingResumePage();",
    "waitingForCurrentPage.store(false",
    "applyDeferredReposition()",
):
    if needle not in serve_block:
        raise SystemExit(f"serve stage is not the real pending-page logic: {needle}")
if "[] {}" in serve_block:
    raise SystemExit("serve stage is an empty callback")

print("READER_BUILD_WAIT_POLICY_OK")
