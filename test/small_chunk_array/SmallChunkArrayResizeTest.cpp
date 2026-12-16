#include <cassert>
#include <cstdint>

#include "lib/EpdFont/SmallChunkArray.h"

int main() {
  SmallChunkArray<uint16_t, 512> array;
  assert(array.resize(1));
  array[0] = 42;
  assert(array.size() == 1);

  // resize(0) must actually shrink: the previous implementation returned true and left size_ at 1,
  // so callers that "reset" by resizing to zero kept reading stale elements.
  assert(array.resize(0));
  assert(array.size() == 0);
  assert(array.empty());

  // Blocks stay for reuse (clear() semantics): growing again does not need a new allocation.
  assert(array.resize(1));
  assert(array.size() == 1);  // the retained block is reused, not reallocated

  // Growing past the first block still works, and shrinking from there also reports empty.
  assert(array.resize(600));
  assert(array.size() == 600);
  assert(array.resize(0));
  assert(array.size() == 0);
  return 0;
}
