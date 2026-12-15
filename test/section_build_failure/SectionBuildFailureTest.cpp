// Host test for the section build failure classification: every failure point must be
// named, transient resource failures must be retryable (the reader restarts the build
// instead of declaring the book invalid), and a malformed document must not be retried.
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "SectionBuildFailure.h"

namespace {
int failures = 0;

void require(const bool condition, const char* message) {
  if (condition) return;
  std::printf("FAIL: %s\n", message);
  ++failures;
}
}  // namespace

int main() {
  using section_build::FailSite;

  const FailSite all[] = {
      FailSite::None,           FailSite::StartActive,     FailSite::StreamContents,
      FailSite::OpenTmpFile,    FailSite::BuildContextOom, FailSite::ParserOom,
      FailSite::BeginParse,     FailSite::NoActiveBuild,   FailSite::BufferOom,
      FailSite::ReadError,      FailSite::ParseError,      FailSite::PageWrite,
      FailSite::FinalizeCommit, FailSite::ZeroPages,
  };
  const size_t count = sizeof(all) / sizeof(all[0]);

  // Every site has a distinct, non-empty name (the on-device log must be unambiguous).
  for (size_t i = 0; i < count; ++i) {
    const char* name = section_build::name(all[i]);
    require(name != nullptr && name[0] != '\0' && std::strcmp(name, "unknown") != 0, "every site must be named");
    for (size_t j = i + 1; j < count; ++j) {
      require(std::strcmp(name, section_build::name(all[j])) != 0, "site names must be unique");
    }
  }

  // Exact retryable set: a transient heap/SD failure restarts the build; a malformed
  // document and caller-state bugs do not.
  size_t retryable = 0;
  size_t fatal = 0;
  for (size_t i = 0; i < count; ++i) {
    if (section_build::isRetryable(all[i])) {
      ++retryable;
    } else {
      ++fatal;
    }
  }
  require(retryable == 9, "exactly nine transient sites must be retryable");
  require(fatal == 5, "exactly five sites must be reported without retry");

  require(section_build::isRetryable(FailSite::BufferOom), "a refused parse buffer must be retried");
  require(section_build::isRetryable(FailSite::ReadError), "a short SD read must be retried");
  require(section_build::isRetryable(FailSite::FinalizeCommit), "a failed commit swap must be retried");
  require(section_build::isRetryable(FailSite::BuildContextOom), "an OOM build context must be retried");
  require(!section_build::isRetryable(FailSite::ParseError), "a malformed document must not be retried");
  require(!section_build::isRetryable(FailSite::ZeroPages), "a zero-page section is reported, not retried");
  require(!section_build::isRetryable(FailSite::NoActiveBuild), "a caller-state bug must not be retried");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("SECTION_BUILD_FAILURE_OK\n");
  return 0;
}
