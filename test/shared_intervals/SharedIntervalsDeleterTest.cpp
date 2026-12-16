#include <cassert>
#include <cstdint>
#include <cstring>

#include "lib/EpdFont/SharedIntervals.h"

namespace {

struct BmpInterval16 {
  uint16_t first;
  uint16_t last;
  uint16_t offset;
};

int typedDeletes = 0;
void countingDelete(void* pointer) {
  ++typedDeletes;
  delete[] static_cast<BmpInterval16*>(pointer);
}

}  // namespace

int main() {
  // adopt stores the caller's buffer with its typed deleter; release must use it, not uint8_t[].
  constexpr uint32_t COUNT = 3;
  auto* owned = new BmpInterval16[COUNT]{{1, 2, 3}, {4, 5, 6}, {7, 8, 9}};
  const void* shared =
      SharedIntervals::adopt(SharedIntervals::Kind::Bmp, COUNT, owned, sizeof(BmpInterval16), &countingDelete);
  assert(shared == owned);
  assert(SharedIntervals::refCount(shared) == 1);
  assert(typedDeletes == 0);

  // A second face with equal content shares the slot and keeps the caller's buffer.
  auto* duplicate = new BmpInterval16[COUNT]{{1, 2, 3}, {4, 5, 6}, {7, 8, 9}};
  const void* sharedAgain =
      SharedIntervals::adopt(SharedIntervals::Kind::Bmp, COUNT, duplicate, sizeof(BmpInterval16), &countingDelete);
  assert(sharedAgain == shared);
  assert(SharedIntervals::refCount(shared) == 2);
  delete[] duplicate;  // the pool returned its copy, so the caller frees its own

  // Clearing the cache / unloading a face releases both references through the typed deleter.
  SharedIntervals::release(shared);
  assert(SharedIntervals::refCount(shared) == 1);  // the duplicate face still holds it
  SharedIntervals::release(shared);
  assert(typedDeletes == 1);
  assert(SharedIntervals::slotCount() == 0);
  assert(SharedIntervals::sharedBytes() == 0);

  // The slot is reusable by another face afterwards, and byte-allocated tables still free as bytes.
  auto* next = new BmpInterval16[COUNT]{{9, 9, 9}, {8, 8, 8}, {7, 7, 7}};
  const void* reused =
      SharedIntervals::adopt(SharedIntervals::Kind::Bmp, COUNT, next, sizeof(BmpInterval16), &countingDelete);
  assert(reused == next);
  SharedIntervals::release(reused);
  assert(typedDeletes == 2);
  assert(SharedIntervals::slotCount() == 0);

  uint8_t source[4] = {1, 2, 3, 4};
  const void* bytes = SharedIntervals::acquire(SharedIntervals::Kind::Full, 4, source, 1);
  assert(bytes != nullptr);
  SharedIntervals::release(bytes);
  assert(SharedIntervals::slotCount() == 0);
  return 0;
}
