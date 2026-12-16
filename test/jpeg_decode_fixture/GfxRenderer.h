#pragma once

#include <cstdint>
#include <vector>

// Host stand-in for lib/GfxRenderer/GfxRenderer.h: only the surface the JPEG
// converter and DirectPixelWriter use, with a real 1-bit framebuffer.
class GfxRenderer {
 public:
  enum RenderMode { BW, GRAYSCALE_LSB, GRAYSCALE_MSB };
  enum Orientation { Portrait, LandscapeClockwise, PortraitInverted, LandscapeCounterClockwise };

  static constexpr int kLogicalWidth = 480;
  static constexpr int kLogicalHeight = 800;
  // The X4 panel is physically 800x480 (landscape); the logical portrait view is 480x800.
  static constexpr int kPanelWidth = 800;
  static constexpr int kPanelHeight = 480;

  GfxRenderer() { framebuffer_.assign(static_cast<size_t>(kPanelWidth / 8) * kPanelHeight, 0xFF); }

  uint8_t* getWriteTarget() { return framebuffer_.data(); }
  int getWriteOriginY() const { return 0; }
  int getWriteRows() const { return kPanelHeight; }
  RenderMode getRenderMode() const { return renderMode_; }
  uint16_t getDisplayWidthBytes() const { return kPanelWidth / 8; }
  int getDisplayWidth() const { return kPanelWidth; }
  int getDisplayHeight() const { return kPanelHeight; }
  bool isDarkMode() const { return false; }
  bool shouldInvertImagesInDarkMode() const { return false; }
  Orientation getOrientation() const { return Portrait; }
  int getScreenWidth() const { return kLogicalWidth; }
  int getScreenHeight() const { return kLogicalHeight; }

  void setRenderMode(RenderMode mode) { renderMode_ = mode; }
  const std::vector<uint8_t>& framebuffer() const { return framebuffer_; }
  size_t setPixelCount() const {
    size_t count = 0;
    for (const uint8_t byte : framebuffer_) {
      for (int bit = 0; bit < 8; ++bit) count += (byte >> bit) & 1u;
    }
    return count;
  }

 private:
  std::vector<uint8_t> framebuffer_;
  RenderMode renderMode_ = BW;
};
