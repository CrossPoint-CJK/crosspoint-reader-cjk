#pragma once

#include <cstddef>

// Last-resort heap safety net for a firmware built with -fno-exceptions, where a
// failed allocation calls std::terminate and aborts the device.
//
// This module is NOT wired into the firmware yet: overriding the global operator new
// requires marking every section that must not reclaim memory first, because the
// reclaim callback mutates shared state. Callers today: none.
//
// Critical-section checklist (each point must wrap its work in enterCritical() /
// exitCritical() before the global operator new may call tryRelieve()):
//   1. HalStorage::openFileForRead / openFileForWrite and every HalFile lifetime
//      holder - reclaiming during an open handle can drop memory the handle relies on.
//   2. GfxRenderer display refresh, SPI transactions, and RenderLock construction /
//      destruction - the bus must stay owned for the whole transaction.
//   3. Section::loadPage / loadPageDuringBuild file-read sections.
//   4. SdCardFont::prewarm and any other font read that keeps a decoded buffer alive.
//   5. Any std::function callback invocation that reaches the reader/activity layer.
// Verification per point: mark it, then run the 24-page dense-CJK section on device
// with an artificial reservation release and confirm no hang, no garbled page, and a
// single [OOM] log line per release.
//
// Wiring checklist (three parts, all required before the global operator new may use
// this module):
//   A. Reservation + single release: reserve(bytes) at boot right after the board
//      rails come up, before any activity allocates; released at most once.
//   B. Tier registration: setReclaimCallback(<rebuildable cache release>) for glyph
//      caches / overflow ring / HTML scratch, in an order that matches the cache
//      contracts in docs/fork-features.md.
//   C. Critical-section markers (checklist above): without them the depth is always
//      zero and the callback would run inside SD transactions.
//
// Two relief tiers, cheapest and safest first:
//   1. a small arena reserved at boot and released exactly once;
//   2. a caller-registered reclaim callback (rebuildable caches), only when the
//      critical-section depth is zero, never recursively, and only once.
namespace OomSafeNet {

using AllocFn = void* (*)(std::size_t);
using FreeFn = void (*)(void*);
using ReclaimCallback = void (*)();

// Up to this many tier2 sources; each is called at most once per reclaim pass.
constexpr std::size_t kMaxReclaimSources = 4;

struct Allocator {
  AllocFn allocate;
  FreeFn free;
};

// Defaults to std::malloc / std::free; tests inject a controllable allocator.
void setAllocator(const Allocator& allocator);

bool reserve(std::size_t bytes);
void releaseReservation();
bool hasReservation();

// Re-takes the reservation after it was spent, so the next page has the same last-resort
// headroom. Callers: page-boundary points that are known to be rebuildable (layout end).
bool rearmReservation();
std::size_t reservationSize();

// Tier2: rebuildable caches, called repeatedly across the firmware lifetime (each
// pass calls every source once). Never framebuffer, never an object under
// deserialization, never anything reachable while a lock is held.
bool addReclaimSource(const char* name, ReclaimCallback callback);
std::size_t reclaimSourceCount();
// Runs sources until one reclaims less than `minProgressBytes`. Returns how many ran.
std::size_t reclaimAll(std::size_t minProgressBytes = 512);

void enterCritical();
void exitCritical();
unsigned criticalDepth();

// Releases the reservation (once) and runs the reclaim pass when the depth is zero.
// Returns true when something was freed, i.e. an allocation retry is worthwhile.
bool tryRelieve();

// Counters for the per-page summary line.
std::size_t eventCount();
std::size_t recoveredBytes();
// Emits one `[OOM] events=N recovered=M` line when anything happened; no-op otherwise.
void reportSummary();

// One allocation attempt plus one relief and a retry. Returns nullptr when the
// request still cannot be satisfied; the caller decides whether to terminate.
void* allocate(std::size_t bytes);

// RAII critical-section marker for the checklist above.
class CriticalSection {
 public:
  CriticalSection() { enterCritical(); }
  ~CriticalSection() { exitCritical(); }
  CriticalSection(const CriticalSection&) = delete;
  CriticalSection& operator=(const CriticalSection&) = delete;
};

}  // namespace OomSafeNet
