#!/usr/bin/env python3
"""The advance-table scratch buffer must degrade in steps instead of shredding the heap."""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
STUBS = ROOT / "test" / "support" / "host_stubs"

SOURCE = r'''
#include "AdvanceBuffer.h"

#include <cassert>
#include <cstdio>

int main() {
  using AdvanceBuffer::bytesFor;
  using AdvanceBuffer::codepointsFor;

  // Three tiers, never a partial size.
  assert(bytesFor(64 * 1024) == 16 * 1024);
  assert(bytesFor(16 * 1024) == 16 * 1024);
  assert(bytesFor(16 * 1024 - 1) == 8 * 1024);
  assert(bytesFor(8 * 1024) == 8 * 1024);
  assert(bytesFor(8 * 1024 - 1) == 4 * 1024);
  assert(bytesFor(4 * 1024) == 4 * 1024);
  // Below the smallest tier there is no buffer: the caller must not allocate small chunks.
  assert(bytesFor(4 * 1024 - 1) == 0);
  assert(bytesFor(0) == 0);

  // Codepoint counts match the byte tiers.
  assert(codepointsFor(16 * 1024) == 4096);
  assert(codepointsFor(8 * 1024) == 2048);
  assert(codepointsFor(4 * 1024) == 1024);

  std::printf("ADVANCE_BUFFER_TIERS_OK\n");
  return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    tmp_path = Path(tmp)
    source = tmp_path / "advance_buffer_test.cpp"
    binary = tmp_path / "advance_buffer_test"
    source.write_text(SOURCE)
    subprocess.run(
        [
            "c++",
            "-std=c++20",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Ilib/EpdFont",
            "-Itest/support/host_stubs",
            str(source),
            "-o",
            str(binary),
        ],
        cwd=ROOT,
        check=True,
    )
    subprocess.run([str(binary)], check=True)

FONT = (ROOT / "lib" / "EpdFont" / "SdCardFont.cpp").read_text(encoding="utf-8")
for needle in (
    "AdvanceBuffer::bytesFor(maxBlock)",
    "advance buffer=%u allocs=1 maxAlloc=%u",
    "if (bytes == 0) return 0;",  # no small-allocation fallback
):
    if needle not in FONT:
        raise SystemExit(f"SdCardFont.cpp is missing: {needle}")
if "delete[] codepoints;" in FONT:
    raise SystemExit("the per-call scratch allocation must be gone")

print("ADVANCE_BUFFER_OK")
