#pragma once

// Counts log lines so host tests can assert that a warning fires exactly once.
inline int& cjkScanLogLines() {
  static int lines = 0;
  return lines;
}

#define LOG_ERR(tag, ...) (void)++cjkScanLogLines()
#define LOG_INF(tag, ...) (void)0
#define LOG_DBG(tag, ...) (void)0
