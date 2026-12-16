#pragma once

#include <string>
#include <string_view>

namespace FsHelpers {
inline bool hasJpgExtension(const std::string_view extension) {
  return extension == ".jpg" || extension == ".jpeg" || extension == ".JPG" || extension == ".JPEG";
}
}  // namespace FsHelpers
