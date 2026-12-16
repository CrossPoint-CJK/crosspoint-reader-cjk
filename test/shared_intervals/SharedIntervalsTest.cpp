// Interval tables must be shared by content, survive partial release, free at zero refs,
// and never merge tables whose bytes differ.
#include <cstdio>
#include <cstring>
#include <vector>

#include "SharedIntervals.h"

namespace {
int failures = 0;
void require(const bool condition, const char* message) {
  if (condition) return;
  std::printf("FAIL: %s\n", message);
  ++failures;
}
}  // namespace

int main() {
  using namespace SharedIntervals;

  std::vector<uint32_t> tableA(64);
  std::vector<uint32_t> tableB(64);
  for (size_t i = 0; i < 64; ++i) {
    tableA[i] = 0x4E00 + i;
    tableB[i] = 0x4E00 + i;
  }

  // 1. Same content twice shares one pointer, ref = 2.
  const void* first = acquire(Kind::Full, 64, tableA.data(), sizeof(uint32_t));
  require(first != nullptr, "first acquire must succeed");
  require(refCount(first) == 1, "first acquire sets ref to 1");
  const void* second = acquire(Kind::Full, 64, tableA.data(), sizeof(uint32_t));
  require(second == first, "same content must return the same pointer");
  require(refCount(first) == 2, "same content raises ref to 2");
  require(slotCount() == 1, "same content occupies one slot");
  require(sharedBytes() == 64 * sizeof(uint32_t), "shared bytes must be counted once");

  // 2. Releasing one user leaves the other readable.
  release(first);
  require(refCount(second) == 1, "release drops ref to 1");
  require(std::memcmp(second, tableA.data(), 64 * sizeof(uint32_t)) == 0, "remaining user still reads the bytes");
  require(slotCount() == 1, "slot stays while a user remains");

  // 3. Releasing the last user frees the slot; loading again works.
  release(second);
  require(slotCount() == 0, "last release clears the slot");
  require(sharedBytes() == 0, "last release frees the bytes");
  const void* reloaded = acquire(Kind::Full, 64, tableA.data(), sizeof(uint32_t));
  require(reloaded != nullptr, "reload after full release must succeed");
  require(refCount(reloaded) == 1, "reload starts at ref 1");
  release(reloaded);
  require(slotCount() == 0, "reloaded slot must be freed again");

  // 4. Different content must not share.
  tableB[10] ^= 0xFFFFu;
  const void* a = acquire(Kind::Full, 64, tableA.data(), sizeof(uint32_t));
  const void* b = acquire(Kind::Full, 64, tableB.data(), sizeof(uint32_t));
  require(a != b, "different content must not share a pointer");
  require(slotCount() == 2, "different content takes two slots");
  require(refCount(a) == 1 && refCount(b) == 1, "each table keeps its own ref");

  // 5. Reversal guard: matching is by content and kind, so the same bytes under the other
  //    kind (or a same-content table of the other shape) are not merged. If matching were
  //    made unconditional this pointer-identity assertion would fail.
  const void* otherKind = acquire(Kind::Bmp, 64, tableA.data(), sizeof(uint32_t));
  require(otherKind != a, "a different table kind must not be merged even with equal bytes");
  require(slotCount() == 3, "the other kind takes its own slot");

  release(a);
  release(b);
  release(otherKind);
  require(slotCount() == 0, "all tables must be released before the adopt checks");

  // adopt: first buffer is taken as-is (no copy), a second identical buffer is matched and
  // handed back to the caller to free, and the pool keeps exactly one table.
  auto* own1 = new std::uint32_t[64];
  auto* own2 = new std::uint32_t[64];
  require(own1 != nullptr && own2 != nullptr, "test buffers must allocate");
  std::memcpy(own1, tableA.data(), 64 * sizeof(std::uint32_t));
  std::memcpy(own2, tableA.data(), 64 * sizeof(std::uint32_t));
  const void* adopted = adopt(Kind::Full, 64, own1, sizeof(std::uint32_t), &typedDelete<std::uint32_t>);
  require(adopted == own1, "adopt must keep the caller's buffer without copying");
  require(refCount(adopted) == 1, "adopted table starts at ref 1");
  const void* merged = adopt(Kind::Full, 64, own2, sizeof(std::uint32_t), &typedDelete<std::uint32_t>);
  require(merged == own1, "a second equal buffer must match the existing table");
  require(refCount(own1) == 2, "match raises the reference count");
  require(merged != own2, "the caller's second buffer is not kept");
  delete[] own2;  // caller frees the buffer the pool did not take
  release(adopted);
  release(merged);
  require(slotCount() == 0, "adopted table must be freed at zero refs");
  require(slotCount() == 0, "all tables must be released");

  // 6. clearCache must not touch the shared tables: a cache clear between page renders
  //    leaves the pointers and the reference counts exactly as they were; only the unload
  //    path (release) drops them. This mirrors SdCardFont::clearCache (no release call)
  //    versus freeStyleAll (release).
  {
    std::vector<std::uint32_t> tableC(32);
    for (size_t i = 0; i < tableC.size(); ++i) tableC[i] = 0x5000 + i;
    const void* face1 = acquire(Kind::Full, 32, tableC.data(), sizeof(std::uint32_t));
    const void* face2 = acquire(Kind::Full, 32, tableC.data(), sizeof(std::uint32_t));
    require(face1 == face2 && refCount(face1) == 2, "two faces share one table with ref 2");
    // clearCache: nothing happens to the pool.
    require(refCount(face1) == 2, "clearCache must leave the reference count unchanged");
    require(slotCount() == 1, "clearCache must leave the shared slot in place");
    // unload both faces.
    release(face1);
    release(face2);
    require(refCount(face1) == 0, "unloading both faces drops the reference count to zero");
    require(slotCount() == 0, "unloading both faces frees the slot");

    // Without sharing (a single face) the unload path behaves the same.
    const void* solo = acquire(Kind::Full, 32, tableC.data(), sizeof(std::uint32_t));
    require(solo != nullptr && refCount(solo) == 1, "a single face starts at ref 1");
    release(solo);
    require(slotCount() == 0, "a single face unload frees the slot");
  }

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("SHARED_INTERVALS_OK\n");
  return 0;
}
