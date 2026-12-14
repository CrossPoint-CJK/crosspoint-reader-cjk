#pragma once

#include <cstdint>

// Heap floors measured on X4 for the wolfSSL handshake. Field: wolfSSL_connect
// failed with -125 MEMORY_E at free=36668/max=31732 during an OTA release check,
// and later probes put the contiguous-block requirement at 21,492 bytes with
// ~34 KB free. Both are hard floors: below either one the handshake cannot
// complete, and attempting it only burns the heap that the clean failure path
// needs (or aborts in std::bad_alloc, since exceptions are disabled).
constexpr uint32_t NET_TLS_MIN_FREE_BYTES = 34000;
constexpr uint32_t NET_TLS_MIN_MAX_ALLOC_BYTES = 21492;

struct NetHeadroom {
  uint32_t freeBytes;
  uint32_t maxAllocBytes;
};

// The single decision both TLS entry points use; kept dependency-free so host
// tests can exercise it without the Arduino/ESP-IDF headers.
inline bool tlsHeadroomSufficient(const NetHeadroom& headroom) {
  return headroom.freeBytes >= NET_TLS_MIN_FREE_BYTES && headroom.maxAllocBytes >= NET_TLS_MIN_MAX_ALLOC_BYTES;
}
