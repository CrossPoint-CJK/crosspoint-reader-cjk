// Anchor names must come back byte-identical and in insertion order, while the storage
// stays in blocks (no per-name heap allocation of a few hundred strings).
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "AnchorTable.h"

namespace {
int failures = 0;
void require(const bool condition, const char* message) {
  if (condition) return;
  std::printf("FAIL: %s\n", message);
  ++failures;
}
}  // namespace

int main() {
  AnchorTable table;
  std::vector<std::pair<std::string, uint16_t>> baseline;

  for (int i = 0; i < 400; ++i) {
    std::string name = "note-" + std::to_string(i) + "-" + std::string(static_cast<size_t>(i % 20), 'x');
    const uint16_t page = static_cast<uint16_t>(i / 3);
    require(table.add(name, page), "every anchor must be stored");
    baseline.emplace_back(name, page);
  }

  require(table.size() == baseline.size(), "anchor count must match");
  for (std::size_t i = 0; i < baseline.size(); ++i) {
    require(table.name(i) == std::string_view(baseline[i].first), "anchor name must match byte for byte");
    require(table.page(i) == baseline[i].second, "anchor page must match");
  }

  // An empty name is refused rather than stored as a zero-length anchor.
  const std::size_t before = table.size();
  require(!table.add("", 7), "an empty anchor name must be refused");
  require(table.size() == before, "a refused anchor must not change the table");

  table.clear();
  require(table.empty() && table.size() == 0, "clear must empty the table");
  require(table.add("after-clear", 3), "the table must be reusable after clear");
  require(table.name(0) == std::string_view("after-clear"), "reused table must return the new anchor");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("ANCHOR_TABLE_OK\n");
  return 0;
}
