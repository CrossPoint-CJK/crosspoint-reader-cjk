#!/usr/bin/env python3
"""Host fixture for the embedded-image JPEG decode path (no device needed).

Compiles the real JpegToFramebufferConverter and JPEGDEC against a stub framebuffer and a
POSIX-file HalStorage, then decodes a small (135x226) and a large (600x800) baseline JPEG.
Both must decode at the measured gate (sizeof(JPEGDEC) + 4 KB) and be refused cleanly one
byte below it, proving the old 53 KB estimate was the reason device images stayed black.

Reversal: restoring the 20 KB + 16 KB gate makes the decode cases fail; restoring the
shared_ptr image block fails the ownership contract in run_page_image_arena_test.py.
"""

import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST_DIR = ROOT / "test" / "jpeg_decode_fixture"
STUBS = ROOT / "test" / "support" / "host_stubs"
FIXTURES = ROOT / "test" / "fixtures" / "jpeg_decode"


def find_jpegdec_src() -> Path | None:
    for candidate in sorted((ROOT / ".pio" / "libdeps").glob("*/JPEGDEC/src")):
        if (candidate / "JPEGDEC.cpp").is_file():
            return candidate
    return None


def ensure_jpegdec_src() -> Path | None:
    src = find_jpegdec_src()
    if src is not None:
        return src
    pio = os.environ.get("PLATFORMIO") or "pio"
    # The gate runs host tests before its firmware build, so a fresh worktree may not have
    # the library installed yet. Install the default environment's libdeps (no build).
    subprocess.run([pio, "pkg", "install", "-e", "default"], cwd=ROOT, text=True, capture_output=True)
    return find_jpegdec_src()


INCLUDES = [
    TEST_DIR,
    STUBS,
    ROOT / "lib" / "Epub" / "Epub" / "converters",
    ROOT / "lib" / "Epub" / "Epub",
    ROOT / "lib" / "Epub",
    ROOT / "lib" / "Memory",
]


def main() -> int:
    if not (FIXTURES / "small_135x226.jpg").is_file() or not (FIXTURES / "large_600x800.jpg").is_file():
        print("FAIL: JPEG fixtures are missing under test/fixtures/jpeg_decode", file=sys.stderr)
        return 1

    jpegdec = ensure_jpegdec_src()
    if jpegdec is None:
        print("FAIL: JPEGDEC source not found under .pio/libdeps/*/JPEGDEC/src", file=sys.stderr)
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

    sources = [
        TEST_DIR / "JpegDecodeFixtureTest.cpp",
        ROOT / "lib" / "Epub" / "Epub" / "converters" / "JpegToFramebufferConverter.cpp",
        ROOT / "lib" / "Epub" / "Epub" / "converters" / "ImageToFramebufferDecoder.cpp",
        jpegdec / "JPEGDEC.cpp",
    ]

    with tempfile.TemporaryDirectory(prefix="jpeg-decode-fixture-") as temp_dir:
        binary = Path(temp_dir) / "JpegDecodeFixtureTest"
        command = [
            compiler,
            "-std=c++20",
            "-O0",
            "-Wall",
            "-Wextra",
            "-fsanitize=address",
            "-fno-omit-frame-pointer",
            "-D__LINUX__",
            *[f"-I{path}" for path in INCLUDES],
            f"-I{jpegdec}",
            *[str(path) for path in sources],
            "-o",
            str(binary),
        ]
        build = subprocess.run(command, cwd=ROOT, text=True, capture_output=True)
        sys.stdout.write(build.stdout)
        sys.stderr.write(build.stderr)
        if build.returncode != 0:
            return build.returncode
        run = subprocess.run(
            [str(binary), str(FIXTURES), temp_dir],
            cwd=ROOT,
            text=True,
            capture_output=True,
            env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1"),
        )
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        return run.returncode


if __name__ == "__main__":
    sys.exit(main())
