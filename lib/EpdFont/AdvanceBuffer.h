#pragma once

#include <cstddef>

// Pick the largest advance-table scratch buffer that the current largest free block can
// hold. Taking a 16 KiB buffer on a drained heap only fails and pushes the layout into a
// many-small-allocation fallback that shreds the heap, so the size degrades in steps and
// is taken once per font load.
namespace AdvanceBuffer {

constexpr size_t kTier16kBytes = 16 * 1024;
constexpr size_t kTier8kBytes = 8 * 1024;
constexpr size_t kTier4kBytes = 4 * 1024;
constexpr size_t kElementBytes = sizeof(unsigned);

constexpr size_t bytesFor(const size_t largestFreeBlock) {
  return largestFreeBlock >= kTier16kBytes  ? kTier16kBytes
         : largestFreeBlock >= kTier8kBytes ? kTier8kBytes
         : largestFreeBlock >= kTier4kBytes ? kTier4kBytes
                                            : 0;
}

constexpr size_t codepointsFor(const size_t bytes) { return bytes / kElementBytes; }

}  // namespace AdvanceBuffer
