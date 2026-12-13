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
ReclaimCallback reclaimCallback = nullptr;
bool reclaimSpent = false;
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

void setReclaimCallback(const ReclaimCallback callback) {
  reclaimCallback = callback;
  reclaimSpent = false;
}

bool hasReclaimCallback() { return reclaimCallback != nullptr && !reclaimSpent; }

void enterCritical() { ++depth; }

void exitCritical() {
  if (depth > 0) --depth;
}

unsigned criticalDepth() { return depth; }

bool tryRelieve() {
  bool relieved = false;
  // Tier 1: the boot reservation is inert memory; releasing it is safe anywhere.
  if (reservation != nullptr && !reservationSpent) {
    allocator.free(reservation);
    reservation = nullptr;
    reservationSpent = true;
    relieved = true;
  }
  // Tier 2: cache reclaim mutates shared state, so it may only run outside a
  // critical section and never recursively.
  if (!relieved && reclaimCallback != nullptr && !reclaimSpent && depth == 0 && !reclaiming) {
    reclaiming = true;
    reclaimSpent = true;
    reclaimCallback();
    reclaiming = false;
    relieved = true;
  }
  return relieved;
}

void* allocate(const std::size_t bytes) {
  if (void* memory = allocator.allocate(bytes)) return memory;
  reportOnce("allocation failed", bytes);
  if (!tryRelieve()) return nullptr;
  return allocator.allocate(bytes);
}

}  // namespace OomSafeNet
