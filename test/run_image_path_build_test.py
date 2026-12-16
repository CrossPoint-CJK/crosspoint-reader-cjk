#!/usr/bin/env python3
"""The image path builders must be allocation-free, and the check must be able to fail.

The host test overrides every operator new to abort, so a single heap request in the path
builders would terminate it. It drives the real FsHelpers buffer helpers (the same ones the
parser calls): normal resolve, ".." collapse, an over-long path refused without truncation, a
550-byte URI resolved (the old 512 B cap rejected it), an empty src, the cached-name build,
and the overflow refusals.

Negative control: a shadow include directory holds a mutated PathBuffers.h that allocates, so
the real source is never written. The mutated copy must still compile and then fail at run
time (a build error is not accepted as a counter-proof).
"""

import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
TEST_DIR = ROOT / "test" / "image_path_build"
PATH_BUFFERS = ROOT / "lib" / "FsHelpers" / "PathBuffers.h"

MUTATION_ANCHOR = (
    "inline bool normalisePathTo(const char* path, const size_t pathLen, char* out, const size_t outCap, "
    "size_t& outLen) {"
)


def build_and_run(compiler: str, shadow: pathlib.Path | None) -> tuple[bool, int, str]:
    includes = [TEST_DIR, ROOT / "lib" / "FsHelpers"]
    if shadow is not None:
        includes.insert(0, shadow)
    with tempfile.TemporaryDirectory(prefix="image-path-build-") as temp_dir:
        binary = pathlib.Path(temp_dir) / "PathBuildTest"
        command = [
            compiler,
            "-std=c++20",
            "-O0",
            "-Wall",
            "-Wextra",
            *[f"-I{path}" for path in includes],
            str(TEST_DIR / "PathBuildTest.cpp"),
            "-o",
            str(binary),
        ]
        build = subprocess.run(command, cwd=ROOT, text=True, capture_output=True)
        if build.returncode != 0:
            return False, build.returncode, build.stdout + build.stderr
        run = subprocess.run([str(binary)], cwd=ROOT, text=True, capture_output=True)
        return True, run.returncode, run.stdout + run.stderr


def main() -> int:
    compiler = next((name for name in ("g++", "clang++", "c++") if shutil.which(name)), None)
    if compiler is None:
        print("No host C++ compiler found", file=sys.stderr)
        return 1

    built, rc, output = build_and_run(compiler, None)
    if not built or rc != 0:
        print(output, file=sys.stderr)
        return 1
    print("  ok   builders allocate nothing")

    # Real-mutation negative control through a shadow include: the mutated header must compile
    # and then abort the test. The real PathBuffers.h is never written.
    original = PATH_BUFFERS.read_text(encoding="utf-8")
    if MUTATION_ANCHOR not in original:
        print("FAIL: mutation anchor not found in PathBuffers.h", file=sys.stderr)
        return 1
    mutated = original.replace(
        "#include <string_view>", "#include <string>\n#include <string_view>", 1
    ).replace(MUTATION_ANCHOR, MUTATION_ANCHOR + "\n  std::string mutationProbe(path, pathLen);\n  (void)mutationProbe;", 1)
    if mutated == original:
        print("FAIL: mutation produced no change", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory(prefix="image-path-shadow-") as shadow_dir:
        shadow = pathlib.Path(shadow_dir)
        (shadow / "PathBuffers.h").write_text(mutated, encoding="utf-8")
        built, rc, output = build_and_run(compiler, shadow)
    if not built:
        print("FAIL: the mutated PathBuffers.h did not compile (not a valid counter-proof)", file=sys.stderr)
        print(output, file=sys.stderr)
        return 1
    if rc == 0:
        print("FAIL: an allocating builder was not detected", file=sys.stderr)
        return 1
    if PATH_BUFFERS.read_text(encoding="utf-8") != original:
        print("FAIL: the real PathBuffers.h changed", file=sys.stderr)
        return 1
    print(f"  ok   allocating-builder mutation detected (exit {rc})")

    print("IMAGE_PATH_BUILD_OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
