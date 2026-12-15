#pragma once

// The page footer used to show a number that grew while the chapter was still being built
// ("1/4" then "2/6"), because it read the byte-ratio estimate on every render. This keeps
// one number per section for the whole reading session: the estimate taken on first use,
// replaced once - and only once - by the exact count when the build finishes.
class DisplayPageTotal {
 public:
  // `estimated` is the smoothed estimate (only used while building); `realCount` is the
  // exact page count, valid once the build is complete.
  int resolve(const bool building, const int spineIndex, const int estimated, const int realCount) {
    if (!building) {
      // The exact count is authoritative and does not change any more.
      spine_ = spineIndex;
      frozen_ = -1;
      return realCount;
    }
    if (spine_ != spineIndex || frozen_ <= 0) {
      spine_ = spineIndex;
      frozen_ = estimated;
    }
    return frozen_;
  }

  // Called when the reader is re-entered or the section is rebuilt.
  void reset() {
    spine_ = -1;
    frozen_ = -1;
  }

  int frozenForTest() const { return frozen_; }

 private:
  int spine_ = -1;
  int frozen_ = -1;
};
