#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

// One installed .cpfont per size is resident from boot, so the entry keeps only the
// filename (a pointer plus two bytes) and the full path is rebuilt on demand.
struct SdCardFontFileInfo {
  std::unique_ptr<char[]> name;  // file name inside the family directory, e.g. "NotoSansCJK_14.cpfont"
  uint8_t pointSize;             // parsed from filename: 14
  uint8_t style;                 // always 0 in v4 (all 4 styles bundled in one file)
};

struct SdCardFontFamilyInfo {
  // Reader size slots are persisted as 0..3. Keep this mapping centralized so
  // registry resolution, settings labels, and catalog tooling cannot drift.
  inline static constexpr std::array<uint8_t, 3> UI_POINT_SIZES = {8, 10, 12};
  inline static constexpr std::array<uint8_t, 4> READER_POINT_SIZES = {14, 16, 18, 22};
  inline static constexpr std::array<uint8_t, 4> LEGACY_READER_POINT_SIZES = {12, 14, 16, 18};

  static constexpr size_t PATH_BUFFER_SIZE = 160;

  std::string name;            // directory name, e.g. "NotoSansCJK"
  const char* root = nullptr;  // "/.fonts" or "/fonts" (static storage, not owned)
  std::vector<SdCardFontFileInfo> files;
  bool loose = false;  // preview entries: file.name already holds the full path

  // Rebuild the on-disk path for `file` into `out`; false when it does not fit.
  bool filePath(const SdCardFontFileInfo& file, char* out, const size_t outSize) const {
    if (!file.name) return false;
    int n;
    if (loose) {
      n = snprintf(out, outSize, "%s", file.name.get());
    } else if (root) {
      n = snprintf(out, outSize, "%s/%s/%s", root, name.c_str(), file.name.get());
    } else {
      return false;
    }
    return n > 0 && static_cast<size_t>(n) < outSize;
  }

  const SdCardFontFileInfo* findFile(uint8_t size, uint8_t style = 0) const;
  const SdCardFontFileInfo* findClosestReaderSize(uint8_t fontSizeEnum, uint8_t style = 0) const;
  bool hasSize(uint8_t size) const;
  std::vector<uint8_t> availableSizes() const;
};

class SdCardFontRegistry {
 public:
  static constexpr int MAX_SD_FAMILIES = 128;
  // Two top-level roots are scanned at discovery time. Hidden is preferred
  // when creating new installs; both are read from if present.
  static constexpr const char* FONTS_DIR_HIDDEN = "/.fonts";
  static constexpr const char* FONTS_DIR_VISIBLE = "/fonts";

  // Returns the existing root for `familyName` (the one that contains
  // /<root>/<familyName>/), or nullptr if the family is not installed in
  // either root. Used by writers to keep re-installs in their existing dir.
  static const char* findFamilyRoot(const char* familyName);

  // Returns the root path that should be used when creating a brand-new
  // family on disk (no prior install): the existing root if exactly one of
  // the two roots exists, otherwise the hidden root.
  static const char* defaultWriteRoot();

  // Scan SD card, populate families_. Returns true if any families found.
  bool discover();

  const std::vector<SdCardFontFamilyInfo>& getFamilies() const { return families_; }
  const SdCardFontFamilyInfo* findFamily(const std::string& name) const;
  int getFamilyIndex(const std::string& name) const;
  int getFamilyCount() const { return static_cast<int>(families_.size()); }

 private:
  std::vector<SdCardFontFamilyInfo> families_;  // sorted alphabetically

  static bool parseFilename(const char* filename, uint8_t& size, uint8_t& style);
  static void scanDirectory(const char* dirPath, SdCardFontFamilyInfo& family);
  // Scan one root (e.g. "/.fonts"), append families to `out`, dedup by name.
  static void scanRoot(const char* rootPath, std::vector<SdCardFontFamilyInfo>& out);
};
