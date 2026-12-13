#pragma once

#include <cstdint>

#define PROGMEM

inline int byteReads = 0;
inline int wordReads = 0;

inline uint8_t pgm_read_byte(const uint8_t* address) {
  ++byteReads;
  return *address;
}

inline uint16_t pgm_read_word(const uint16_t* address) {
  ++wordReads;
  return *address;
}
