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

// Per-page peak trace: stage() logs the current heap under a stage name and folds the
// running low-water mark; noteRequest() (called from the global allocator) keeps the
// largest single request seen in this page. endPage() emits the one summary line.
void resetPage(unsigned page);
void stage(const char* name);
void noteRequest(size_t bytes);
void endPage();

}  // namespace HeapTrace
