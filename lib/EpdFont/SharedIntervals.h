#pragma once

#include <cstddef>
#include <cstdint>

// A CJK SD font's interval table is up to 48 KB (4000 intervals in the 12-byte form) and
// every loaded size of the same family used to keep its own copy. This pool matches tables
// by content and shares them with a reference count, so 8/10/12 pt of one family hold one
// table instead of three.
//
// The pool is a plain static array: it holds only pointers and counters and never
// allocates in its own right, so it stays valid regardless of static destruction order.
namespace SharedIntervals {

enum class Kind : uint8_t { Full = 0, Bmp = 1 };

constexpr uint32_t kMaxSlots = 16;

// Returns a shared table whose bytes equal src[0..count*entryBytes). On a miss it copies
// the source into a new allocation. Returns nullptr when a new slot is needed but the heap
// cannot supply it; never throws.
const void* acquire(Kind kind, uint32_t count, const void* src, std::size_t entryBytes);

// Takes ownership of an already-filled buffer: if an equal table is already shared it is
// returned instead and `owned` stays with the caller (who must free it); otherwise `owned`
// is stored in a slot and returned. Never copies when no match exists, so a large table is
// not momentarily duplicated.
// `owned` was allocated as an array of `entryBytes`-sized entries; `deleter` is how the pool
// must free it again (it cannot assume uint8_t[]). Pass typedDelete<T>() for a typed array.
const void* adopt(Kind kind, uint32_t count, void* owned, std::size_t entryBytes, void (*deleter)(void*) = nullptr);

template <typename T>
void typedDelete(void* pointer) {
  delete[] static_cast<T*>(pointer);
}

// Drops one reference; the last user frees the bytes and clears the slot.
void release(const void* table);

// Diagnostics for tests and the heap ledger.
uint32_t refCount(const void* table);
uint32_t slotCount();
std::size_t sharedBytes();

}  // namespace SharedIntervals
