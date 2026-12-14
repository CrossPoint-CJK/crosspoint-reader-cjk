#pragma once

#include <cstddef>

// Boot-milestone heap trace: one [HEAP] line per landmark so a device log shows where
// the fixed footprint is taken. Measurement only - nothing here changes allocation.
namespace HeapTrace {

void mark(const char* label);

// When free memory drops below the threshold, dump one coarse summary. Public ESP-IDF
// exposes aggregate block counts rather than a per-block walk, so this reports what the
// heap info API actually provides.
void summaryIfLow();

}  // namespace HeapTrace
