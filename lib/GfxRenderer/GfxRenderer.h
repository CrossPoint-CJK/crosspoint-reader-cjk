#pragma once

#include <EpdFontFamily.h>
#include <HalDisplay.h>

namespace BidiUtils {
// Paragraph base direction for the Unicode BiDi algorithm (UAX#9).
// AUTO: scan text for first strong directional character (P2/P3 rules)
// LTR:  force left-to-right paragraph embedding level
// RTL:  force right-to-left paragraph embedding level
enum class BidiBaseDir : signed char { AUTO = -1, LTR = 0, RTL = 1 };
}  // namespace BidiUtils

class FontCacheManager;
class FontDecompressor;
class SdCardFont;
class HalFile;
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "Bitmap.h"
#include "ExternalFontHelpers.h"
#include "TextFallbackScale.h"
#include "TextSpacing.h"

// Forward declaration for external font support
class ExternalFont;

// Color representation: uint8_t mapped to 4x4 Bayer matrix dithering levels
// 0 = transparent, 1-16 = gray levels (white to black)
enum Color : uint8_t { Clear = 0x00, White = 0x01, LightGray = 0x05, DarkGray = 0x0A, Black = 0x10 };

class GfxRenderer {
 public:
  enum RenderMode { BW, GRAYSCALE_LSB, GRAYSCALE_MSB };

  // Logical screen orientation from the perspective of callers
  enum Orientation {
    Portrait,                  // 480x800 logical coordinates (current default)
    LandscapeClockwise,        // 800x480 logical coordinates, rotated 180° (swap
                               // top/bottom)
    PortraitInverted,          // 480x800 logical coordinates, inverted
    LandscapeCounterClockwise  // 800x480 logical coordinates, native panel
                               // orientation
  };

 private:
  static constexpr size_t BW_BUFFER_CHUNK_SIZE = 8000;  // 8KB chunks to allow for non-contiguous memory

  HalDisplay& display;
  RenderMode renderMode;
  Orientation orientation;
  bool fadingFix;
  uint8_t* frameBuffer = nullptr;
  uint16_t panelWidth = HalDisplay::DISPLAY_WIDTH;
  uint16_t panelHeight = HalDisplay::DISPLAY_HEIGHT;
  uint16_t panelWidthBytes = HalDisplay::DISPLAY_WIDTH_BYTES;
  uint32_t frameBufferSize = HalDisplay::BUFFER_SIZE;
  std::vector<uint8_t*> bwBufferChunks;
  std::map<int, EpdFontFamily> fontMap;
  FontDecompressor* fontDecompressor = nullptr;
  // Mutable because ensureSdCardFontReady() is const (called from layout code
  // that holds a const GfxRenderer&) but triggers SD card reads and heap
  // allocation inside the SdCardFont objects. Same pragmatic compromise as
  // fontCacheManager_ below.
  mutable std::map<int, SdCardFont*> sdCardFonts_;
  // Dark mode: true = black background, false = white background
  bool darkMode = false;
  // Whether to invert images in dark mode (user preference)
  bool invertImagesInDarkMode = false;
  // Extra spacing (in pixels) for ASCII letters/digits when using external reader font.
  int8_t asciiLetterSpacing = 0;
  int8_t asciiDigitSpacing = 0;
  // Extra spacing (in pixels) for CJK characters when using external reader font.
  int8_t cjkSpacing = 0;
  // Built-in reader font to fall back to when external glyphs are missing.
  int readerFallbackFontId = 0;
  // Skip dark mode inversion for images (cover art should not be inverted)
  mutable bool skipDarkModeForImages = false;
  // Partial update rect in logical coordinates; when set, displayBuffer() uses
  // windowed refresh for just this region instead of the full screen.
  mutable int partialX_ = 0;
  mutable int partialY_ = 0;
  mutable int partialW_ = 0;
  mutable int partialH_ = 0;
  // ActivityManager enables this only while the render task owns RenderLock.
  // A complete frame can then be prepared while an earlier async waveform is
  // running; the manager submits the newest prepared frame once the panel is
  // idle instead of making the render task wait while holding the lock.
  mutable bool deferRefreshWhileBusy_ = false;
  mutable bool deferredRefreshPending_ = false;
  mutable HalDisplay::RefreshMode deferredRefreshMode_ = HalDisplay::FAST_REFRESH;

  // Mutable because drawText() is const but needs to delegate scan-mode
  // recording to the (non-const) FontCacheManager. Same pragmatic compromise
  // as before, concentrated in a single pointer instead of four fields.
  mutable FontCacheManager* fontCacheManager_ = nullptr;

  // Tiled grayscale strip target. When active, drawPixel()/clearScreen()
  // operate on a caller-owned scratch holding one horizontal band of physical
  // rows [_stripY0, _stripY0 + _stripRows) (panelWidthBytes wide) instead of
  // the shared framebuffer, clipping pixels outside the band. Lets grayscale
  // planes render band-by-band straight to the controller without destroying
  // the BW framebuffer (no storeBwBuffer). Mutable because the render path is
  // const. See beginStripTarget()/endStripTarget().
  mutable uint8_t* _stripBuf = nullptr;
  mutable int _stripY0 = 0;
  mutable int _stripRows = 0;
  mutable bool _stripActive = false;

  // CJK UI font fallback map: primary (built-in, Latin-only) UI font id -> a
  // size-matched SD-card font id that carries CJK glyphs. When a string drawn
  // or measured with a mapped primary font contains a CJK codepoint the primary
  // cannot render, the whole string is routed to the mapped fallback so it
  // appears at the same point size as the surrounding UI text. Populated by the
  // app-level SD font setup when an SD family is loaded. See resolveTextFontId().
  std::map<int, int> fallbackFontMap_;

  // If `text` contains a CJK codepoint that `fontId` cannot render and `fontId`
  // has a registered fallback, returns the fallback id; otherwise returns
  // fontId unchanged. The whole string is routed as a unit so each draw/measure
  // call stays single-font (consistent bit depth, metrics, wrapping).
  int resolveTextFontId(int fontId, const char* text, EpdFontFamily::Style style) const;

  struct TextFallbackGlyph {
    enum class Kind : uint8_t { None, External, BuiltinCjk };

    Kind kind = Kind::None;
    ExternalFont* font = nullptr;
    const uint8_t* bitmap = nullptr;
    ExternalGlyphMetrics metrics{};
    ExternalGlyphMetrics sourceMetrics{};
    TextFallbackScale scale{};
    int advance = 0;
    int sourceAdvance = 0;
    int ascender = 0;
    int sourceAscender = 0;
    int baselineOffset = 0;
    int sourceBaselineOffset = 0;
    int cellClipWidth = -1;
    int sourceCellClipWidth = -1;
    uint8_t builtinCjkSize = 0;
    bool builtinCjkBold = false;
  };

  bool resolveTextFallback(int fontId, const EpdFontFamily& fontFamily, EpdFontFamily::Style style, uint32_t cp,
                           bool loadBitmap, TextFallbackGlyph* out) const;
  void renderTextFallback(const TextFallbackGlyph& fallback, uint32_t cp, int* x, int baselineY, bool pixelState,
                          bool halfScale) const;
  void renderTextFallbackRotated90CW(const TextFallbackGlyph& fallback, uint32_t cp, int cursorX, int cursorY,
                                     bool pixelState, bool halfScale) const;
  int measureTextAdvance(int resolvedFontId, const EpdFontFamily& fontFamily, const char* text,
                         EpdFontFamily::Style style, int8_t tracking = 0) const;
  bool measureSdTextPrefix(int resolvedFontId, const EpdFontFamily& fontFamily, const char* text,
                           EpdFontFamily::Style style, HalFile& metricsFile, std::vector<size_t>& byteOffsets,
                           std::vector<int>& prefixWidths, int& textWidth) const;

  void renderChar(int fontId, const EpdFontFamily& fontFamily, uint32_t cp, int* x, const int* y, bool pixelState,
                  EpdFontFamily::Style style) const;
  // renderChar() helpers. Each returns true if the glyph was rendered (caller
  // should stop), false to fall through to the next strategy / EPD fallback.
  bool renderCharReader(uint32_t cp, int* x, const int* y, bool pixelState, bool isCjk) const;
  bool renderCharUiCjk(uint32_t cp, int* x, const int* y, bool pixelState) const;
  bool renderCharUiNonCjk(uint32_t cp, int* x, const int* y, bool pixelState, bool allowBuiltInUiGlyph) const;
  void renderExternalGlyph(const uint8_t* bitmap, ExternalFont* font, int* x, int lineTopY, bool pixelState,
                           const ExternalGlyphMetrics& metrics, int advanceOverride = -1, int cellClipWidth = -1) const;
  // Render CJK character using built-in UI font (from PROGMEM)
  void renderBuiltinCjkGlyph(uint32_t cp, int* x, int y, bool pixelState, uint8_t size = 12, bool bold = false) const;
  // Check if fontId is a reader font (should use external Chinese font)
  bool isReaderFont(int fontId) const;
  // Get effective font ID, handling fallback for external reader font IDs
  int getEffectiveFontId(int fontId) const;
  // Returns the configured per-character spacing for ASCII digits/letters,
  // or 0 for any other codepoint.
  int getAsciiSpacing(uint32_t cp) const;

  void freeBwBufferChunks();
  template <Color color>
  void drawPixelDither(int x, int y) const;
  template <Color color>
  void fillArc(int maxRadius, int cx, int cy, int xDir, int yDir) const;
  // Byte-aligned, orientation-specialized rectangle fill. Rotates the rect's
  // two opposing corners into physical-framebuffer space once, then walks each
  // physical row with head-mask / middle memset / tail-mask byte writes — no
  // per-pixel rotation, no per-pixel RMW.
  template <Color color>
  void fillRectImpl(int x, int y, int width, int height) const;

 public:
  explicit GfxRenderer(HalDisplay& halDisplay)
      : display(halDisplay), renderMode(BW), orientation(Portrait), fadingFix(false) {}
  ~GfxRenderer() { freeBwBufferChunks(); }

  static constexpr int VIEWABLE_MARGIN_TOP = 9;
  static constexpr int VIEWABLE_MARGIN_RIGHT = 3;
  static constexpr int VIEWABLE_MARGIN_BOTTOM = 3;
  static constexpr int VIEWABLE_MARGIN_LEFT = 3;
  static constexpr int BUTTON_HINT_WIDTH = 106;
  static constexpr int BUTTON_HINT_HEIGHT = 40;
  static constexpr int BUTTON_HINT_BOTTOM_INSET = 40;
  static constexpr int BUTTON_HINT_TEXT_OFFSET = 7;

  // Setup
  void begin();  // must be called right after display.begin()
  void insertFont(int fontId, EpdFontFamily font);
  // Clears both the flash-font map and any SD-font registration for fontId.
  // Coupled to avoid dangling SdCardFont* in sdCardFonts_ when callers free
  // the underlying SdCardFont and forget the SD-side unregister.
  void removeFont(int fontId) {
    fontMap.erase(fontId);
    sdCardFonts_.erase(fontId);
  }
  void setFontCacheManager(FontCacheManager* m) { fontCacheManager_ = m; }
  FontCacheManager* getFontCacheManager() const { return fontCacheManager_; }
  bool isFontCacheScanning() const;
  const std::map<int, EpdFontFamily>& getFontMap() const { return fontMap; }
  void registerSdCardFont(int fontId, SdCardFont* font) { sdCardFonts_[fontId] = font; }
  void unregisterSdCardFont(int fontId) { removeFont(fontId); }
  void clearSdCardFonts() { sdCardFonts_.clear(); }
  const std::map<int, SdCardFont*>& getSdCardFonts() const { return sdCardFonts_; }
  bool isSdCardFont(int fontId) const { return sdCardFonts_.count(fontId) > 0; }
  // Register/clear size-matched CJK UI fallbacks (see fallbackFontMap_).
  // setFallbackFont maps a primary UI font id to an SD font id of the same size.
  void setFallbackFont(int primaryFontId, int fallbackFontId) { fallbackFontMap_[primaryFontId] = fallbackFontId; }
  void clearFallbackFonts() { fallbackFontMap_.clear(); }
  // Ensure SD card font glyph data is loaded for the given text. Called from layout code
  // (which holds a const GfxRenderer&) before measuring word widths. Safe to call on non-SD fonts (no-op).
  // styleMask: bitmask of styles to prepare (bit 0=regular, 1=bold, 2=italic, 3=bold-italic).
  void ensureSdCardFontReady(int fontId, const char* utf8Text, uint8_t styleMask = 0x0F) const;
  void ensureSdCardFontReady(int fontId, const std::vector<std::string>& words, bool includeHyphen,
                             uint8_t styleMask = 0x0F) const;
  // Zero-copy variant for layout: words are NUL-terminated slices of a caller-owned
  // arena addressed by wordOffsets, so no per-word std::string is built.
  // Words arrive one at a time so a block-chained arena never needs a flat buffer.
  using WordSource = const char* (*)(void* ctx, uint32_t index);
  void ensureSdCardFontReady(int fontId, WordSource source, void* ctx, uint32_t wordCount, bool includeHyphen,
                             uint8_t styleMask = 0x0F) const;
  void ensureSdCardFontReady(int fontId, const char* wordArena, const uint32_t* wordOffsets, uint32_t wordCount,
                             bool includeHyphen, uint8_t styleMask = 0x0F) const;
  // Reset only the advance-only layout table for an SD font. Page bitmap
  // prewarm data is preserved. Safe to call for non-SD fonts (no-op).
  void resetSdCardFontAdvances(int fontId) const;

  // Orientation control (affects logical width/height and coordinate
  // transforms)
  void setOrientation(const Orientation o) { orientation = o; }
  Orientation getOrientation() const { return orientation; }

  // Fading fix control
  void setFadingFix(const bool enabled) { fadingFix = enabled; }

  // Dark mode control
  void setDarkMode(bool darkMode) { this->darkMode = darkMode; }
  bool isDarkMode() const { return darkMode; }
  // When true, images are inverted along with text in dark mode.
  // When false (default), image rendering skips dark mode inversion.
  void setInvertImagesInDarkMode(bool invert) { invertImagesInDarkMode = invert; }
  bool shouldInvertImagesInDarkMode() const { return invertImagesInDarkMode; }
  // Called by image rendering code to skip dark mode pixel inversion.
  // Must be paired: beginImageRender() ... endImageRender().
  void beginImageRender() const { skipDarkModeForImages = true; }
  void endImageRender() const { skipDarkModeForImages = false; }
  void setAsciiLetterSpacing(int8_t spacing) { asciiLetterSpacing = spacing; }
  void setAsciiDigitSpacing(int8_t spacing) { asciiDigitSpacing = spacing; }
  void setCjkSpacing(int8_t spacing) { cjkSpacing = spacing; }
  int8_t getAsciiLetterSpacing() const { return asciiLetterSpacing; }
  int8_t getAsciiDigitSpacing() const { return asciiDigitSpacing; }
  int8_t getCjkSpacing() const { return cjkSpacing; }
  void setReaderFallbackFontId(int fontId) { readerFallbackFontId = fontId; }
  int getReaderFallbackFontId() const { return readerFallbackFontId; }

  // Screen ops
  int getScreenWidth() const;
  int getScreenHeight() const;
  void tapToLogical(float nx, float ny, int& outX, int& outY) const;
  void displayBuffer(HalDisplay::RefreshMode refreshMode = HalDisplay::FAST_REFRESH) const;
  void displayBufferDarkRedrive() const { displayBuffer(HalDisplay::DARK_REDRIVE); }
  // Set a one-shot partial refresh region in logical coordinates. The next FAST_REFRESH
  // displayBuffer() call refreshes only this region and then clears the region.
  void setPartialUpdateRect(int x, int y, int width, int height) const;
  // Non-blocking refresh: starts the waveform and returns so CPU work can
  // overlap the panel's refresh time. The SDK retains the prior frame as a
  // differential baseline, so callers may immediately redraw the framebuffer.
  // Fading fix remains asynchronous; it only falls back to a blocking refresh
  // when the panel lacks deferral support. See HalDisplay::displayBufferAsync
  // for details.
  void displayBufferAsync(HalDisplay::RefreshMode refreshMode = HalDisplay::FAST_REFRESH) const;
  // Reports a deferred panel refresh without waiting for it. ActivityManager
  // uses this to coalesce interactive updates instead of holding RenderLock on
  // a follow-up synchronous display call.
  bool refreshBusy() const;
  void waitRefreshComplete() const;
  // Release RAM retained for single-buffer async refreshes. The framebuffer
  // remains valid and the next async refresh recreates the baseline lazily.
  void releaseAsyncShadow() const;
  // Rendering runs under ActivityManager's RenderLock. When this is enabled,
  // display requests made during an active async waveform are retained as one
  // full-frame refresh instead of waiting in the render task.
  void setDeferRefreshWhileBusy(bool defer) { deferRefreshWhileBusy_ = defer; }
  // Must be called while holding ActivityManager's RenderLock. Starts the
  // most recently deferred full-frame update after the prior waveform ends.
  bool flushDeferredRefresh();
  // True when displayBufferAsync() genuinely overlaps. Callers can skip
  // overlap scaffolding (e.g. whole-plane grayscale buffers) when false.
  bool supportsAsyncRefresh() const;
  // EXPERIMENTAL: Windowed update - display only a rectangular region
  // void displayWindow(int x, int y, int width, int height) const;
  void invertScreen() const;
  void clearScreen(uint8_t color = 0xFF) const;
  void getOrientedViewableTRBL(int* outTop, int* outRight, int* outBottom, int* outLeft) const;

  // Tiled grayscale strip target. While active, drawPixel() and clearScreen()
  // operate on `scratch` (panelWidthBytes * stripRows bytes, holding physical
  // rows [stripY0, stripY0 + stripRows)) instead of the framebuffer; pixels
  // whose physical row falls outside the band are clipped. The clip is applied
  // after the orientation rotate, so it is orientation-agnostic. Used to render
  // grayscale planes band-by-band without a full second buffer.
  void beginStripTarget(uint8_t* scratch, int stripY0, int stripRows) const;
  void endStripTarget() const;

  // Band culling for tiled grayscale. Takes a glyph bounding box in logical
  // screen coords and returns false only when a strip is active AND the box's
  // physical y-extent lies entirely outside the active band, letting callers
  // skip an expensive bitmap decode. Returns true when no strip is active.
  // Corners are rotated to physical, so it is orientation-aware.
  bool glyphIntersectsStrip(int x0, int y0, int x1, int y1) const;

  // Active pixel-write target for raw writers (DirectPixelWriter) that bypass
  // drawPixel for speed. When a strip target is active these return the band
  // scratch plus its physical-row origin and extent; otherwise the full
  // framebuffer ([0, panelHeight)). Writers subtract the origin and clip to the
  // extent, so they honor tiled-grayscale banding without per-pixel method calls.
  uint8_t* getWriteTarget() const { return _stripActive ? _stripBuf : frameBuffer; }
  int getWriteOriginY() const { return _stripActive ? _stripY0 : 0; }
  int getWriteRows() const { return _stripActive ? _stripRows : panelHeight; }

  // Drawing
  void drawPixel(int x, int y, bool state = true) const;
  void drawLine(int x1, int y1, int x2, int y2, bool state = true) const;
  void drawLine(int x1, int y1, int x2, int y2, int lineWidth, bool state) const;
  void drawArc(int maxRadius, int cx, int cy, int xDir, int yDir, int lineWidth, bool state) const;
  void drawRect(int x, int y, int width, int height, bool state = true) const;
  void drawRect(int x, int y, int width, int height, int lineWidth, bool state) const;
  void drawRoundedRect(int x, int y, int width, int height, int lineWidth, int cornerRadius, bool state) const;
  void drawRoundedRect(int x, int y, int width, int height, int lineWidth, int cornerRadius, bool roundTopLeft,
                       bool roundTopRight, bool roundBottomLeft, bool roundBottomRight, bool state) const;
  void maskRoundedRectOutsideCorners(int x, int y, int width, int height, int radius, Color color = Color::White) const;
  void fillRect(int x, int y, int width, int height, bool state = true) const;
  void fillRectDither(int x, int y, int width, int height, Color color) const;
  void fillRoundedRect(int x, int y, int width, int height, int cornerRadius, Color color) const;
  void fillRoundedRect(int x, int y, int width, int height, int cornerRadius, bool roundTopLeft, bool roundTopRight,
                       bool roundBottomLeft, bool roundBottomRight, Color color) const;
  void drawImage(const uint8_t bitmap[], int x, int y, int width, int height) const;
  void drawIcon(const uint8_t bitmap[], int x, int y, int size) const;
  void drawBitmap(const Bitmap& bitmap, int x, int y, int maxWidth, int maxHeight, float cropX = 0, float cropY = 0,
                  const std::function<bool()>& isCancelled = nullptr) const;
  void drawBitmap1Bit(const Bitmap& bitmap, int x, int y, int maxWidth, int maxHeight,
                      const std::function<bool()>& isCancelled = nullptr) const;
  void fillPolygon(const int* xPoints, const int* yPoints, int numPoints, bool state = true) const;

  // Snapshot / restore a screen-coordinate framebuffer region (byte-aligned in
  // panel memory). readFramebufferRegion returns the bytes written to dst, or
  // 0 when the region is empty, offscreen, or exceeds dstCapacity. Pass the
  // same rectangle to writeFramebufferRegion to restore the saved pixels.
  // Enables partial-repaint patterns (e.g. moving a selection highlight)
  // without re-rendering the whole page.
  size_t readFramebufferRegion(int x, int y, int w, int h, uint8_t* dst, size_t dstCapacity) const;
  void writeFramebufferRegion(int x, int y, int w, int h, const uint8_t* src);

  // Text
  /// Returns the font's unscaled text width. SUP/SUB callers that need the rendered advance should use
  /// getTextAdvanceX(); decoration code intentionally applies its own 50% width to this value.
  int getTextWidth(int fontId, const char* text, EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                   BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO) const;
  void drawCenteredText(int fontId, int y, const char* text, bool black = true,
                        EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                        BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO) const;
  // Returns false when a caller-supplied cancellation callback supersedes a
  // long text draw. The callback is optional so ordinary UI drawing stays on
  // the existing hot path. tracking adds pixels between adjacent glyphs (see TextSpacing).
  bool drawText(int fontId, int x, int y, const char* text, bool black = true,
                EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO,
                bool (*isCancelled)(const void*) = nullptr, const void* cancellationContext = nullptr,
                int8_t tracking = 0) const;
  int getSpaceWidth(int fontId, EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  /// Returns the total inter-word advance. Space advance and both flanking kern values are combined before
  /// snapping; SUP/SUB scales that fixed-point total by 50% before the single snap.
  int getSpaceAdvance(int fontId, uint32_t leftCp, uint32_t rightCp, EpdFontFamily::Style style) const;
  /// Returns the rendered cross-token correction for adjacent exact EPD glyphs. The kern is combined with the
  /// left glyph advance before snapping so split continuation tokens match the same text rendered in one call.
  /// tracking is added for any glyph pair, matching drawText().
  int getKerning(int fontId, uint32_t leftCp, uint32_t rightCp, EpdFontFamily::Style style, int8_t tracking = 0) const;
  int getTextAdvanceX(int fontId, const char* text, EpdFontFamily::Style style, int8_t tracking = 0,
                      BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO) const;
  int getFontAscenderSize(int fontId) const;
  int getLineHeight(int fontId) const;
  int getLineHeight(int fontId, float compression) const;
  std::string truncatedText(int fontId, const char* text, int maxWidth,
                            EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  /// Word-wrap \p text into at most \p maxLines lines, each no wider than
  /// \p maxWidth pixels. Overflowing words and excess lines are UTF-8-safely
  /// truncated with an ellipsis (U+2026).
  std::vector<std::string> wrappedText(int fontId, const char* text, int maxWidth, int maxLines,
                                       EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;

  // UI Components
  void drawButtonHints(int fontId, const char* btn1, const char* btn2, const char* btn3, const char* btn4);
  void drawSideButtonHints(int fontId, const char* topBtn, const char* bottomBtn) const;

  // Helper for drawing rotated text (90 degrees clockwise, for side buttons)
  void drawTextRotated90CW(int fontId, int x, int y, const char* text, bool black = true,
                           EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  int getTextHeight(int fontId) const;

  // Grayscale functions
  void setRenderMode(const RenderMode mode) { this->renderMode = mode; }
  RenderMode getRenderMode() const { return renderMode; }
  // Grayscale preconditioning settle pass (no-op on X4). The rect overload
  // takes the gray region in LOGICAL screen coordinates and rotates it to the
  // panel; the no-arg overload settles the full frame. Call after the BW base
  // frame is displayed and before the grayscale planes are written.
  void preconditionGrayscale() const;
  void preconditionGrayscale(int x, int y, int w, int h) const;
  // Display the framebuffer as the base frame for a grayscale overlay that
  // follows (X3: OEM differential base waveform; others: plain display with
  // `fallback`).
  void displayGrayscaleBase(HalDisplay::RefreshMode fallback = HalDisplay::HALF_REFRESH) const;
  void copyGrayscaleLsbBuffers() const;
  void copyGrayscaleMsbBuffers() const;
  void displayGrayBuffer(bool turnOffScreen = false, bool darkMode = false) const;

  // Tiled grayscale (X4): stream one band of a plane straight to controller RAM
  // from `scratch` (panelWidthBytes * numRows, physical rows [yStart, yStart+
  // numRows)), bypassing the framebuffer. supportsStripGrayscale() gates use.
  void writeGrayscalePlaneStrip(bool lsbPlane, const uint8_t* scratch, int yStart, int numRows) const;
  bool supportsStripGrayscale() const;
  bool storeBwBuffer();    // Returns true if buffer was stored successfully
  void restoreBwBuffer();  // Restore and free the stored buffer
  void cleanupGrayscaleWithFrameBuffer() const;

  // Font helpers
  const uint8_t* getGlyphBitmap(const EpdFontData* fontData, const EpdGlyph* glyph) const;

  // Lend the 48 KB framebuffer's bytes to a memory-hungry phase (chapter
  // builds) WITHOUT freeing the allocation, so it never moves and repeated
  // loans cannot fragment the heap. Between release and restore NOTHING may
  // draw or display — the panel keeps showing its last refreshed image. The
  // lent bytes are published via buildscratch::claim() for consumers like
  // InflateStream. restore returns the buffer white, so the caller must
  // redraw the full screen; it cannot fail (no allocation involved).
  void releaseFrameBufferForBuild();
  bool restoreFrameBufferAfterBuild();
  bool hasFrameBuffer() const { return frameBuffer != nullptr; }

  // RAII form of the loan above, for blocking build regions with early-return
  // error paths: restores on scope exit (or explicitly via end()). Display the
  // popup/screen the panel should hold BEFORE constructing one. Constructing
  // while the framebuffer is already lent yields an inert loan (nesting-safe).
  class FrameBufferLoan {
   public:
    explicit FrameBufferLoan(GfxRenderer& renderer);
    ~FrameBufferLoan() { end(); }
    void end();
    FrameBufferLoan(const FrameBufferLoan&) = delete;
    FrameBufferLoan& operator=(const FrameBufferLoan&) = delete;

   private:
    GfxRenderer& renderer_;
    bool active_ = false;
  };

  // Low level functions
  uint8_t* getFrameBuffer() const;
  size_t getBufferSize() const;
  uint16_t getDisplayWidth() const { return panelWidth; }
  uint16_t getDisplayHeight() const { return panelHeight; }
  uint16_t getDisplayWidthBytes() const { return panelWidthBytes; }

  // Region cache: take a logical (orientation-aware) rect, hit the framebuffer
  // bytes that the rect can have touched, and pump them in or out of a caller-
  // supplied buffer. Used by HomeActivity to snapshot just the cover tile
  // (~16 KB in Portrait) instead of cloning the entire 48 KB framebuffer.
  //
  // getRegionByteSize: required buffer length for the rect at current orientation.
  // copyRegionToBuffer / copyBufferToRegion: false if `bufSize` is smaller than that.
  size_t getRegionByteSize(int logicalX, int logicalY, int logicalW, int logicalH) const;
  bool copyRegionToBuffer(int logicalX, int logicalY, int logicalW, int logicalH, uint8_t* buf, size_t bufSize) const;
  bool copyBufferToRegion(int logicalX, int logicalY, int logicalW, int logicalH, const uint8_t* buf,
                          size_t bufSize) const;
};
