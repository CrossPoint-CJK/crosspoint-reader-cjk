#pragma once

#include <cstddef>
#include <cstdint>

// Sizing and admission rules for growing ParsedText's six parallel token vectors.
// This lives in its own header so the abort-prevention decision can be unit tested:
// std::vector::reserve throws bad_alloc, and this firmware builds with
// -fno-exceptions, so an unchecked growth request terminates the device.
namespace TokenCapacityGuard {

constexpr size_t bytesFor(const size_t capacity) {
  // uint32 offsets, uint16 lengths, one-byte styles, and three bit-packed bool vectors.
  return capacity * (sizeof(uint32_t) + sizeof(uint16_t) + sizeof(uint8_t)) + ((capacity + 7) / 8) * 3;
}

// Growth is only allowed when the largest free block covers every vector at once.
constexpr bool canGrow(const size_t capacity, const size_t maxAllocBlock) {
  return maxAllocBlock >= bytesFor(capacity);
}

// Generic admission for a single container growth (arena bytes, per-word strings).
constexpr bool canAllocate(const size_t bytes, const size_t maxAllocBlock) { return maxAllocBlock >= bytes; }

}  // namespace TokenCapacityGuard
