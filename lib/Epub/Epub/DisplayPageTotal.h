#pragma once

// The page footer used to show a number that grew while the chapter was still being built
// ("1/4" then "2/6"), because it read the byte-ratio estimate on every render. This keeps
// one number per section for the whole reading session.
//
// Two details matter and both were wrong in the first version:
//   * "already frozen" is a flag, not `value > 0` - an early estimate of 0 must still count
//     as frozen, or every render re-freezes;
//   * the shown value is monotonic - a section can finish and then start an extension
//     build, and falling back to a fresh estimate would shrink the number again.
class DisplayPageTotal {
 public:
  // `estimated` is the smoothed estimate (used while building); `realCount` is the exact
  // page count, authoritative once the build is complete.
  int resolve(const bool building, const int spineIndex, const int estimated, const int realCount) {
    if (spine_ != spineIndex) {
      spine_ = spineIndex;
      shown_ = 0;
      frozen_ = false;
      realApplied_ = false;
    }
    if (!frozen_) {
      // First value for this section: the estimate while building, the exact count when
      // the section is already complete.
      shown_ = building ? estimated : realCount;
      frozen_ = true;
      realApplied_ = !building;
    } else if (!realApplied_ && !building) {
      // The one allowed change: the build finished, so switch to the exact count. A later
      // extension build (building flips back to true) or a new estimate must NOT move the
      // number again - that re-freeze on a fresh estimate is what made it jump to 109.
      shown_ = realCount;
      realApplied_ = true;
    }
    return shown_;
  }

  // Called when the reader is re-entered (a new session starts from a clean display).
  void reset() {
    spine_ = -1;
    shown_ = 0;
    frozen_ = false;
    realApplied_ = false;
  }

  bool frozen() const { return frozen_; }
  bool realApplied() const { return realApplied_; }
  int shown() const { return shown_; }

 private:
  int spine_ = -1;
  int shown_ = 0;
  bool frozen_ = false;
  bool realApplied_ = false;
};

// The value internal paths (progress persistence, KOReader sync, resume) must use: the
// extrapolated estimate, which is the exact count only for a finished, non-partial
// section. It is deliberately NOT the frozen display total - writing a frozen 4 for a
// 40-page chapter makes the remote side remap pages against the wrong length.
inline int liveTotalPages(const bool building, const bool partial, const int estimated, const int realCount) {
  if (building || partial) return estimated;
  return realCount;
}
