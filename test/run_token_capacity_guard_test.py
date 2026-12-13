#!/usr/bin/env python3
"""Token-vector growth must be admitted by the largest free block, never by hope.

ParsedText grows six parallel vectors at once. Under -fno-exceptions a reserve() that
cannot be satisfied aborts the firmware, so production asks this header first. The
test pins the sizing formula and the admission boundary, and checks that the guard
rejects the block sizes the device actually reported when it aborted.
"""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

SOURCE = r'''
#include <cassert>
#include <cstdint>

#include <TokenCapacityGuard.h>

using TokenCapacityGuard::bytesFor;
using TokenCapacityGuard::canGrow;

int main() {
  // Sizing: 4-byte offsets + 2-byte lengths + 1-byte styles + three bit-packed bools.
  static_assert(bytesFor(0) == 0);
  static_assert(bytesFor(8) == 56 + 3);
  static_assert(bytesFor(16) == 112 + 6);
  static_assert(bytesFor(256) == 256 * 7 + 96);
  // Capacity growth is monotonic, so a larger request never looks cheaper.
  static_assert(bytesFor(1024) > bytesFor(512));

  // Admission boundary: exactly the requirement fits, one byte less does not.
  const size_t needed = bytesFor(256);
  assert(canGrow(256, needed));
  assert(!canGrow(256, needed - 1));

  // The device aborted with MaxAlloc 3828 bytes while a paragraph wanted to grow:
  // that request must now be refused instead of terminating the firmware.
  assert(!canGrow(1024, 3828));
  assert(!canGrow(2048, 3828));
  // A healthy heap still admits the same growth, so layout is unchanged there.
  assert(canGrow(256, 64 * 1024));

  // Zero and tiny blocks never admit growth (a fresh paragraph asks for >= 16 slots).
  assert(!canGrow(16, 0));
  assert(!canGrow(16, bytesFor(16) - 1));
  assert(canGrow(16, bytesFor(16)));
}
'''

with tempfile.TemporaryDirectory() as tmp:
    tmp_path = Path(tmp)
    source = tmp_path / "token_capacity_guard_test.cpp"
    binary = tmp_path / "token_capacity_guard_test"
    source.write_text(SOURCE)
    subprocess.run(
        ["c++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-Ilib/Epub/Epub", str(source), "-o", str(binary)],
        cwd=ROOT,
        check=True,
    )
    subprocess.run([str(binary)], check=True)

# Production must consult the guard before touching the vectors.
PARSED = (ROOT / "lib" / "Epub" / "Epub" / "ParsedText.cpp").read_text(encoding="utf-8")
for needle in (
    "TokenCapacityGuard::bytesFor(newCapacity)",
    "TokenCapacityGuard::canGrow(newCapacity, maxBlock)",
    "tokenCapacityExhausted_ = true",
    "if (!ensureTokenCapacity(breakOffsets.size() + 1)) return;",
    "if (!ensureTokenCapacity(word.length())) return;",
):
    if needle not in PARSED:
        raise SystemExit(f"ParsedText is missing the guarded growth path: {needle}")

print("TOKEN_CAPACITY_GUARD_OK")
