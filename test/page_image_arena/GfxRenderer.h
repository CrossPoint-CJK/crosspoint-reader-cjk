#pragma once

// Only the surface Page.cpp uses; the element stubs never reach the renderer.
class GfxRenderer {
 public:
  void drawLine(int x1, int y1, int x2, int y2, int lineWidth, bool state) const;
};
