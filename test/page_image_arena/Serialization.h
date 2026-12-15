#pragma once

#include <cstdint>
#include <string>

// Minimal serialization helpers over the in-memory HalFile in this test directory.
namespace serialization {

template <typename File, typename T>
inline bool writePod(File& file, const T& value) {
  return file.write(&value, sizeof(T)) == sizeof(T);
}

template <typename File, typename T>
inline bool readPod(File& file, T& value) {
  return file.read(&value, sizeof(T)) == sizeof(T);
}

template <typename File>
inline bool writeString(File& file, const std::string& value) {
  const uint16_t length = static_cast<uint16_t>(value.size());
  if (!writePod(file, length)) return false;
  return file.write(value.data(), length) == length;
}

template <typename File>
inline bool readString(File& file, std::string& value) {
  uint16_t length = 0;
  if (!readPod(file, length)) return false;
  value.assign(length, '\0');
  if (length == 0) return true;
  return file.read(&value[0], length) == length;
}

}  // namespace serialization
