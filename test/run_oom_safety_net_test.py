#!/usr/bin/env python3
"""OomSafeNet policy: relieve once, never inside a critical section, never double free."""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

SOURCE = r'''
#include <OomSafeNet.h>

#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstdlib>

namespace {

std::size_t budget = 0;
int reserveFrees = 0;

struct Header {
  std::size_t size;
};

void* fakeAllocate(const std::size_t bytes) {
  const std::size_t total = bytes + sizeof(Header);
  if (total > budget) return nullptr;
  budget -= total;
  auto* header = static_cast<Header*>(std::malloc(total));
  header->size = bytes;
  return header + 1;
}

void fakeFree(void* pointer) {
  if (pointer == nullptr) return;
  auto* header = static_cast<Header*>(pointer) - 1;
  budget += header->size + sizeof(Header);
  std::free(header);
}

int reclaimCalls = 0;
void onReclaim() {
  ++reclaimCalls;
  reserveFrees += 1000;  // stand-in for cache bytes handed back
  budget += 1000;
  ++reserveFrees;  // count as a free for the double-free assertion below
}

}  // namespace

int main() {
  OomSafeNet::setAllocator({fakeAllocate, fakeFree});

  // 1. Failure -> relief -> retry succeeds.
  budget = 200;
  assert(OomSafeNet::reserve(120));
  budget = 32;                                        // heap drained since boot
  assert(fakeAllocate(64) == nullptr);                // sanity: it would fail
  reserveFrees = 0;
  void* memory = OomSafeNet::allocate(64);            // fails, frees the 120 B arena, retries
  assert(memory != nullptr);
  assert(!OomSafeNet::hasReservation());
  fakeFree(memory);

  // 2. A deep critical section must not run the reclaim callback.
  budget = 4096;
  OomSafeNet::setReclaimCallback(onReclaim);
  OomSafeNet::enterCritical();
  OomSafeNet::enterCritical();
  assert(OomSafeNet::criticalDepth() == 2);
  assert(!OomSafeNet::tryRelieve());                  // no reservation, callback blocked
  assert(reclaimCalls == 0);
  OomSafeNet::exitCritical();
  OomSafeNet::exitCritical();
  assert(OomSafeNet::criticalDepth() == 0);
  OomSafeNet::exitCritical();                         // unbalanced exit must not underflow
  assert(OomSafeNet::criticalDepth() == 0);
  assert(OomSafeNet::tryRelieve());
  assert(reclaimCalls == 1);

  // 3. Double-free protection: neither tier fires twice.
  assert(!OomSafeNet::hasReclaimCallback());
  assert(!OomSafeNet::tryRelieve());
  assert(reclaimCalls == 1);
  assert(OomSafeNet::reserve(256));
  assert(OomSafeNet::tryRelieve());
  assert(!OomSafeNet::hasReservation());
  assert(!OomSafeNet::tryRelieve());                  // reservation already spent
  OomSafeNet::releaseReservation();                   // releasing again is a no-op
  assert(!OomSafeNet::hasReservation());

  // 4. Second failure: both tiers spent, allocate returns null so the caller aborts.
  budget = 8;
  assert(OomSafeNet::allocate(4096) == nullptr);
  assert(OomSafeNet::allocate(4096) == nullptr);

  // Healthy path keeps working.
  budget = 4096;
  void* healthy = OomSafeNet::allocate(64);
  assert(healthy != nullptr);
  fakeFree(healthy);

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
if (ROOT / "lib" / "hal" / "GlobalNew.cpp").exists():
    raise SystemExit("GlobalNew.cpp must not exist while the module is unwired")

print("OOM_SAFETY_NET_OK")
