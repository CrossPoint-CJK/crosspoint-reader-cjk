#pragma once

#include <cstddef>
#include <cstdint>

// Sizing and admission rules for growing ParsedText's six parallel token vectors.
// This lives in its own header so the abort-prevention decision can be unit tested:
// std::vector::reserve throws bad_alloc, and this firmware builds with
// -fno-exceptions, so an unchecked growth request terminates the device.
namespace TokenCapacityGuard {

// Allocator overhead per vector: six separate allocations, each rounded up by the
// heap implementation. Kept generous on purpose - a request that merely equals the
// arithmetic total is not a request that succeeds six times in a row.
constexpr size_t kAllocationOverheadBytes = 16;

constexpr size_t bytesFor(const size_t capacity) {
  // uint32 offsets, uint16 lengths, one-byte styles.
  const size_t payload = capacity * (sizeof(uint32_t) + sizeof(uint16_t) + sizeof(uint8_t));
  // vector<bool> allocates machine words, not bits: round each of the three up to a
  // 4-byte word and count them separately.
  const size_t boolVector = ((capacity + 31) / 32) * sizeof(uint32_t);
  return payload + boolVector * 3 + kAllocationOverheadBytes * 6;
}

// Growth is only allowed when the largest free block covers every vector at once.
constexpr bool canGrow(const size_t capacity, const size_t maxAllocBlock) {
  return maxAllocBlock >= bytesFor(capacity);
}

// Generic admission for a single container growth (arena bytes, per-word strings).
constexpr bool canAllocate(const size_t bytes, const size_t maxAllocBlock) { return maxAllocBlock >= bytes; }

}  // namespace TokenCapacityGuard
