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
using TokenCapacityGuard::canAllocate;
using TokenCapacityGuard::canGrow;

int main() {
  // Sizing: 7 payload bytes per slot, plus three word-granular bool vectors (4 B per
  // 32 slots each) and per-allocation overhead for the six separate reserves.
  static_assert(bytesFor(0) == 96);
  static_assert(bytesFor(8) == 8 * 7 + 3 * 4 + 96);
  static_assert(bytesFor(16) == 16 * 7 + 3 * 4 + 96);
  static_assert(bytesFor(256) == 256 * 7 + 3 * 32 + 96);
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

  // The two on-device abort sites: MaxAlloc 692 B and 468 B. A 16-slot grow (118 B)
  // still fits, but any larger token-vector grow or arena/string request does not.
  assert(canGrow(16, 692));
  assert(!canGrow(128, 692));
  assert(canGrow(16, 468));
  assert(!canGrow(128, 468));
  assert(canAllocate(96, 692));
  assert(!canAllocate(496, 468));
  assert(canAllocate(64, 468));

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
    # The hyphenation split reserves its width block and both arena halves before the first
    # column mutation, so a refusal cannot leave the token columns at different lengths.
    "if (!wordWidths.reserve(wordWidths.size() + 1)) {",
    "if (!wordArena.reserve(prefix.size() + remainder.size() + 2)) {",
    "size_t cjkCharacterBreakByteOffsets(const std::string_view text, uint16_t* offsets, const size_t capacity)",
    "if (!ensureTokenCapacity(breakCount + 1)) return;",
    # pushWord, hyphenation and addWord must grow the token arrays through the same gate,
    # or the single-token path bypasses admission entirely.
    "if (!reserveTokens(size() + 1)) return;",
    "if (!reserveTokens(size() + 1)) return false;",
    "if (!TokenCapacityGuard::canGrow(newCapacity, maxBlock))",
    "if (!ensureTokenCapacity(word.size())) return;",
):
    if needle not in PARSED:
        raise SystemExit(f"ParsedText is missing the guarded growth path: {needle}")

print("TOKEN_CAPACITY_GUARD_OK")
