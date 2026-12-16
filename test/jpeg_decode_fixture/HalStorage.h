#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

// POSIX-file HalFile so JPEGDEC's open/read/seek callbacks work on the host.
class HalFile {
 public:
  HalFile() = default;
  ~HalFile() { close(); }
  HalFile(const HalFile&) = delete;
  HalFile& operator=(const HalFile&) = delete;

  bool open(const char* path) {
    file_ = std::fopen(path, "rb");
    return file_ != nullptr;
  }
  bool openWrite(const char* path) {
    file_ = std::fopen(path, "wb");
    return file_ != nullptr;
  }
  bool isOpen() const { return file_ != nullptr; }
  int32_t read(void* dst, size_t len) { return file_ ? static_cast<int32_t>(std::fread(dst, 1, len, file_)) : 0; }
  size_t write(const void* src, size_t len) { return file_ ? std::fwrite(src, 1, len, file_) : 0; }
  bool seek(int32_t pos) { return file_ != nullptr && std::fseek(file_, pos, SEEK_SET) == 0; }
  int32_t size() const {
    if (file_ == nullptr) return 0;
    const long current = std::ftell(file_);
    std::fseek(file_, 0, SEEK_END);
    const long end = std::ftell(file_);
    std::fseek(file_, current, SEEK_SET);
    return static_cast<int32_t>(end);
  }
  void close() {
    if (file_ != nullptr) {
      std::fclose(file_);
      file_ = nullptr;
    }
  }

 private:
  std::FILE* file_ = nullptr;
};

class HalStorage {
 public:
  static HalStorage& getInstance() {
    static HalStorage instance;
    return instance;
  }

  bool openFileForRead(const char*, const std::string& path, HalFile& file) { return file.open(path.c_str()); }
  bool openFileForWrite(const char*, const std::string& path, HalFile& file) { return file.openWrite(path.c_str()); }
  bool remove(const char* path) { return std::remove(path) == 0; }
};

#define Storage HalStorage::getInstance()

inline unsigned long millis() { return 0; }
