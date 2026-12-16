#include "ImageBlock.h"

#include <Arduino.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>
#include <Serialization.h>
#include <esp_heap_caps.h>

#include <cstdlib>
#include <cstring>
#include <new>
#include <string_view>
#include <utility>

#include "Epub/PageElementArena.h"
#include "Epub/converters/DirectPixelWriter.h"
#include "Epub/converters/ImageDecoderFactory.h"

// Cache file format:
// - uint16_t width
// - uint16_t height
// - uint8_t pixels[...] - 2 bits per pixel, packed (4 pixels per byte), row-major order

void* ImageBlock::extractCtx = nullptr;
ImageBlock::ExtractFn ImageBlock::extractFn = nullptr;

void ImageBlock::setExtractor(void* ctx, ExtractFn fn) {
  extractCtx = ctx;
  extractFn = fn;
}

bool ImageBlock::imageExists() const { return Storage.exists(imagePath); }

namespace {

// Builds "<imagePath without extension>.pxc" into `out` without a std::string. False when it
// does not fit.
bool makeCachePath(const char* imagePath, char* out, const size_t outCap, size_t& outLen) {
  const char* dotPos = std::strrchr(imagePath, '.');
  const size_t stem = dotPos != nullptr ? static_cast<size_t>(dotPos - imagePath) : std::strlen(imagePath);
  if (stem + 4 > outCap) return false;
  std::memcpy(out, imagePath, stem);
  std::memcpy(out + stem, ".pxc", 4);
  outLen = stem + 4;
  return true;
}

bool readValidCacheHeader(HalFile& cacheFile, const int expectedWidth, const int expectedHeight, uint16_t& cachedWidth,
                          uint16_t& cachedHeight) {
  if (cacheFile.read(&cachedWidth, 2) != 2 || cacheFile.read(&cachedHeight, 2) != 2) {
    return false;
  }

  const int widthDiff = abs(cachedWidth - expectedWidth);
  const int heightDiff = abs(cachedHeight - expectedHeight);
  if (widthDiff > 1 || heightDiff > 1) {
    return false;
  }

  const size_t bytesPerRow = (cachedWidth + 3) / 4;
  const size_t expectedSize = 4 + bytesPerRow * cachedHeight;
  return cacheFile.size() >= expectedSize;
}

// Keep a bounded, allocation-free record for diagnostics. Decode failures can be
// transient under SD-font heap pressure, so render() retries them on later visits
// instead of treating the record as a permanent session blacklist.
constexpr size_t MAX_SESSION_IMAGE_FAILURES = 16;
uint64_t failedImageHashes[MAX_SESSION_IMAGE_FAILURES];
size_t failedImageCount = 0;

uint64_t imagePathHash(const std::string_view path) {
  uint64_t hash = 14695981039346656037ull;
  for (const char c : path) {
    hash ^= static_cast<uint8_t>(c);
    hash *= 1099511628211ull;
  }
  return hash;
}

bool imageFailedThisSession(const std::string_view path) {
  const uint64_t hash = imagePathHash(path);
  for (size_t i = 0; i < failedImageCount; i++) {
    if (failedImageHashes[i] == hash) return true;
  }
  return false;
}

void rememberImageFailure(const std::string_view path) {
  if (failedImageCount == MAX_SESSION_IMAGE_FAILURES || imageFailedThisSession(path)) return;
  failedImageHashes[failedImageCount++] = imagePathHash(path);
}

void clearRememberedImageFailure(const std::string_view path) {
  const uint64_t hash = imagePathHash(path);
  for (size_t i = 0; i < failedImageCount; i++) {
    if (failedImageHashes[i] != hash) continue;
    failedImageHashes[i] = failedImageHashes[--failedImageCount];
    return;
  }
}
// --- Per-page-render RAM slot for the pixel cache ----------------------------
// The tiled grayscale flow re-renders an image page once for the BW
// double-refresh and again for every band of both gray planes, and each pass
// re-read the whole .pxc off SD (~100 ms for a full-page image, ~13 passes).
// Column clipping cannot reduce the SD traffic: the row stride (~100 B) is
// smaller than an SD sector, so every sector is touched regardless of the band
// window. Instead the first pass loads the payload into RAM and later passes
// render from it. Chunked allocation because a single full-image block (up to
// 96 KB) rarely fits the fragmented mid-render heap; each chunk is heap-gated
// and any failure falls back to the streaming path unchanged. The reader
// releases the slot when the page render completes, so nothing stays resident
// across page turns.
constexpr size_t PXC_CHUNK_SHIFT = 14;  // 16 KB chunks
constexpr size_t PXC_CHUNK_SIZE = 1u << PXC_CHUNK_SHIFT;
constexpr size_t PXC_MAX_CHUNKS = 6;  // 96 KB: a full-screen 2bpp image
constexpr size_t PXC_HEAP_RESERVE = 24 * 1024;
constexpr size_t PXC_MAX_ALLOC_RESERVE = 8 * 1024;
// Rows can straddle a chunk boundary; they are reassembled into a stack
// buffer. (screenWidth + 3) / 4 caps at 200 B for an 800px panel.
constexpr int PXC_MAX_BYTES_PER_ROW = 208;

std::unique_ptr<uint8_t[]> pxcChunks[PXC_MAX_CHUNKS];
uint64_t pxcSlotHash = 0;
uint16_t pxcSlotWidth = 0;
uint16_t pxcSlotHeight = 0;

void releasePxcSlot() {
  for (auto& chunk : pxcChunks) chunk.reset();
  pxcSlotHash = 0;
  pxcSlotWidth = 0;
  pxcSlotHeight = 0;
}

const uint8_t* pxcRowPtr(size_t rowStart, int bytesPerRow, uint8_t* tempRow) {
  const size_t chunk = rowStart >> PXC_CHUNK_SHIFT;
  const size_t offset = rowStart & (PXC_CHUNK_SIZE - 1);
  if (offset + bytesPerRow <= PXC_CHUNK_SIZE) {
    return pxcChunks[chunk].get() + offset;
  }
  const size_t firstPart = PXC_CHUNK_SIZE - offset;
  memcpy(tempRow, pxcChunks[chunk].get() + offset, firstPart);
  memcpy(tempRow + firstPart, pxcChunks[chunk + 1].get(), bytesPerRow - firstPart);
  return tempRow;
}

// cacheFile is positioned just past the header. True when the slot holds the
// full pixel payload for this cache path afterward.
bool loadPxcSlot(uint64_t cacheHash, HalFile& cacheFile, uint16_t cachedWidth, uint16_t cachedHeight, int bytesPerRow,
                 const PageRenderCancellation* cancellation) {
  releasePxcSlot();
  if (bytesPerRow > PXC_MAX_BYTES_PER_ROW) {
    return false;
  }
  size_t remaining = (size_t)bytesPerRow * cachedHeight;
  const size_t chunkCount = (remaining + PXC_CHUNK_SIZE - 1) >> PXC_CHUNK_SHIFT;
  if (chunkCount == 0 || chunkCount > PXC_MAX_CHUNKS) {
    return false;
  }
  for (size_t i = 0; i < chunkCount; i++) {
    if (cancellation && cancellation->requested()) {
      releasePxcSlot();
      return false;
    }
    const size_t want = remaining < PXC_CHUNK_SIZE ? remaining : PXC_CHUNK_SIZE;
    if (ESP.getFreeHeap() < remaining + PXC_HEAP_RESERVE || ESP.getMaxAllocHeap() < want + PXC_MAX_ALLOC_RESERVE) {
      releasePxcSlot();
      return false;
    }
    pxcChunks[i] = makeUniqueNoThrow<uint8_t[]>(want);
    if (!pxcChunks[i] || cacheFile.read(pxcChunks[i].get(), want) != static_cast<int>(want)) {
      releasePxcSlot();
      return false;
    }
    remaining -= want;
  }
  pxcSlotHash = cacheHash;
  pxcSlotWidth = cachedWidth;
  pxcSlotHeight = cachedHeight;
  return true;
}

bool renderRowsFromPxcSlot(GfxRenderer& renderer, int x, int y, const PageRenderCancellation* cancellation) {
  const int bytesPerRow = (pxcSlotWidth + 3) / 4;
  uint8_t tempRow[PXC_MAX_BYTES_PER_ROW];

  DirectPixelWriter pw;
  pw.init(renderer);

  for (int row = 0; row < pxcSlotHeight; row++) {
    if ((row & 0x0f) == 0 && cancellation && cancellation->requested()) {
      return false;
    }
    const uint8_t* rowBuffer = pxcRowPtr((size_t)row * bytesPerRow, bytesPerRow, tempRow);
    pw.beginRow(y + row);
    int colStart, colEnd;
    pw.bandColRange(x, pxcSlotWidth, colStart, colEnd);
    for (int col = colStart; col < colEnd; col++) {
      const int byteIdx = col >> 2;            // col / 4
      const int bitShift = 6 - (col & 3) * 2;  // MSB first within byte
      const uint8_t pixelValue = (rowBuffer[byteIdx] >> bitShift) & 0x03;
      pw.writePixel(x + col, pixelValue);
    }
  }
  return true;
}

bool renderFromCache(GfxRenderer& renderer, const char* cachePath, int x, int y, int expectedWidth, int expectedHeight,
                     const PageRenderCancellation* cancellation) {
  // A later pass of the same page render: the payload is already in RAM, skip
  // the file entirely.
  const uint64_t cacheHash = imagePathHash(cachePath);
  if (pxcSlotHash == cacheHash && pxcSlotWidth != 0) {
    return renderRowsFromPxcSlot(renderer, x, y, cancellation);
  }

  HalFile cacheFile;
  if (!Storage.openFileForRead("IMG", cachePath, cacheFile)) {
    return false;
  }

  uint16_t cachedWidth, cachedHeight;
  if (!readValidCacheHeader(cacheFile, expectedWidth, expectedHeight, cachedWidth, cachedHeight)) {
    LOG_ERR("IMG", "Invalid image cache: %s", cachePath);
    return false;
  }

  // Use cached dimensions for rendering (they're the actual decoded size)
  expectedWidth = cachedWidth;
  expectedHeight = cachedHeight;

  LOG_DBG("IMG", "Loading from cache: %s (%dx%d)", cachePath, cachedWidth, cachedHeight);

  const int bytesPerRow = (cachedWidth + 3) / 4;  // 2 bits per pixel, 4 pixels per byte

  // First pass of a page render: try to pull the payload into the RAM slot so
  // the remaining ~12 passes skip SD entirely. Only an EMPTY slot is claimed:
  // the slot lives until the page render completes, so a populated slot with a
  // different hash means another image on this same page owns it. Evicting it
  // here would make 2+ image pages reload each other from SD on every pass
  // (all the SD traffic of streaming plus the slot alloc churn); instead later
  // images take the streaming path below, unchanged from pre-cache behavior.
  if (pxcSlotHash == 0 && loadPxcSlot(cacheHash, cacheFile, cachedWidth, cachedHeight, bytesPerRow, cancellation)) {
    if (!renderRowsFromPxcSlot(renderer, x, y, cancellation)) {
      return false;
    }
    LOG_DBG("IMG", "Cache render complete (payload now in RAM)");
    return true;
  }

  // Streaming fallback (slot didn't fit). A failed slot load may have consumed
  // part of the payload; rewind to just past the header.
  cacheFile.seek(4);

  // Read several rows per SD access. A one-row-per-read loop here means
  // cachedHeight (~728) tiny reads through the storage mutex + SdFat; batching
  // rows into a ~4KB buffer cuts that to ~20 reads per pass without holding the
  // whole image.
  int rowsPerRead = 4096 / bytesPerRow;
  if (rowsPerRead < 1) rowsPerRead = 1;
  if (rowsPerRead > cachedHeight) rowsPerRead = cachedHeight;
  uint8_t* readBuffer = (uint8_t*)malloc((size_t)rowsPerRead * bytesPerRow);
  if (!readBuffer) {
    // Fall back to a single-row buffer under memory pressure.
    rowsPerRead = 1;
    readBuffer = (uint8_t*)malloc(bytesPerRow);
  }
  if (!readBuffer) {
    LOG_ERR("IMG", "Failed to allocate row buffer");
    return false;
  }

  DirectPixelWriter pw;
  pw.init(renderer);

  int rowsInBuffer = 0;
  int bufferRow = 0;
  for (int row = 0; row < cachedHeight; row++) {
    if ((row & 0x0f) == 0 && cancellation && cancellation->requested()) {
      free(readBuffer);
      return false;
    }
    if (bufferRow >= rowsInBuffer) {
      const int toRead = (cachedHeight - row < rowsPerRead) ? (cachedHeight - row) : rowsPerRead;
      const size_t bytes = (size_t)toRead * bytesPerRow;
      if (cacheFile.read(readBuffer, bytes) != static_cast<int>(bytes)) {
        LOG_ERR("IMG", "Cache read error at row %d", row);
        free(readBuffer);
        return false;
      }
      rowsInBuffer = toRead;
      bufferRow = 0;
    }

    const uint8_t* rowBuffer = readBuffer + (size_t)bufferRow * bytesPerRow;
    bufferRow++;

    const int destY = y + row;
    pw.beginRow(destY);
    // On a grayscale strip pass only a narrow column window of the image is in
    // the active band; skip the rest instead of unpacking+clipping every pixel.
    int colStart, colEnd;
    pw.bandColRange(x, cachedWidth, colStart, colEnd);
    for (int col = colStart; col < colEnd; col++) {
      const int byteIdx = col >> 2;            // col / 4
      const int bitShift = 6 - (col & 3) * 2;  // MSB first within byte
      uint8_t pixelValue = (rowBuffer[byteIdx] >> bitShift) & 0x03;

      pw.writePixel(x + col, pixelValue);
    }
  }

  free(readBuffer);
  LOG_DBG("IMG", "Cache render complete");
  return true;
}

}  // namespace

bool ImageBlock::hasValidCache() const {
  char cachePath[kMaxPathLen + 4];
  size_t cachePathLen = 0;
  if (!makeCachePath(imagePath, cachePath, sizeof(cachePath) - 1, cachePathLen)) {
    return false;
  }
  cachePath[cachePathLen] = '\0';
  HalFile cacheFile;
  if (!Storage.openFileForRead("IMG", cachePath, cacheFile)) {
    return false;
  }

  uint16_t cachedWidth, cachedHeight;
  return readValidCacheHeader(cacheFile, width, height, cachedWidth, cachedHeight);
}

bool ImageBlock::needsDecode() const { return !hasValidCache(); }

bool ImageBlock::prepareSource(const PageRenderCancellation* cancellation) {
  if (srcPath == nullptr || srcPath[0] == '\0' || Storage.exists(imagePath)) {
    return true;
  }
  if (cancellation && cancellation->requested()) {
    return false;
  }

  LOG_DBG("IMG", "Lazy-extracting %s -> %s", srcPath, imagePath);
  if (!extractFn || !extractFn(extractCtx, srcPath, imagePath)) {
    if (cancellation && cancellation->requested()) {
      return false;
    }
    LOG_ERR("IMG", "Lazy extraction failed: %s", srcPath);
    return true;  // Render will show a placeholder, but page navigation remains available.
  }
  return !cancellation || !cancellation->requested();
}
void ImageBlock::clearSessionRenderFailures() { failedImageCount = 0; }

void ImageBlock::releaseRenderCache() { releasePxcSlot(); }

void ImageBlock::renderPlaceholder(GfxRenderer& renderer, const int x, const int y) const {
  renderer.fillRect(x, y, width, height, true);
  if (width > 2 && height > 2) {
    renderer.fillRect(x + 1, y + 1, width - 2, height - 2, false);
  }
}

bool ImageBlock::render(GfxRenderer& renderer, const int x, const int y, const PageRenderCancellation* cancellation) {
  // The font-prewarm scan pass only accumulates glyphs; an image contributes
  // none, and its DirectPixelWriter output bypasses the renderer's scan-mode
  // suppression, so it would otherwise do a full (discarded) cache render every
  // page view. Skip it here. The image still draws in the real BW/grayscale
  // passes; on first view this just moves the one-time decode to the BW pass.
  FontCacheManager* fcm = renderer.getFontCacheManager();
  if (fcm && fcm->isScanning()) return true;

  if (cancellation && cancellation->requested()) {
    return false;
  }

  LOG_DBG("IMG", "Rendering image at %d,%d: %s (%dx%d)", x, y, imagePath, width, height);

  // One reason line per skip so a device log classifies why an image stayed a placeholder.
  const auto logSkip = [&](const char* reason, const size_t need) {
    LOG_ERR("IMG", "decode skip reason=%s free=%u maxAlloc=%u need=%u src=%s", reason,
            static_cast<unsigned>(ESP.getFreeHeap()),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)), static_cast<unsigned>(need),
            imagePath);
  };

  const int screenWidth = renderer.getScreenWidth();
  const int screenHeight = renderer.getScreenHeight();

  // Bounds check render position using logical screen dimensions
  if (x < 0 || y < 0 || x + width > screenWidth || y + height > screenHeight) {
    LOG_ERR("IMG", "Invalid render position: (%d,%d) size (%dx%d) screen (%dx%d)", x, y, width, height, screenWidth,
            screenHeight);
    return true;
  }

  // Tiled grayscale (#2190): skip the whole image when it doesn't touch the
  // active band. The per-pixel writer already clips off-band pixels, but without
  // this each of the ~7 bands per plane re-ran the full cache load / pixel walk
  // and discarded the result — the dominant cost of AA on image pages. The check
  // is orientation-aware and returns true when no strip is active, so the BW
  // pass and non-tiled controllers render the image exactly as before.
  if (!renderer.glyphIntersectsStrip(x, y, x + width - 1, y + height - 1)) {
    return true;
  }

  if (imageFailedThisSession(imagePath)) {
    // Decode failures are often transient heap pressure from an adjacent SD-font
    // page. Do not permanently suppress retries for the rest of the reader session.
    // A later visit may have enough contiguous heap or an already-generated cache.
    LOG_DBG("IMG", "Retrying image after an earlier render failure: %s", imagePath);
  }

  // Try to render from cache first
  char cachePath[kMaxPathLen + 4];
  size_t cachePathLen = 0;
  makeCachePath(imagePath, cachePath, sizeof(cachePath) - 1, cachePathLen);
  cachePath[cachePathLen] = '\0';
  if (renderFromCache(renderer, cachePath, x, y, width, height, cancellation)) {
    clearRememberedImageFailure(imagePath);
    return true;  // Successfully rendered from cache
  }
  if (cancellation && cancellation->requested()) {
    return false;
  }

  // Normally prepareSource() extracts before framebuffer rendering while the
  // framebuffer is available as ZIP inflate scratch. Keep this fallback for
  // callers outside the reader; it may fail gracefully under low memory.
  if (!prepareSource(cancellation)) {
    return false;  // cancelled; no reason line
  }

  // No cache - need to decode the image
  // Check if image file exists
  HalFile file;
  if (!Storage.openFileForRead("IMG", imagePath, file)) {
    // The extracted source is absent: extraction failed or never ran (prepareSource keeps the
    // page navigable and the next render retries it). Distinct from a present-but-unreadable
    // cache, which logs reason=read.
    LOG_ERR("IMG", "Image file not found: %s", imagePath);
    logSkip("extract", 0);
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y);
    return true;
  }
  size_t fileSize = file.size();
  file.close();

  if (fileSize == 0) {
    LOG_ERR("IMG", "Image file is empty: %s", imagePath);
    logSkip("read", 0);
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y);
    return true;
  }

  LOG_DBG("IMG", "Decoding and caching: %s", imagePath);

  RenderConfig config;
  config.x = x;
  config.y = y;
  config.maxWidth = width;
  config.maxHeight = height;
  config.useGrayscale = true;
  config.useDithering = true;
  config.performanceMode = false;
  config.useExactDimensions = true;  // Use pre-calculated dimensions to avoid rounding mismatches
  config.cachePath = cachePath;      // Enable caching during decode
  config.cancellation = cancellation;

  ImageToFramebufferDecoder* decoder = ImageDecoderFactory::getDecoder(imagePath);
  if (!decoder) {
    LOG_ERR("IMG", "No decoder found for image: %s", imagePath);
    logSkip("other", 0);
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y);
    return true;
  }

  LOG_DBG("IMG", "Using %s decoder", decoder->getFormatName());

  // Decide before the decoder allocates: a decode that cannot fit only fragments the heap.
  // Free the rebuildable font cache and retry once (the reader clears it before image
  // extraction, but the page prewarm can repopulate it before this decode).
  const size_t need = decoder->requiredHeapBytes();
  const auto heapAllowsDecode = [need]() {
    return need == 0 || heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= need;
  };
  if (!heapAllowsDecode()) {
    if (auto* fcm = renderer.getFontCacheManager()) fcm->clearCache();
  }
  if (!heapAllowsDecode()) {
    logSkip("heap", need);
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y);
    return true;
  }

  if (cancellation && cancellation->requested()) {
    return false;
  }

  bool success = decoder->decodeToFramebuffer(imagePath, renderer, config);
  if (cancellation && cancellation->requested()) {
    return false;
  }
  if (!success) {
    LOG_ERR("IMG", "Failed to decode image: %s", imagePath);
    logSkip("other", need);
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y);
    return true;
  }

  clearRememberedImageFailure(imagePath);
  LOG_DBG("IMG", "Decode successful");
  return true;
}

bool ImageBlock::serialize(HalFile& file) {
  // Same wire format as serialization::writeString (uint32 length + bytes), written without
  // building a temporary std::string.
  const auto writePath = [&file](const char* path) {
    const uint32_t length = static_cast<uint32_t>(std::strlen(path));
    serialization::writePod(file, length);
    file.write(reinterpret_cast<const uint8_t*>(path), length);
  };
  writePath(imagePath);
  writePath(srcPath != nullptr ? srcPath : "");
  serialization::writePod(file, width);
  serialization::writePod(file, height);
  return true;
}

ImageBlock* ImageBlock::constructIn(void* storage) { return new (storage) ImageBlock(); }

ImageBlock* ImageBlock::constructIn(void* storage, const char* imagePath, const char* srcPath, const int16_t width,
                                    const int16_t height, PageElementArena& arena) {
  if (imagePath == nullptr || std::strlen(imagePath) >= kMaxPathLen) {
    return nullptr;
  }
  auto* block = new (storage) ImageBlock();
  std::strncpy(block->imagePath, imagePath, kMaxPathLen - 1);
  block->imagePath[kMaxPathLen - 1] = '\0';
  // The source href can be longer than the inline buffer; it lives in the page arena.
  if (srcPath != nullptr && srcPath[0] != '\0') {
    const size_t len = std::strlen(srcPath);
    void* memory = arena.take(len + 1, alignof(char));
    if (memory == nullptr) {
      block->~ImageBlock();
      return nullptr;
    }
    std::memcpy(memory, srcPath, len + 1);
    block->srcPath = static_cast<char*>(memory);
  }
  block->width = width;
  block->height = height;
  return block;
}

bool ImageBlock::deserializeInto(HalFile& file, ImageBlock& block, PageElementArena& arena) {
  // Read the length first and bound it, then fill the fixed buffer / arena directly: growing a
  // std::string here would go through the throwing operator new and abort the firmware when
  // the heap cannot serve the copy.
  uint32_t imageLen = 0;
  if (file.read(&imageLen, sizeof(imageLen)) != sizeof(imageLen)) {
    LOG_ERR("IMG", "Deserialization failed: truncated image path length");
    return false;
  }
  if (imageLen >= kMaxPathLen) {
    LOG_ERR("IMG", "Deserialization failed: image path length %u too large", static_cast<unsigned>(imageLen));
    return false;
  }
  if (imageLen > 0 && file.read(block.imagePath, imageLen) != static_cast<int32_t>(imageLen)) {
    LOG_ERR("IMG", "Deserialization failed: truncated image path");
    return false;
  }
  block.imagePath[imageLen] = '\0';

  uint32_t srcLen = 0;
  if (file.read(&srcLen, sizeof(srcLen)) != sizeof(srcLen)) {
    LOG_ERR("IMG", "Deserialization failed: truncated source path length");
    return false;
  }
  if (srcLen >= PageElementArena::kBlockBytes) {
    // Compare the length itself, not srcLen + 1: UINT32_MAX + 1 wraps to 0 and would let a
    // corrupt cache reserve zero bytes while still reading the full length.
    LOG_ERR("IMG", "Deserialization failed: source path length %u too large", static_cast<unsigned>(srcLen));
    return false;
  }
  if (srcLen > 0) {
    void* memory = arena.take(srcLen + 1, alignof(char));
    if (memory == nullptr) {
      LOG_ERR("IMG", "Deserialization failed: no arena space for the source path");
      return false;
    }
    if (file.read(memory, srcLen) != static_cast<int32_t>(srcLen)) {
      LOG_ERR("IMG", "Deserialization failed: truncated source path");
      return false;
    }
    static_cast<char*>(memory)[srcLen] = '\0';
    block.srcPath = static_cast<char*>(memory);
  }

  int16_t w = 0;
  int16_t h = 0;
  if (file.read(&w, sizeof(w)) != sizeof(w) || file.read(&h, sizeof(h)) != sizeof(h)) {
    LOG_ERR("IMG", "Deserialization failed: truncated dimensions");
    return false;
  }
  block.width = w;
  block.height = h;
  return true;
}

std::unique_ptr<ImageBlock> ImageBlock::deserialize(HalFile&) {
  // The page loader uses the arena path (PageImage::deserialize). A heap block cannot own the
  // arena-backed source href, so the legacy path is not supported.
  return nullptr;
}
