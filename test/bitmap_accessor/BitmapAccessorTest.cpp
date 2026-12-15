// The glyph-bitmap accessor must be byte-identical to the old `bitmap + dataOffset` when
// no resolver is installed, and must defer to the resolver when one is.
#include <EpdFontData.h>

#include <cstdio>
#include <vector>

namespace {
int failures = 0;
void require(const bool condition, const char* message) {
  if (condition) return;
  std::printf("FAIL: %s\n", message);
  ++failures;
}

struct Resolver {
  const std::uint8_t* base;
  int calls;
};

const std::uint8_t* resolve(void* ctx, const std::uint32_t offset, const std::uint32_t) {
  auto* resolver = static_cast<Resolver*>(ctx);
  ++resolver->calls;
  return resolver->base + offset;
}
}  // namespace

int main() {
  std::vector<std::uint8_t> bytes(256);
  for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<std::uint8_t>(i);

  EpdFontData data{};
  data.bitmap = bytes.data();
  EpdGlyph glyph{};
  glyph.dataOffset = 37;
  glyph.dataLength = 8;

  // No resolver: plain pointer arithmetic, exactly as before.
  require(data.glyphBitmap(&glyph) == bytes.data() + 37, "without a resolver the accessor must be bitmap + offset");
  require(*data.glyphBitmap(&glyph) == bytes[37], "without a resolver the byte must be unchanged");

  // With a resolver: the accessor must ask it and return the same byte.
  Resolver resolver{bytes.data(), 0};
  data.bitmapAt = resolve;
  data.bitmapCtx = &resolver;
  require(data.glyphBitmap(&glyph) == bytes.data() + 37, "with a resolver the address must resolve identically");
  require(*data.glyphBitmap(&glyph) == bytes[37], "with a resolver the byte must be unchanged");
  require(resolver.calls == 2, "the resolver must be used for every lookup");

  // Degenerate inputs stay null instead of dereferencing.
  require(data.glyphBitmap(nullptr) == nullptr, "a null glyph must resolve to null");
  data.bitmap = nullptr;
  require(data.glyphBitmap(&glyph) == nullptr, "a null bitmap must resolve to null");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("BITMAP_ACCESSOR_OK\n");
  return 0;
}
