#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "lib/EpdFont/SdCardFontRegistry.h"

namespace {

// Resident bytes of one installed family file, as the registry keeps it: the entry itself plus
// the heap copy of its filename.
size_t residentFileBytes(const SdCardFontFileInfo& file) {
  return sizeof(SdCardFontFileInfo) + (file.name ? std::strlen(file.name.get()) + 1 : 0);
}

// What the pre-change layout cost for the same file: a std::string holding the full path, whose
// small-string buffer is too small for "/.fonts/<Family>/<Family>_<size>.cpfont".
size_t oldResidentFileBytes(const char* root, const char* family, const uint8_t size) {
  const std::string path = std::string(root) + "/" + family + "/" + family + "_" + std::to_string(size) + ".cpfont";
  return sizeof(std::string) + (path.size() + 1 > 15 ? path.size() + 1 : 0);
}

}  // namespace

int main() {
  // Each installed size is resident from boot: keep the entry to name pointer + two bytes.
  static_assert(sizeof(SdCardFontFileInfo) <= 16, "SdCardFontFileInfo grew past a pointer pair");

  constexpr int FAMILIES = 68;
  constexpr int SIZES = 5;  // 8/10/12 UI + two reader sizes: 340 files for 68 families
  const uint8_t sizes[SIZES] = {8, 10, 12, 14, 16};

  std::vector<SdCardFontFamilyInfo> families;
  families.reserve(FAMILIES);
  size_t newBytes = 0;
  size_t oldBytes = 0;
  for (int f = 0; f < FAMILIES; ++f) {
    const std::string name = "Family" + std::to_string(f);
    SdCardFontFamilyInfo family;
    family.name = name;
    family.root = SdCardFontRegistry::FONTS_DIR_HIDDEN;
    family.files.reserve(SIZES);
    for (int s = 0; s < SIZES; ++s) {
      const std::string fileName = name + "_" + std::to_string(sizes[s]) + ".cpfont";
      SdCardFontFileInfo file;
      file.name.reset(new char[fileName.size() + 1]);
      std::memcpy(file.name.get(), fileName.c_str(), fileName.size() + 1);
      file.pointSize = sizes[s];
      file.style = 0;
      newBytes += residentFileBytes(file);
      oldBytes += oldResidentFileBytes(SdCardFontRegistry::FONTS_DIR_HIDDEN, name.c_str(), sizes[s]);
      family.files.push_back(std::move(file));
    }
    newBytes += sizeof(SdCardFontFamilyInfo) + family.name.capacity() + 1;
    families.push_back(std::move(family));
  }

  // Rebuild the path for a sample family and check it matches the on-disk layout.
  char path[SdCardFontFamilyInfo::PATH_BUFFER_SIZE];
  const auto& sample = families[3];
  assert(sample.filePath(sample.files[2], path, sizeof(path)));
  assert(std::string(path) == "/.fonts/Family3/Family3_12.cpfont");

  // A path longer than the buffer is reported, never silently truncated.
  char tiny[16];
  assert(!sample.filePath(sample.files[0], tiny, sizeof(tiny)));

  // A preview entry carries its full path and stays usable through the same accessor.
  SdCardFontFamilyInfo preview;
  preview.loose = true;
  SdCardFontFileInfo previewFile;
  const char* previewPath = "/.fonts/Preview/Preview_16.cpfont";
  previewFile.name.reset(new char[std::strlen(previewPath) + 1]);
  std::memcpy(previewFile.name.get(), previewPath, std::strlen(previewPath) + 1);
  assert(preview.filePath(previewFile, path, sizeof(path)));
  assert(std::string(path) == previewPath);

  std::printf("68 families x %d files: new=%zu B old=%zu B saved=%zu B\n", SIZES, newBytes, oldBytes,
              oldBytes > newBytes ? oldBytes - newBytes : 0);
  std::fflush(stdout);
  // The pre-change layout stored a full path per file; the registry now stores the filename only.
  assert(oldBytes > newBytes);
  assert(oldBytes - newBytes >= 4 * 1024);
  assert(newBytes < 18 * 1024);
  return 0;
}
