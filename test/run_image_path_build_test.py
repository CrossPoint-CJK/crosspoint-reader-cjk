#!/usr/bin/env python3
"""The image path builders must be allocation-free, and the check must be able to fail.

The host test overrides every operator new to abort, so a single heap request in the path
builders would terminate it. It drives the real FsHelpers buffer helpers (the same ones the
parser calls): normal resolve, ".." collapse, an over-long path refused without truncation,
an empty src, the cached-name build, and the overflow refusals.

Negative control: the runner rewrites the real PathBuffers.h with a mutation that allocates,
recompiles and reruns, requires a non-zero exit, and restores the original in a finally block.
"""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST_DIR = ROOT / "test" / "image_path_build"
INCLUDES = [TEST_DIR, ROOT / "lib" / "FsHelpers"]
SOURCES = [TEST_DIR / "PathBuildTest.cpp"]
PATH_BUFFERS = ROOT / "lib" / "FsHelpers" / "PathBuffers.h"

MUTATION_ANCHOR = "inline bool normalisePathTo(const char* path, const size_t pathLen, char* out, const size_t outCap, size_t& outLen) {"
MUTATION_REPLACEMENT = (
    MUTATION_ANCHOR + "\n  std::string mutationProbe(path, pathLen);\n  (void)mutationProbe;"
)


def find_compiler() -> str | None:
    return next(
        (
            name
            for name in ("g++", "clang++", "c++")
            if subprocess.run(["sh", "-c", f"command -v {name}"], capture_output=True).returncode == 0
        ),
        None,
    )


def build_and_run(compiler: str) -> int:
    with tempfile.TemporaryDirectory(prefix="image-path-build-") as temp_dir:
        binary = Path(temp_dir) / "PathBuildTest"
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
        if build.returncode != 0:
            sys.stdout.write(build.stdout)
            sys.stderr.write(build.stderr)
            return build.returncode
        run = subprocess.run([str(binary)], cwd=ROOT, text=True, capture_output=True)
        if run.returncode != 0:
            sys.stdout.write(run.stdout)
            sys.stderr.write(run.stderr)
        return run.returncode


def main() -> int:
    compiler = find_compiler()
    if compiler is None:
        print("No host C++ compiler found", file=sys.stderr)
        return 1

    if build_and_run(compiler) != 0:
        return 1
    print("  ok   builders allocate nothing")

    # Real-mutation negative control: make the real builder allocate and require the test to
    # fail, then restore the original in a finally block.
    original = PATH_BUFFERS.read_text(encoding="utf-8")
    if MUTATION_ANCHOR not in original:
        print("FAIL: mutation anchor not found in PathBuffers.h", file=sys.stderr)
        return 1
    try:
        PATH_BUFFERS.write_text(
            original.replace("#include <string_view>", "#include <string>\n#include <string_view>", 1).replace(
                MUTATION_ANCHOR, MUTATION_REPLACEMENT, 1
            ),
            encoding="utf-8",
        )
        mutated_exit = build_and_run(compiler)
    finally:
        PATH_BUFFERS.write_text(original, encoding="utf-8")
    if PATH_BUFFERS.read_text(encoding="utf-8") != original:
        print("FAIL: PathBuffers.h was not restored", file=sys.stderr)
        return 1
    if mutated_exit == 0:
        print("FAIL: an allocating builder was not detected", file=sys.stderr)
        return 1
    print(f"  ok   allocating-builder mutation detected (exit {mutated_exit})")

    print("IMAGE_PATH_BUILD_OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
