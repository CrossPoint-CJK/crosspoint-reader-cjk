#include "OomSafeNet.h"

#include <Logging.h>
#include <esp_heap_caps.h>

#include <cstdlib>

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

constexpr unsigned kMaxReports = 3;
unsigned reports = 0;

void reportOnce([[maybe_unused]] const char* what, [[maybe_unused]] const std::size_t bytes) {
  if (reports >= kMaxReports) return;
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

std::size_t reclaimAll() {
  if (reclaiming || sourceCount == 0) return 0;
  reclaiming = true;
  std::size_t executed = 0;
  for (std::size_t i = 0; i < sourceCount; ++i) {
    if (sources[i].callback == nullptr) continue;
    [[maybe_unused]] const std::size_t sourceBefore = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    sources[i].callback();
    ++executed;
    [[maybe_unused]] const std::size_t sourceAfter = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    LOG_ERR("OOM", "reclaim tier2 path=%s free=%u/%u max=%u", sources[i].name, static_cast<unsigned>(sourceBefore),
            static_cast<unsigned>(sourceAfter),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
  }
  reclaiming = false;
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

bool tryRelieve() {
  bool relieved = releaseTier1();
  // Tier 2: cache reclaim mutates shared state, so it may only run outside a
  // critical section and never recursively.
  if (!relieved && depth == 0 && reclaimAll() > 0) relieved = true;
  return relieved;
}

void* allocate(const std::size_t bytes) {
  if (void* memory = allocator.allocate(bytes)) return memory;
  reportOnce("allocation failed", bytes);
  // Tier2 first (repeatable), then the one-shot reservation, retrying after each.
  if (depth == 0 && reclaimAll() > 0) {
    if (void* memory = allocator.allocate(bytes)) return memory;
  }
  if (releaseTier1()) {
    if (void* memory = allocator.allocate(bytes)) return memory;
  }
  return nullptr;
}

}  // namespace OomSafeNet
