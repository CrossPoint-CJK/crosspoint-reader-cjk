// Host check for the TLS heap floors used before wolfSSL_connect (T27).
#include <network/NetHeadroom.h>

#include <cstdio>
#include <cstdlib>

namespace {

int failures = 0;

void expect(const bool condition, const char* what) {
  if (condition) return;
  std::fprintf(stderr, "FAIL: %s\n", what);
  ++failures;
}

void check(const uint32_t freeBytes, const uint32_t maxAlloc, const bool allowed, const char* what) {
  const NetHeadroom headroom{freeBytes, maxAlloc};
  expect(tlsHeadroomSufficient(headroom) == allowed, what);
}

}  // namespace

int main() {
  // Both floors are hard: dropping either one must refuse the handshake.
  check(NET_TLS_MIN_FREE_BYTES, NET_TLS_MIN_MAX_ALLOC_BYTES, true, "exactly at both floors is allowed");
  check(NET_TLS_MIN_FREE_BYTES - 1, NET_TLS_MIN_MAX_ALLOC_BYTES, false, "one byte short of free is refused");
  check(NET_TLS_MIN_FREE_BYTES, NET_TLS_MIN_MAX_ALLOC_BYTES - 1, false, "one byte short of maxAlloc is refused");
  check(NET_TLS_MIN_FREE_BYTES, NET_TLS_MIN_MAX_ALLOC_BYTES + 1, true, "more contiguous heap is allowed");
  check(NET_TLS_MIN_FREE_BYTES + 1, NET_TLS_MIN_MAX_ALLOC_BYTES, true, "more free heap is allowed");
  check(36668, 31732, true, "the earlier field sample (36668/31732) would pass the gate");
  check(36668, 9000, false, "a fragmented 36 KB heap is refused");
  check(20000, 21492, false, "maxAlloc alone is not enough");
  check(0, 0, false, "empty heap is refused");
  expect(NET_TLS_MIN_MAX_ALLOC_BYTES == 21492, "maxAlloc floor stays at the measured 21492 bytes");
  expect(NET_TLS_MIN_FREE_BYTES == 34000, "free floor stays at 34000 bytes");

  if (failures != 0) return 1;
  std::puts("TLS_HEADROOM_GATE_OK");
  return 0;
}
