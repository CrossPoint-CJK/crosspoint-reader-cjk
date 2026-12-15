#pragma once

#include <Epub/blocks/TextBlock.h>

#include <cstdint>
#include <memory>
#include <vector>

class GfxRenderer;

namespace textsettings {

// Settings + geometry that determine the laid-out lines; used to invalidate the cache.
struct PreviewKey {
  int fontId = -1;
  int fontSize = -1;
  int screenMargin = -1;
  int textWidth = -1;
  float lineCompression = -1.0f;
  int8_t characterSpacing = 0;
  uint8_t wordSpacing = 0;
  uint8_t alignment = 0xFF;
  bool extraParagraphSpacing = false;
  bool firstLineIndent = false;
  bool focusReading = false;
  bool hyphenation = false;
  bool operator==(const PreviewKey&) const = default;
};

// Cached engine preview lines + the key that produced them
struct PreviewLayout {
  std::vector<std::unique_ptr<TextBlock>> lines;
  PreviewKey key;
};

// Draws the sample-text pane via the reader engine, reusing layout across redraws
void renderPreview(const GfxRenderer& renderer, PreviewLayout& layout, int previewPadding, int labelGap, int top,
                   int height, int fontId, const char* familyName, const char* sizeName);

}  // namespace textsettings
