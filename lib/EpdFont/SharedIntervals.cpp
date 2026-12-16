#include "SharedIntervals.h"

#include <cstring>
#include <new>

namespace SharedIntervals {
namespace {

struct Slot {
  uint8_t* bytes = nullptr;
  void (*deleter)(void*) = nullptr;
  uint32_t count = 0;
  uint32_t ref = 0;
  uint8_t kind = 0;
  uint8_t entryBytes = 0;
};

Slot slots[kMaxSlots];

Slot* findMatching(const Kind kind, const uint32_t count, const std::size_t entryBytes, const void* src) {
  for (Slot& slot : slots) {
    if (slot.bytes == nullptr || slot.kind != static_cast<uint8_t>(kind) || slot.count != count ||
        slot.entryBytes != entryBytes) {
      continue;
    }
    if (std::memcmp(slot.bytes, src, count * entryBytes) == 0) return &slot;
  }
  return nullptr;
}

Slot* findFree() {
  for (Slot& slot : slots) {
    if (slot.bytes == nullptr) return &slot;
  }
  return nullptr;
}

Slot* findPointer(const void* table) {
  for (Slot& slot : slots) {
    if (slot.bytes == static_cast<const uint8_t*>(table)) return &slot;
  }
  return nullptr;
}

}  // namespace

const void* acquire(const Kind kind, const uint32_t count, const void* src, const std::size_t entryBytes) {
  if (src == nullptr || count == 0 || entryBytes == 0) return nullptr;
  if (Slot* existing = findMatching(kind, count, entryBytes, src)) {
    ++existing->ref;
    return existing->bytes;
  }
  Slot* slot = findFree();
  if (slot == nullptr) return nullptr;
  auto* bytes = new (std::nothrow) uint8_t[count * entryBytes];
  if (bytes == nullptr) return nullptr;
  std::memcpy(bytes, src, count * entryBytes);
  slot->bytes = bytes;
  slot->deleter = [](void* p) { delete[] static_cast<uint8_t*>(p); };
  slot->count = count;
  slot->ref = 1;
  slot->kind = static_cast<uint8_t>(kind);
  slot->entryBytes = static_cast<uint8_t>(entryBytes);
  return bytes;
}

const void* adopt(const Kind kind, const uint32_t count, void* owned, const std::size_t entryBytes,
                  void (*deleter)(void*)) {
  if (owned == nullptr || count == 0 || entryBytes == 0) return nullptr;
  if (Slot* existing = findMatching(kind, count, entryBytes, owned)) {
    ++existing->ref;
    return existing->bytes;  // caller still owns `owned` and frees it
  }
  Slot* slot = findFree();
  if (slot == nullptr) return nullptr;  // caller keeps `owned`
  slot->bytes = static_cast<uint8_t*>(owned);
  slot->deleter = deleter != nullptr ? deleter : [](void* p) { delete[] static_cast<uint8_t*>(p); };
  slot->count = count;
  slot->ref = 1;
  slot->kind = static_cast<uint8_t>(kind);
  slot->entryBytes = static_cast<uint8_t>(entryBytes);
  return slot->bytes;
}

void release(const void* table) {
  if (table == nullptr) return;
  Slot* slot = findPointer(table);
  if (slot == nullptr || slot->ref == 0) return;
  if (--slot->ref == 0) {
    if (slot->deleter != nullptr) slot->deleter(slot->bytes);
    slot->bytes = nullptr;
    slot->deleter = nullptr;
    slot->count = 0;
    slot->kind = 0;
    slot->entryBytes = 0;
  }
}

uint32_t refCount(const void* table) {
  const Slot* slot = findPointer(table);
  return slot != nullptr ? slot->ref : 0;
}

uint32_t slotCount() {
  uint32_t used = 0;
  for (const Slot& slot : slots) {
    if (slot.bytes != nullptr) ++used;
  }
  return used;
}

std::size_t sharedBytes() {
  std::size_t total = 0;
  for (const Slot& slot : slots) {
    if (slot.bytes != nullptr) total += static_cast<std::size_t>(slot.count) * slot.entryBytes;
  }
  return total;
}

}  // namespace SharedIntervals
