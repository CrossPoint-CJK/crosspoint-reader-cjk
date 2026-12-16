#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

// Allocation-free path building for the image hot path. The std::string variants in
// FsHelpers allocate (and can abort a -fno-exceptions build on a drained heap); these write
// into caller buffers and return false when the result does not fit.
namespace FsHelpers {

// Decodes %XX escapes from [path, path + pathLen) into `out`.
inline bool decodeUriEscapesTo(const char* path, const size_t pathLen, char* out, const size_t outCap, size_t& outLen) {
  const auto isHex = [](const char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
  };
  const auto hexValue = [](const char c) -> uint8_t {
    if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
    return static_cast<uint8_t>(c - 'A' + 10);
  };

  size_t used = 0;
  for (size_t i = 0; i < pathLen; ++i) {
    if (path[i] == '%' && i + 2 < pathLen && isHex(path[i + 1]) && isHex(path[i + 2])) {
      if (used + 1 > outCap) {
        outLen = 0;
        return false;
      }
      out[used++] = static_cast<char>((hexValue(path[i + 1]) << 4) | hexValue(path[i + 2]));
      i += 2;
      continue;
    }
    if (used + 1 > outCap) {
      outLen = 0;
      return false;
    }
    out[used++] = path[i];
  }
  outLen = used;
  return true;
}

// Collapses empty components and ".." the way FsHelpers::normalisePath does, in place in the
// caller's buffer.
inline bool normalisePathTo(const char* path, const size_t pathLen, char* out, const size_t outCap, size_t& outLen) {
  size_t used = 0;
  size_t start = 0;
  for (size_t i = 0; i <= pathLen; ++i) {
    if (i == pathLen || path[i] == '/') {
      const size_t len = i - start;
      if (len > 0) {
        const std::string_view component(path + start, len);
        if (component == "..") {
          if (used > 0) {
            while (used > 0 && out[used - 1] != '/') --used;
            if (used > 0) --used;  // drop the separator too
          }
        } else {
          if (used > 0) {
            if (used + 1 > outCap) {
              outLen = 0;
              return false;
            }
            out[used++] = '/';
          }
          if (used + len > outCap) {
            outLen = 0;
            return false;
          }
          std::memcpy(out + used, path + start, len);
          used += len;
        }
      }
      start = i + 1;
    }
  }
  outLen = used;
  return true;
}

// Resolves a relative image href against `contentBase` in one streaming pass: decodes %XX
// escapes, then collapses empty / "." / ".." components, writing only the result into `out`.
// The raw path is read as a stream (base followed by src), so a long raw URI is not capped by
// a raw buffer. Returns false when the result does not fit `outCap`.
inline bool resolveImagePath(const char* base, const size_t baseLen, const char* src, const size_t srcLen, char* out,
                             const size_t outCap, size_t& outLen) {
  const auto isHex = [](const char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
  };
  const auto hexValue = [](const char c) -> uint8_t {
    if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
    return static_cast<uint8_t>(c - 'A' + 10);
  };
  const size_t total = baseLen + srcLen;
  const auto byteAt = [&](const size_t index) -> char { return index < baseLen ? base[index] : src[index - baseLen]; };

  size_t used = 0;
  size_t segStart = 0;  // out index where the current component starts
  bool inSegment = false;
  const auto endSegment = [&]() {
    if (inSegment && used - segStart == 2 && out[segStart] == '.' && out[segStart + 1] == '.') {
      // ".." removes the previous component (and its separator).
      used = segStart;
      if (used > 0 && out[used - 1] == '/') --used;
      while (used > 0 && out[used - 1] != '/') --used;
      if (used > 0) --used;
    }
    inSegment = false;
  };

  for (size_t p = 0; p < total; ++p) {
    char decoded = byteAt(p);
    if (decoded == '%' && p + 2 < total && isHex(byteAt(p + 1)) && isHex(byteAt(p + 2))) {
      decoded = static_cast<char>((hexValue(byteAt(p + 1)) << 4) | hexValue(byteAt(p + 2)));
      p += 2;
    }
    if (decoded == '/') {
      endSegment();
    } else {
      if (!inSegment) {
        if (used > 0) {
          if (used + 1 > outCap) {
            outLen = 0;
            return false;
          }
          out[used++] = '/';
        }
        segStart = used;
        inSegment = true;
      }
      if (used + 1 > outCap) {
        outLen = 0;
        return false;
      }
      out[used++] = decoded;
    }
  }
  endSegment();
  outLen = used;
  return true;
}

// Appends `piece`; false when it would not fit.
inline bool appendPath(char* out, const size_t outCap, size_t& used, const std::string_view piece) {
  if (used + piece.size() > outCap) return false;
  std::memcpy(out + used, piece.data(), piece.size());
  used += piece.size();
  return true;
}

// Appends `value` as decimal digits; false when it would not fit.
inline bool appendUnsigned(char* out, const size_t outCap, size_t& used, uint32_t value) {
  char digits[10];
  size_t count = 0;
  do {
    digits[count++] = static_cast<char>('0' + (value % 10));
    value /= 10;
  } while (value != 0);
  if (used + count > outCap) return false;
  while (count > 0) out[used++] = digits[--count];
  return true;
}

}  // namespace FsHelpers
