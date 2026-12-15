// Host test for the Home cover pipeline heap admission: the decision must be made before
// the decoder/cover-buffer work, exact fits are allowed, and one byte short is refused.
#include <cstddef>
#include <cstdio>

#include "Epub/CoverPipelineHeap.h"

namespace {
int failures = 0;

void require(const bool condition, const char* message) {
  if (condition) return;
  std::printf("FAIL: %s\n", message);
  ++failures;
}
}  // namespace

int main() {
  // Decoder headroom: the on-device case was 13,952 free against 53,248 needed.
  require(!cover_pipeline::heapAllowsDecode(13952, 53248), "a starved heap must not attempt the decode");
  require(cover_pipeline::heapAllowsDecode(53248, 53248), "an exact fit must be allowed");
  require(!cover_pipeline::heapAllowsDecode(53247, 53248), "one byte short must be refused");
  require(cover_pipeline::heapAllowsDecode(65536, 53248), "a comfortable heap must be allowed");
  require(!cover_pipeline::heapAllowsDecode(0, 1), "an empty heap must be refused");

  // Cover snapshot: 18,240 bytes in the logged failure, and it needs one contiguous block.
  require(!cover_pipeline::heapAllowsCoverBuffer(2036, 18240), "a fragmented heap must skip the snapshot");
  require(cover_pipeline::heapAllowsCoverBuffer(18240, 18240), "an exact block must be allowed");
  require(!cover_pipeline::heapAllowsCoverBuffer(18239, 18240), "one byte short must be refused");
  require(cover_pipeline::heapAllowsCoverBuffer(32768, 18240), "a large free block must be allowed");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("COVER_PIPELINE_HEAP_OK\n");
  return 0;
}
