#include <HeapTrace.h>
#include <OomSafeNet.h>

#include <cstdlib>
#include <exception>
#include <new>

// The firmware is built with -fno-exceptions, so the default throwing operator new
// aborts on exhaustion. Route every request through the safety net, which reclaims
// rebuildable caches (tier2) and then the boot reservation (tier1) before giving up.
void* operator new(std::size_t size) {
  HeapTrace::noteRequest(size);
  if (void* memory = OomSafeNet::allocate(size)) return memory;
  std::terminate();
}

void* operator new[](std::size_t size) { return ::operator new(size); }

void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return OomSafeNet::allocate(size); }

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return OomSafeNet::allocate(size); }

void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete(void* pointer, const std::nothrow_t&) noexcept { std::free(pointer); }
void operator delete[](void* pointer, const std::nothrow_t&) noexcept { std::free(pointer); }
