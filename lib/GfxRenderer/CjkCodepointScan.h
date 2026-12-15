#pragma once

#include <SdCardFont.h>
#include <Utf8.h>

#include <algorithm>
#include <cstdint>
#include <string>

// Resident codepoint set for the page's primary SD font: fixed 2 KB, no heap.
struct CjkCodepointScan {
  uint32_t codepoints[SdCardFont::MAX_PAGE_GLYPHS];
  uint32_t count = 0;
  bool active = false;
  int fontId = -1;
  uint8_t styleMask = 0;
  uint32_t dropped = 0;

  void reset() {
    count = 0;
    active = false;
    fontId = -1;
    styleMask = 0;
    dropped = 0;
  }

  // Return cumulative rejected occurrences, excluding repeats of retained codepoints.
  uint32_t append(const char* text, uint8_t styleBit) {
    styleMask |= styleBit;
    const auto* p = reinterpret_cast<const unsigned char*>(text);
    while (*p) {
      const uint32_t cp = utf8NextCodepoint(&p);
      const auto end = codepoints + count;
      if (std::find(codepoints, end, cp) != end) continue;
      if (count == SdCardFont::MAX_PAGE_GLYPHS) {
        ++dropped;
      } else {
        codepoints[count++] = cp;
      }
    }
    return dropped;
  }
};

// Per-font UTF-8 text for every font that cannot use the resident array: each
// needs its own text so its own prewarm receives its own codepoints.
// One resident-array font plus MAX_GROUPS text fonts per scan.
struct CjkScanTextGroups {
  static constexpr uint8_t MAX_GROUPS = 3;

  struct Group {
    int fontId = -1;
    uint8_t styleMask = 0;
    std::string text;
  };

  Group groups[MAX_GROUPS];
  uint8_t count = 0;
  // Fonts that found no slot: distinct IDs are tracked up to MAX_TRACKED, and past
  // that the count becomes a lower bound (never an overcount).
  static constexpr uint8_t MAX_TRACKED = 16;
  static constexpr uint8_t MAX_DISPLAYED = 8;
  int skippedFonts[MAX_TRACKED] = {};
  uint8_t skippedTracked = 0;
  bool skippedOverflow = false;

  void reset() {
    for (auto& g : groups) {
      g.fontId = -1;
      g.styleMask = 0;
      g.text.clear();
    }
    count = 0;
    std::fill(std::begin(skippedFonts), std::end(skippedFonts), -1);
    skippedTracked = 0;
    skippedOverflow = false;
  }

  // Tracks a font that found no slot. Repeats of a tracked font are ignored, and
  // past MAX_TRACKED no further counting happens at all: repeating an untracked
  // font must not inflate the total.
  void noteSkipped(int fontId) {
    for (uint8_t i = 0; i < skippedTracked; i++) {
      if (skippedFonts[i] == fontId) return;
    }
    if (skippedTracked < MAX_TRACKED) {
      skippedFonts[skippedTracked++] = fontId;
      return;
    }
    skippedOverflow = true;
  }

  // Drop the heap text too: a scanned page can hold several KB the C3 cannot spare.
  void release() {
    reset();
    for (auto& g : groups) g.text.shrink_to_fit();
  }

  // False when every slot is taken: the caller skips that font rather than
  // merging its codepoints into another font's prewarm.
  bool append(const char* text, int fontId, uint8_t styleBit) {
    Group* slot = nullptr;
    for (uint8_t i = 0; i < count; i++) {
      if (groups[i].fontId == fontId) {
        slot = &groups[i];
        break;
      }
    }
    if (!slot) {
      if (count == MAX_GROUPS) return false;
      slot = &groups[count++];
      slot->fontId = fontId;
      slot->styleMask = 0;
      slot->text.clear();
    }
    slot->styleMask |= styleBit;
    slot->text += text;
    return true;
  }
};
