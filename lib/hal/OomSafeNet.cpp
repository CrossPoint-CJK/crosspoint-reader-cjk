#include "OomSafeNet.h"

#include <Logging.h>
#include <esp_heap_caps.h>

#include <cstdlib>

#include "HeapInventory.h"

namespace OomSafeNet {
namespace {

Allocator allocator{std::malloc, std::free};

void* reservation = nullptr;
std::size_t reservationBytes = 0;
bool reservationSpent = false;
struct ReclaimSource {
  const char* name;
  ReclaimCallback callback;
};
ReclaimSource sources[kMaxReclaimSources] = {};
std::size_t sourceCount = 0;
bool reclaiming = false;
unsigned depth = 0;

unsigned reports = 0;
std::size_t events_ = 0;
std::size_t recoveredBytes_ = 0;
bool reserveUsedLogged_ = false;

void reportOnce([[maybe_unused]] const char* what, [[maybe_unused]] const std::size_t bytes) {
  ++reports;
  LOG_ERR("OOM", "%s: request=%u maxAlloc=%u free=%u depth=%u", what, static_cast<unsigned>(bytes),
          static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)),
          static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)), depth);
}

}  // namespace

void setAllocator(const Allocator& injected) {
  if (injected.allocate == nullptr || injected.free == nullptr) return;
  allocator = injected;
}

bool reserve(const std::size_t bytes) {
  if (reservation != nullptr) return true;
  reservation = allocator.allocate(bytes);
  if (reservation == nullptr) {
    reportOnce("reserve failed", bytes);
    return false;
  }
  reservationBytes = bytes;
  reservationSpent = false;
  return true;
}

void releaseReservation() {
  if (reservation == nullptr) return;
  allocator.free(reservation);
  reservation = nullptr;
  reservationBytes = 0;
}

bool hasReservation() { return reservation != nullptr && !reservationSpent; }

bool addReclaimSource(const char* name, const ReclaimCallback callback) {
  if (callback == nullptr || sourceCount == kMaxReclaimSources) return false;
  sources[sourceCount++] = {name, callback};
  return true;
}

std::size_t reclaimSourceCount() { return sourceCount; }

std::size_t reclaimAll(const std::size_t minProgressBytes) {
  if (reclaiming || sourceCount == 0) return 0;
  reclaiming = true;
  std::size_t executed = 0;
  std::size_t freedTotal = 0;
  for (std::size_t i = 0; i < sourceCount; ++i) {
    if (sources[i].callback == nullptr) continue;
    [[maybe_unused]] const std::size_t sourceBefore = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    sources[i].callback();
    ++executed;
    [[maybe_unused]] const std::size_t sourceAfter = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    const std::size_t freed = sourceAfter > sourceBefore ? sourceAfter - sourceBefore : 0;
    freedTotal += freed;
    LOG_ERR("OOM", "reclaim tier2 path=%s freed=%u free=%u max=%u", sources[i].name, static_cast<unsigned>(freed),
            static_cast<unsigned>(sourceAfter),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
    // No progress: further sources cannot help this allocation, stop the pass.
    if (freed < minProgressBytes) break;
  }
  reclaiming = false;
  recoveredBytes_ += freedTotal;
  return executed;
}

void enterCritical() { ++depth; }

void exitCritical() {
  if (depth > 0) --depth;
}

unsigned criticalDepth() { return depth; }

namespace {

// Tier 1: the boot reservation is inert memory; releasing it is safe anywhere.
bool releaseTier1() {
  if (reservation == nullptr || reservationSpent) return false;
  allocator.free(reservation);
  reservation = nullptr;
  reservationSpent = true;
  return true;
}

}  // namespace

bool rearmReservation() {
  if (reservation != nullptr) return true;  // still held
  if (!reservationSpent) return false;      // never reserved: nothing to rearm
  if (depth != 0) return false;             // never allocate a reserve inside a critical section
  reservation = allocator.allocate(reservationBytes);
  if (reservation == nullptr) return false;
  reservationSpent = false;
  reserveUsedLogged_ = false;
  return true;
}

std::size_t reservationSize() { return reservationBytes; }

bool tryRelieve() {
  bool relieved = releaseTier1();
  // Tier 2: cache reclaim mutates shared state, so it may only run outside a
  // critical section and never recursively.
  if (!relieved && depth == 0 && reclaimAll() > 0) relieved = true;
  return relieved;
}

std::size_t eventCount() { return events_; }

std::size_t recoveredBytes() { return recoveredBytes_; }

void reportSummary() {
  if (events_ == 0) return;
  LOG_ERR("OOM", "events=%u recovered=%u", static_cast<unsigned>(events_), static_cast<unsigned>(recoveredBytes_));
  events_ = 0;
  recoveredBytes_ = 0;
}

void* allocate(const std::size_t bytes) {
  if (void* memory = allocator.allocate(bytes)) return memory;
  ++events_;
  reportOnce("allocation failed", bytes);
  HeapInventory::logIfLowHeap(heap_caps_get_free_size(MALLOC_CAP_8BIT),
                              heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  // Tier2 is repeatable but must not spin: stop as soon as a source makes no progress.
  const std::size_t before = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  if (depth == 0) reclaimAll();
  if (heap_caps_get_free_size(MALLOC_CAP_8BIT) > before) {
    if (void* memory = allocator.allocate(bytes)) return memory;
  }
  // Tier1 is the one-shot boot reservation; only worth trying if tier2 made progress
  // or there are no reclaimable sources at all.
  if (releaseTier1()) {
    // One line per page: the reserve is a page-level escape hatch, not a per-request one.
    if (!reserveUsedLogged_) {
      reserveUsedLogged_ = true;
      LOG_ERR("OOM", "reserve used size=%u free=%u maxAlloc=%u site=operator-new",
              static_cast<unsigned>(reservationBytes), static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
              static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
    }
    if (void* memory = allocator.allocate(bytes)) return memory;
  }
  return nullptr;
}

}  // namespace OomSafeNet
