#pragma once

#include <cstdarg>
#include <cstdio>
#include <string>

// Captures formatted log lines so host tests can assert on their content.
inline std::string& cjkScanLog() {
  static std::string text;
  return text;
}

inline int& cjkScanLogLines() {
  static int lines = 0;
  return lines;
}

inline void cjkScanLogf(const char* format, ...) {
  char line[192];
  va_list args;
  va_start(args, format);
  vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  cjkScanLog() += line;
  cjkScanLog() += '\n';
  ++cjkScanLogLines();
}

#define LOG_ERR(tag, ...) cjkScanLogf(__VA_ARGS__)
#define LOG_INF(tag, ...) (void)0
#define LOG_DBG(tag, ...) (void)0
