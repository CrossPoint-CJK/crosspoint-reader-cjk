#!/usr/bin/env python3
"""OomSafeNet policy: relieve once, never inside a critical section, never double free."""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

SOURCE = r'''
#include <OomSafeNet.h>
#include <esp_heap_caps.h>

#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstdlib>

namespace {

std::size_t budget = 0;

struct Header {
  std::size_t size;
};

void* fakeAllocate(const std::size_t bytes) {
  const std::size_t total = bytes + sizeof(Header);
  if (total > budget) return nullptr;
  budget -= total;
  hostFreeHeap() = budget;
  auto* header = static_cast<Header*>(std::malloc(total));
  header->size = bytes;
  return header + 1;
}

void fakeFree(void* pointer) {
  if (pointer == nullptr) return;
  auto* header = static_cast<Header*>(pointer) - 1;
  budget += header->size + sizeof(Header);
  hostFreeHeap() = budget;
  std::free(header);
}

int glyphReclaims = 0;
void reclaimGlyphs() {
  ++glyphReclaims;
  budget += 2000;  // stand-in for the bytes a cache release hands back
  hostFreeHeap() = budget;
}

int scratchReclaims = 0;
void reclaimScratch() {
  ++scratchReclaims;
  budget += 500;
  hostFreeHeap() = budget;
}

int stalledReclaims = 0;
void reclaimNothing() {
  ++stalledReclaims;  // a source that frees nothing must stop the pass
}

}  // namespace

int main() {
  OomSafeNet::setAllocator({fakeAllocate, fakeFree});
  assert(OomSafeNet::addReclaimSource("glyphs", reclaimGlyphs));
  assert(OomSafeNet::addReclaimSource("scratch", reclaimScratch));
  assert(OomSafeNet::reclaimSourceCount() == 2);

  // 1. Failure -> tier2 reclaim -> retry succeeds.
  budget = 16;
  hostFreeHeap() = budget;
  glyphReclaims = 0;
  scratchReclaims = 0;
  void* memory = OomSafeNet::allocate(64);
  assert(memory != nullptr);
  assert(glyphReclaims == 1 && scratchReclaims == 1);
  fakeFree(memory);

  // 2. A deep critical section must not reclaim at all.
  budget = 8;
  hostFreeHeap() = budget;
  glyphReclaims = 0;
  {
    OomSafeNet::CriticalSection outer;
    OomSafeNet::CriticalSection inner;
    assert(OomSafeNet::criticalDepth() == 2);
    assert(OomSafeNet::allocate(4096) == nullptr);
    assert(glyphReclaims == 0);
  }
  assert(OomSafeNet::criticalDepth() == 0);

  // 2b. A source that frees nothing stops the pass: later sources never run.
  budget = 0;
  hostFreeHeap() = budget;
  hostFreeHeap() = 0;
  glyphReclaims = 0;
  scratchReclaims = 0;
  assert(OomSafeNet::addReclaimSource("stalled", reclaimNothing));
  // glyphs frees 2000 B (progress), scratch frees 500 B (< 512 B threshold) -> the
  // pass stops there, so the stalled source never runs.
  assert(OomSafeNet::reclaimAll() == 2);
  assert(glyphReclaims == 1);
  assert(scratchReclaims == 1);
  assert(stalledReclaims == 0);

  // 3. Tier2 is repeatable; the reservation is released exactly once.
  budget = 8192;
  hostFreeHeap() = budget;
  assert(OomSafeNet::reserve(4096));
  budget = 8;
  hostFreeHeap() = budget;
  glyphReclaims = 0;
  memory = OomSafeNet::allocate(64);          // tier2 frees enough on its own
  assert(memory != nullptr);
  assert(glyphReclaims == 1);
  fakeFree(memory);
  assert(OomSafeNet::hasReservation());       // untouched while tier2 suffices
  assert(OomSafeNet::tryRelieve());           // tier1 releases the reservation
  assert(!OomSafeNet::hasReservation());
  assert(OomSafeNet::tryRelieve());           // tier2 is repeatable, tier1 is not
  assert(!OomSafeNet::hasReservation());
  OomSafeNet::releaseReservation();           // releasing again is a no-op
  assert(!OomSafeNet::hasReservation());

  // 4. Relief that is too small: tier2 runs once, tier1 is spent, so the request
  //    fails and returns null for the caller to terminate.
  budget = 0;
  hostFreeHeap() = budget;
  glyphReclaims = 0;
  scratchReclaims = 0;
  assert(OomSafeNet::allocate(4096) == nullptr);
  assert(glyphReclaims == 1);                     // one pass, not a loop
  assert(!OomSafeNet::hasReservation());

  // 6. Rearm: after the reservation is spent it can be taken again at a page boundary,
  //    and rearming is refused inside a critical section.
  budget = 8192;
  hostFreeHeap() = budget;
  assert(OomSafeNet::reserve(2048));
  assert(OomSafeNet::tryRelieve());
  assert(!OomSafeNet::hasReservation());
  assert(OomSafeNet::rearmReservation());
  assert(OomSafeNet::hasReservation());
  assert(OomSafeNet::tryRelieve());
  {
    OomSafeNet::CriticalSection critical;
    assert(!OomSafeNet::rearmReservation());   // never allocate a reserve in a critical section
  }
  assert(OomSafeNet::rearmReservation());

  // 5. Healthy heap keeps working without touching any cache.
  budget = 4096;
  hostFreeHeap() = budget;
  glyphReclaims = 0;
  memory = OomSafeNet::allocate(64);
  assert(memory != nullptr);
  assert(glyphReclaims == 0);
  fakeFree(memory);

  return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    tmp_path = Path(tmp)
    source = tmp_path / "oom_safety_net_test.cpp"
    binary = tmp_path / "oom_safety_net_test"
    source.write_text(SOURCE)
    subprocess.run(
        [
            "c++",
            "-std=c++20",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Ilib/hal",
            "-Itest/support/host_stubs",
            str(source),
            str(ROOT / "lib/hal" / "OomSafeNet.cpp"),
            str(ROOT / "lib/hal" / "HeapInventory.cpp"),
            "-o",
            str(binary),
        ],
        cwd=ROOT,
        check=True,
    )
    subprocess.run([str(binary)], check=True)

HEADER = (ROOT / "lib" / "hal" / "OomSafeNet.h").read_text(encoding="utf-8")
for needle in ("Critical-section checklist", "HalStorage::openFileForRead", "RenderLock", "Section::loadPage"):
    if needle not in HEADER:
        raise SystemExit(f"OomSafeNet.h is missing the checklist entry: {needle}")
GLOBAL_NEW = (ROOT / "lib" / "hal" / "GlobalNew.cpp").read_text(encoding="utf-8")
for needle in ("void* operator new(std::size_t size) {", "OomSafeNet::allocate(size)"):
    if needle not in GLOBAL_NEW:
        raise SystemExit(f"GlobalNew.cpp is missing: {needle}")

print("OOM_SAFETY_NET_OK")
