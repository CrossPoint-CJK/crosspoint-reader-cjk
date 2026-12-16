// Host test: the image path builders must not allocate. Every operator new aborts, so a
// single heap request anywhere in the builders would terminate the test. Covers the normal
// resolve, ".." collapse, an over-long path (refused, not truncated), an empty src, and the
// cached-name build, plus overflow refusals in each helper.
#include <PathBuffers.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string_view>

// The builders are the point of the test: any allocation is a failure.
void* operator new(std::size_t) { std::abort(); }
void* operator new[](std::size_t) { std::abort(); }
void operator delete(void*) noexcept {}
void operator delete[](void*) noexcept {}
void operator delete(void*, std::size_t) noexcept {}
void operator delete[](void*, std::size_t) noexcept {}

static int failures = 0;
static void require(const bool condition, const char* message) {
  if (condition) return;
  std::printf("FAIL: %s\n", message);
  ++failures;
}

namespace {

// Resolves contentBase + src into `resolved` the way the parser does.
bool resolve(const std::string_view contentBase, const std::string_view src, char* resolved, const size_t cap,
             size_t& resolvedLen) {
  char combined[64];
  size_t combinedLen = 0;
  char decoded[64];
  size_t decodedLen = 0;
  const bool ok = FsHelpers::appendPath(combined, sizeof(combined), combinedLen, contentBase) &&
                  FsHelpers::appendPath(combined, sizeof(combined), combinedLen, src) &&
                  FsHelpers::decodeUriEscapesTo(combined, combinedLen, decoded, sizeof(decoded), decodedLen) &&
                  FsHelpers::normalisePathTo(decoded, decodedLen, resolved, cap - 1, resolvedLen);
  resolved[resolvedLen] = '\0';
  return ok;
}

}  // namespace

int main() {
  // Normal resolve: contentBase + src, %20 decoded, path normalised.
  {
    char resolved[64];
    size_t len = 0;
    require(resolve("OEBPS/", "images/a%20b.png", resolved, sizeof(resolved), len), "normal resolve must succeed");
    require(std::strcmp(resolved, "OEBPS/images/a b.png") == 0, "normal resolve must decode and join");
  }

  // ".." collapses.
  {
    char resolved[64];
    size_t len = 0;
    require(resolve("OEBPS/", "../images/c.png", resolved, sizeof(resolved), len), "dot-dot resolve must succeed");
    require(std::strcmp(resolved, "images/c.png") == 0, "dot-dot must pop the parent component");
  }

  // An over-long src is refused (no truncation).
  {
    char resolved[16];
    size_t len = 0;
    require(!resolve("OEBPS/", "images/very/long/name.png", resolved, sizeof(resolved), len),
            "an over-long path must be refused");
  }

  // A legal 550-byte URI resolves in the parser-sized buffers (the old 512 B cap rejected it).
  {
    char contentBase[1024];
    size_t contentBaseLen = 0;
    require(FsHelpers::appendPath(contentBase, sizeof(contentBase), contentBaseLen, "OEBPS/"),
            "long content base must fit");
    char combined[1024];
    size_t combinedLen = 0;
    require(FsHelpers::appendPath(combined, sizeof(combined), combinedLen, contentBase), "long base append");
    // 550 bytes of path, ending in an extension.
    for (int i = 0; i < 545; ++i) {
      require(FsHelpers::appendPath(combined, sizeof(combined), combinedLen, "a"), "long path append");
    }
    require(FsHelpers::appendPath(combined, sizeof(combined), combinedLen, ".png"), "long ext append");
    char decoded[1024];
    size_t decodedLen = 0;
    char resolved[1024];
    size_t resolvedLen = 0;
    const bool ok = FsHelpers::decodeUriEscapesTo(combined, combinedLen, decoded, sizeof(decoded), decodedLen) &&
                    FsHelpers::normalisePathTo(decoded, decodedLen, resolved, sizeof(resolved) - 1, resolvedLen);
    resolved[resolvedLen] = '\0';
    require(ok, "a 550-byte URI must resolve in 1 KiB buffers");
    require(resolvedLen == combinedLen, "the long URI must be preserved, not truncated");
  }

  // Empty src leaves just the content base.
  {
    char resolved[64];
    size_t len = 0;
    require(resolve("OEBPS/", "", resolved, sizeof(resolved), len), "empty src must resolve");
    require(std::strcmp(resolved, "OEBPS") == 0, "empty src must keep only the base");
  }

  // Cached name: imageBasePath + counter + ext.
  {
    char cached[64];
    size_t len = 0;
    const bool ok = FsHelpers::appendPath(cached, sizeof(cached), len, "/books/.crosspoint/") &&
                    FsHelpers::appendUnsigned(cached, sizeof(cached), len, 42) &&
                    FsHelpers::appendPath(cached, sizeof(cached), len, ".png");
    cached[len] = '\0';
    require(ok, "cached name build must succeed");
    require(std::strcmp(cached, "/books/.crosspoint/42.png") == 0, "cached name must join base+counter+ext");
  }

  // A cached name that would not fit is refused.
  {
    char cached[8];
    size_t len = 0;
    require(!FsHelpers::appendPath(cached, sizeof(cached), len, "/books/.crosspoint/"), "an over-long base must fail");
  }

  // appendUnsigned refuses when the digits do not fit.
  {
    char out[2];
    size_t len = 0;
    require(!FsHelpers::appendUnsigned(out, sizeof(out), len, 12345), "digits that do not fit must fail");
  }

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("IMAGE_PATH_BUILD_OK\n");
  return 0;
}
