#include "SdCardFont.h"

#include <HalStorage.h>
#include <HeapInventory.h>
#include <Logging.h>
#include <Memory.h>
#include <OomSafeNet.h>
#include <Utf8.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <climits>
#include <cstring>
#include <memory>

#include "AdvanceBuffer.h"
#include "EpdFontFamily.h"
#include "SharedIntervals.h"
#include "SmallChunkArray.h"

static_assert(sizeof(EpdGlyph) == 16, "EpdGlyph must be 16 bytes to match .cpfont file layout");
static_assert(sizeof(EpdUnicodeInterval) == 12, "EpdUnicodeInterval must be 12 bytes to match .cpfont file layout");
static_assert(sizeof(EpdKernClassEntry) == 3, "EpdKernClassEntry must be 3 bytes to match .cpfont file layout");
static_assert(sizeof(EpdLigaturePair) == 8, "EpdLigaturePair must be 8 bytes to match .cpfont file layout");

namespace {

// FNV-1a hash for content-based font ID generation
constexpr uint32_t FNV_OFFSET = 2166136261u;
constexpr uint32_t FNV_PRIME = 16777619u;

uint32_t fnv1a(const uint8_t* data, size_t len, uint32_t hash = FNV_OFFSET) {
  for (size_t i = 0; i < len; i++) {
    hash ^= data[i];
    hash *= FNV_PRIME;
  }
  return hash;
}

// .cpfont magic bytes
constexpr char CPFONT_MAGIC[8] = {'C', 'P', 'F', 'O', 'N', 'T', '\0', '\0'};
// CPFONT_VERSION is defined as a #define in SdCardFont.h so it can be
// stringified into FONT_MANIFEST_URL.
constexpr uint32_t HEADER_SIZE = 32;
constexpr uint32_t STYLE_TOC_ENTRY_SIZE = 32;

// Helper to read little-endian values from byte buffer
inline uint16_t readU16(const uint8_t* p) { return p[0] | (p[1] << 8); }
inline int16_t readI16(const uint8_t* p) { return static_cast<int16_t>(p[0] | (p[1] << 8)); }
inline uint32_t readU32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24); }

// Walks a null-terminated UTF-8 string and appends each unique codepoint to
// codepoints[0..cpCount-1] via O(n²) dedup.  Returns true if the buffer
// reached maxCount (cap hit), false if all codepoints fit.
bool collectUniqueCodepoints(const char* text, uint32_t* codepoints, uint32_t& cpCount, uint32_t maxCount) {
  const unsigned char* p = reinterpret_cast<const unsigned char*>(text);
  while (*p) {
    uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    bool found = false;
    for (uint32_t i = 0; i < cpCount; i++) {
      if (codepoints[i] == cp) {
        found = true;
        break;
      }
    }
    if (!found) {
      if (cpCount >= maxCount) return true;
      codepoints[cpCount++] = cp;
    }
  }
  return false;
}

const char* asCStr(const std::string& s) { return s.c_str(); }
const char* asCStr(const char* s) { return s; }

// Walks NUL-terminated words inside a caller-owned arena by offset, so layout
// can hand hundreds of tokens to the advance scan without copying them.
class ArenaWordIterator {
 public:
  ArenaWordIterator(const char* arena, const uint32_t* offsets, uint32_t index = 0)
      : arena_(arena), offsets_(offsets), index_(index) {}
  const char* operator*() const { return arena_ + offsets_[index_]; }
  ArenaWordIterator& operator++() {
    ++index_;
    return *this;
  }
  bool operator!=(const ArenaWordIterator& other) const { return index_ != other.index_; }

 private:
  const char* arena_;
  const uint32_t* offsets_;
  uint32_t index_;
};

// Feeds a caller callback to buildAdvanceTableRange without materialising the words.
class SourceWordIterator {
 public:
  SourceWordIterator(SdCardFont::WordSourceFn source, void* ctx, uint32_t index = 0)
      : source_(source), ctx_(ctx), index_(index) {}
  const char* operator*() const { return source_(ctx_, index_); }
  SourceWordIterator& operator++() {
    ++index_;
    return *this;
  }
  bool operator!=(const SourceWordIterator& other) const { return index_ != other.index_; }

 private:
  SdCardFont::WordSourceFn source_;
  void* ctx_;
  uint32_t index_;
};

// resetStyleMiniData retention bounds (see the PerStyle comment in the header).
constexpr size_t MINI_RETAIN_MIN_FREE_HEAP = 40 * 1024;
constexpr uint8_t MINI_UNDERUSE_RUNS_BEFORE_FREE = 3;
// Above this size, the compact interval table becomes both expensive and
// vulnerable to heap fragmentation. A page-packed BMP coverage bitmap
// provides the same glyph-index mapping with one smaller allocation. Keep the
// always-resident coverage index separate from lazily allocated page bitmaps.
constexpr size_t BMP_INTERVAL_TABLE_MAX_BYTES = 4 * 1024;

// Keep-if-fits buffer reuse: only reallocate when the needed size exceeds the
// current capacity. Freeing + reallocating slightly different sizes every page
// turn punches non-coalescing holes in the heap (the freed block rarely fits the
// next page's need), eroding the largest contiguous block all session. With
// reuse, capacities converge on the book's max page after a few turns and page
// turns stop touching the allocator. Only three small instantiations exist
// (interval/glyph/byte arrays), so template bloat is negligible.
template <typename T, typename CapT>
bool ensureArrayCapacity(T*& buf, CapT& capacity, const uint32_t needed) {
  if (buf && capacity >= needed) return true;
  delete[] buf;
  buf = new (std::nothrow) T[needed > 0 ? needed : 1];
  capacity = buf ? static_cast<CapT>(needed) : 0;
  return buf != nullptr;
}

}  // namespace

SdCardFont::~SdCardFont() { freeAll(); }

// --- Per-style free/cleanup ---

void SdCardFont::freeStyleMiniData(PerStyle& s) {
  delete[] s.miniIntervals;
  s.miniIntervals = nullptr;
  delete[] s.miniGlyphs;
  s.miniGlyphs = nullptr;
  if (!s.miniBitmapUsesCoverageArena) delete[] s.miniBitmap;
  s.miniBitmap = nullptr;
  s.miniIntervalCount = 0;
  s.miniGlyphCount = 0;
  s.miniIntervalCapacity = 0;
  s.miniGlyphCapacity = 0;
  s.miniBitmapCapacity = 0;
  s.miniBitmapUsesCoverageArena = false;
  s.miniBitmapUsed = 0;
  s.miniUnderuseRuns = 0;
  // Return the block-chained bitmap storage too: clear() only drops the elements, so a low-heap
  // free must reset the array to hand the blocks back.
  s.miniBitmapChunks = decltype(s.miniBitmapChunks){};
  s.miniBitmapReady = false;
  freeStyleMiniKern(s);
  memset(&s.miniData, 0, sizeof(s.miniData));
  s.epdFont.data = &s.stubData;
}

void SdCardFont::resetStyleMiniData(PerStyle& s) {
  // Retention is a bet that the next scope needs similar data. Don't hold it
  // when the heap is tight: the arenas are rebuildable for one page's worth of
  // allocations, and this floor keeps retained fonts out of the way of section
  // builds and the render path's own floors.
  if (ESP.getFreeHeap() < MINI_RETAIN_MIN_FREE_HEAP) {
    freeStyleMiniData(s);
    return;
  }
  // Underuse hysteresis, on the bitmap arena (the dominant allocation): an
  // outlier page (e.g. three styles cramped together) would otherwise pin its
  // high-water arena for the rest of the book. Keep while the page used at
  // least 3/4 of capacity; release only after several consecutive rebuilds
  // below that, so alternating dense/sparse pages never thrash. Evaluated at
  // most once per rebuild (a scope both constructs and destructs through here,
  // and subset hits load nothing new to judge).
  if (s.miniHysteresisPending && !s.miniBitmapUsesCoverageArena && s.miniBitmapCapacity > 0 && s.miniBitmapUsed > 0) {
    s.miniHysteresisPending = false;
    if (s.miniBitmapUsed < s.miniBitmapCapacity - s.miniBitmapCapacity / 4) {
      if (++s.miniUnderuseRuns >= MINI_UNDERUSE_RUNS_BEFORE_FREE) {
        LOG_DBG("SDCF", "mini release (underuse): used=%u cap=%u", s.miniBitmapUsed, s.miniBitmapCapacity);
        freeStyleMiniData(s);
        return;
      }
    } else {
      s.miniUnderuseRuns = 0;
    }
  }
  // Data (intervals/glyphs/bitmaps/kern) deliberately survives the scope: the
  // next prewarm subset-checks against it, which is what lets the idle prewarm
  // of page N+1 serve the actual page turn with zero SD reads.
}

void SdCardFont::freeStyleKernLigatureData(PerStyle& s) {
  delete[] s.kernLeftClasses;
  s.kernLeftClasses = nullptr;
  delete[] s.kernRightClasses;
  s.kernRightClasses = nullptr;
  delete[] s.ligaturePairs;
  s.ligaturePairs = nullptr;
  s.kernLigLoaded = false;
}

void SdCardFont::freeStyleMiniKern(PerStyle& s) {
  delete[] s.miniKernLeftClasses;
  s.miniKernLeftClasses = nullptr;
  delete[] s.miniKernRightClasses;
  s.miniKernRightClasses = nullptr;
  delete[] s.miniKernMatrix;
  s.miniKernMatrix = nullptr;
  s.miniKernLeftEntryCount = 0;
  s.miniKernRightEntryCount = 0;
  s.miniKernLeftClassCount = 0;
  s.miniKernRightClassCount = 0;
  s.miniKernLeftCapacity = 0;
  s.miniKernRightCapacity = 0;
  s.miniKernMatrixCapacity = 0;
}

void SdCardFont::freeStyleAll(PerStyle& s) {
  freeStyleMiniData(s);
  // Interval tables are shared by content; only the last user frees the bytes.
  SharedIntervals::release(s.fullIntervals);
  s.fullIntervals = nullptr;
  SharedIntervals::release(s.bmpIntervals);
  s.bmpIntervals = nullptr;
  s.intervalsAreBmp16 = false;
  delete[] s.bmpCoverageData;
  s.bmpCoverageData = nullptr;
  s.bmpCoveragePageCount = 0;
  s.bmpMiniBitmapCapacity = 0;
  memset(s.bmpCoveredPages, 0, sizeof(s.bmpCoveredPages));
  s.intervalsAreBmpCoverage = false;
  freeStyleKernLigatureData(s);
  s.present = false;
}

// --- Global free/cleanup ---

void SdCardFont::freeAll() {
  residentFile_ = HalFile();
  delete[] advanceScratch_;
  advanceScratch_ = nullptr;
  advanceScratchCapacity_ = 0;
  clearOverflow();
  clearPersistentCache();
  for (auto& entry : metricsCache_) entry.valid = false;
  metricsCacheNext_ = 0;
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    freeStyleAll(styles_[i]);
  }
  styleCount_ = 0;
  contentHash_ = 0;
  loaded_ = false;
}

void SdCardFont::clearOverflow() {
  for (uint32_t i = 0; i < overflowCount_; i++) {
    delete[] overflow_[i].bitmap;
    overflow_[i].bitmap = nullptr;
    overflow_[i].codepoint = 0;
  }
  overflowCount_ = 0;
  overflowNext_ = 0;
  overflowOldest_ = 0;
  overflowBitmapBytes_ = 0;
}

bool SdCardFont::cancellationRequested(CancellationCallback isCancelled, const void* cancellationContext) {
  return isCancelled != nullptr && isCancelled(cancellationContext);
}

// --- Per-style kern/ligature ---

void SdCardFont::applyKernLigaturePointers(PerStyle& s, EpdFontData& data) const {
  // Kern data uses the per-page mini tables (renumbered class IDs). The full
  // kern matrix is never resident — see PerStyle::miniKernMatrix comment.
  data.kernLeftClasses = s.miniKernLeftClasses;
  data.kernRightClasses = s.miniKernRightClasses;
  data.kernMatrix = s.miniKernMatrix;
  data.kernLeftEntryCount = s.miniKernLeftEntryCount;
  data.kernRightEntryCount = s.miniKernRightEntryCount;
  data.kernLeftClassCount = s.miniKernLeftClassCount;
  data.kernRightClassCount = s.miniKernRightClassCount;
  // Ligatures are small (typically < 1KB) so they stay resident.
  data.ligaturePairs = s.ligaturePairs;
  data.ligaturePairCount = s.header.ligaturePairCount;
}

bool SdCardFont::loadStyleKernLigatureData(PerStyle& s) {
  const auto cancelled = [this] {
    if (!cancellationRequested(prewarmCancellationCallback_, prewarmCancellationContext_)) return false;
    prewarmCancelled_ = true;
    return true;
  };
  if (cancelled()) return false;
  if (s.kernLigLoaded) return true;
  bool hasKern = s.header.kernLeftEntryCount > 0;
  bool hasLig = s.header.ligaturePairCount > 0;
  if (!hasKern && !hasLig) {
    s.kernLigLoaded = true;
    return true;
  }

  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont for kern/lig: %s", filePath_);
    return false;
  }

  if (hasKern) {
    // Load only the small class-lookup tables (~3KB each). The full matrix
    // (~36KB contiguous for Literata) is built per-page from SD in
    // buildMiniKernMatrix().
    s.kernLeftClasses = new (std::nothrow) EpdKernClassEntry[s.header.kernLeftEntryCount];
    s.kernRightClasses = new (std::nothrow) EpdKernClassEntry[s.header.kernRightEntryCount];

    if (!s.kernLeftClasses || !s.kernRightClasses) {
      LOG_ERR("SDCF", "Failed to allocate kern classes (%u+%u bytes)", s.header.kernLeftEntryCount * 3u,
              s.header.kernRightEntryCount * 3u);
      freeStyleKernLigatureData(s);
      return false;
    }

    if (!file.seekSet(s.kernLeftFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek to kern data");
      freeStyleKernLigatureData(s);
      return false;
    }
    size_t leftSz = s.header.kernLeftEntryCount * sizeof(EpdKernClassEntry);
    size_t rightSz = s.header.kernRightEntryCount * sizeof(EpdKernClassEntry);
    if (file.read(reinterpret_cast<uint8_t*>(s.kernLeftClasses), leftSz) != static_cast<int>(leftSz) ||
        file.read(reinterpret_cast<uint8_t*>(s.kernRightClasses), rightSz) != static_cast<int>(rightSz)) {
      LOG_ERR("SDCF", "Failed to read kern classes");
      freeStyleKernLigatureData(s);
      return false;
    }
    if (cancelled()) {
      freeStyleKernLigatureData(s);
      return false;
    }
  }

  if (hasLig) {
    s.ligaturePairs = new (std::nothrow) EpdLigaturePair[s.header.ligaturePairCount];
    if (!s.ligaturePairs) {
      LOG_ERR("SDCF", "Failed to allocate ligature pairs");
      freeStyleKernLigatureData(s);
      return false;
    }
    if (!file.seekSet(s.ligatureFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek to ligature data");
      freeStyleKernLigatureData(s);
      return false;
    }
    size_t sz = s.header.ligaturePairCount * sizeof(EpdLigaturePair);
    if (file.read(reinterpret_cast<uint8_t*>(s.ligaturePairs), sz) != static_cast<int>(sz)) {
      LOG_ERR("SDCF", "Failed to read ligature pairs");
      freeStyleKernLigatureData(s);
      return false;
    }
    if (cancelled()) {
      freeStyleKernLigatureData(s);
      return false;
    }
  }

  s.kernLigLoaded = true;

  // Make ligatures visible to the stub (used when no mini data built yet).
  // Kern stays nullptr on the stub — it is only wired in miniData via
  // applyKernLigaturePointers() after buildMiniKernMatrix() runs.
  s.stubData.ligaturePairs = s.ligaturePairs;
  s.stubData.ligaturePairCount = s.header.ligaturePairCount;

  LOG_DBG("SDCF", "Kern classes + lig loaded: kernL=%u, kernR=%u, ligs=%u", s.header.kernLeftEntryCount,
          s.header.kernRightEntryCount, s.header.ligaturePairCount);
  return true;
}

// --- Per-page mini kern matrix ---

// Local copy of EpdFont.cpp's lookupKernClass (that one is file-static there).
// Returns the 1-based class ID for `cp`, or 0 if the codepoint has no kerning class.
static uint8_t miniLookupKernClass(const EpdKernClassEntry* entries, uint16_t count, uint32_t cp) {
  if (!entries || count == 0 || cp > 0xFFFF) return 0;
  const auto target = static_cast<uint16_t>(cp);
  const auto* end = entries + count;
  const auto it =
      std::lower_bound(entries, end, target, [](const EpdKernClassEntry& e, uint16_t v) { return e.codepoint < v; });
  return (it != end && it->codepoint == target) ? it->classId : 0;
}

// Build a small per-page kern matrix containing ONLY the (leftClass, rightClass)
// pairs reachable from codepoints in the current text. Class IDs are renumbered
// to a dense 1..N range so the resulting matrix is usedLeft × usedRight (typical
// Latin page: ~25×25 bytes) instead of the font's full ~180×200 (~36KB).
//
// Correctness: EpdFont::getKerning only touches `kernLeftClasses` /
// `kernRightClasses` / `kernMatrix` / the count fields — we swap all of them to
// the mini versions together in applyKernLigaturePointers, so a codepoint not
// on this page simply returns class 0 (no kerning), which was the pre-existing
// behavior for any codepoint outside the kern classes.
// Resolves one glyph's bytes inside the block-chained mini bitmap. A glyph that stays
// inside its block is returned in place; one that spans two blocks is copied into the
// per-style scratch (larger glyphs fall back to the overflow path, which reads from SD).
const uint8_t* SdCardFont::resolveChunkedBitmap(void* ctx, const uint32_t offset, const uint32_t length) {
  auto* style = static_cast<PerStyle*>(ctx);
  if (style == nullptr || length == 0) return nullptr;
  constexpr uint32_t kBlock = SmallChunkArray<uint8_t, 2048>::kElementsPerBlock;
  const uint32_t blockIndex = offset / kBlock;
  const uint32_t within = offset % kBlock;
  const uint8_t* const block = style->miniBitmapChunks.blockData(blockIndex);
  if (block == nullptr) return nullptr;
  if (within + length <= kBlock) return block + within;
  if (length > sizeof(style->miniBitmapScratch)) return nullptr;
  for (uint32_t i = 0; i < length; ++i) style->miniBitmapScratch[i] = style->miniBitmapChunks[offset + i];
  return style->miniBitmapScratch;
}

bool SdCardFont::buildMiniKernMatrix(PerStyle& s, const uint32_t* codepoints, uint32_t cpCount) {
  const auto cancelled = [this] {
    if (!cancellationRequested(prewarmCancellationCallback_, prewarmCancellationContext_)) return false;
    prewarmCancelled_ = true;
    return true;
  };
  if (cancelled()) return false;
  // No freeStyleMiniKern here: it zeroed the capacities, which forced the
  // ensureArrayCapacity calls below to reallocate every page and defeated the
  // buffer reuse. prewarmStyle is the only caller and the success path
  // overwrites the contents and all four counts, so keeping the buffers is
  // safe. The early returns zero the counts (buffers kept) so a page with no
  // applicable kern pairs kerns as none instead of through the previous
  // page's tables.
  const auto resetMiniKernCounts = [&s]() {
    s.miniKernLeftEntryCount = 0;
    s.miniKernRightEntryCount = 0;
    s.miniKernLeftClassCount = 0;
    s.miniKernRightClassCount = 0;
  };
  if (!s.kernLeftClasses || !s.kernRightClasses || s.header.kernLeftEntryCount == 0 ||
      s.header.kernRightEntryCount == 0) {
    resetMiniKernCounts();
    return true;  // font has no kern classes — nothing to build
  }

  // Step 1: mark used left/right classes via a 256-wide bitmap (class IDs are uint8_t).
  bool usedLeft[256] = {};
  bool usedRight[256] = {};
  for (uint32_t i = 0; i < cpCount; i++) {
    if ((i & 0x0Fu) == 0 && cancelled()) return false;
    uint8_t lc = miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, codepoints[i]);
    if (lc) usedLeft[lc] = true;
    uint8_t rc = miniLookupKernClass(s.kernRightClasses, s.header.kernRightEntryCount, codepoints[i]);
    if (rc) usedRight[rc] = true;
  }

  // Step 2: build renumber maps (oldClassId -> newClassId, 1-based) and
  // reverse maps (newClassId -> oldClassId) for the SD read step.
  uint8_t leftRenumber[256] = {};
  uint8_t rightRenumber[256] = {};
  uint8_t newToOldLeft[256] = {};
  uint8_t newToOldRight[256] = {};
  uint8_t numLeft = 0, numRight = 0;
  for (int i = 1; i < 256; i++) {
    if (usedLeft[i]) {
      numLeft++;
      leftRenumber[i] = numLeft;
      newToOldLeft[numLeft] = static_cast<uint8_t>(i);
    }
    if (usedRight[i]) {
      numRight++;
      rightRenumber[i] = numRight;
      newToOldRight[numRight] = static_cast<uint8_t>(i);
    }
  }
  if (numLeft == 0 || numRight == 0) {
    resetMiniKernCounts();
    return true;  // no kern pairs applicable on this page
  }

  // Step 3: count how many codepoint→classId entries the mini class tables need.
  // Each resident class table has one entry per kerned codepoint in the page.
  uint16_t miniLeftCount = 0;
  uint16_t miniRightCount = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    if ((i & 0x0Fu) == 0 && cancelled()) return false;
    if (miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, codepoints[i]) != 0) miniLeftCount++;
    if (miniLookupKernClass(s.kernRightClasses, s.header.kernRightEntryCount, codepoints[i]) != 0) miniRightCount++;
  }

  // Step 4: size the three mini buffers (reused across pages when they fit; the
  // per-page sizes vary by a few entries, which as free+realloc churn was punching
  // non-coalescing holes in the heap every page turn).
  const uint32_t matrixBytes = static_cast<uint32_t>(numLeft) * numRight;
  if (!ensureArrayCapacity(s.miniKernLeftClasses, s.miniKernLeftCapacity, miniLeftCount) ||
      !ensureArrayCapacity(s.miniKernRightClasses, s.miniKernRightCapacity, miniRightCount) ||
      !ensureArrayCapacity(s.miniKernMatrix, s.miniKernMatrixCapacity, matrixBytes)) {
    LOG_ERR("SDCF", "Failed to allocate mini kern (%u+%u+%u bytes)", miniLeftCount * 3u, miniRightCount * 3u,
            matrixBytes);
    freeStyleMiniKern(s);
    return false;
  }

  // Step 5: populate mini class tables. `codepoints` is already sorted (see
  // prewarm()) so the output is sorted by codepoint — required for binary
  // search in lookupKernClass during render.
  uint16_t lIdx = 0, rIdx = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    if ((i & 0x0Fu) == 0 && cancelled()) return false;
    uint32_t cp = codepoints[i];
    if (cp > 0xFFFF) continue;  // kern class entries are uint16_t
    uint8_t lc = miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, cp);
    if (lc) {
      s.miniKernLeftClasses[lIdx].codepoint = static_cast<uint16_t>(cp);
      s.miniKernLeftClasses[lIdx].classId = leftRenumber[lc];
      lIdx++;
    }
    uint8_t rc = miniLookupKernClass(s.kernRightClasses, s.header.kernRightEntryCount, cp);
    if (rc) {
      s.miniKernRightClasses[rIdx].codepoint = static_cast<uint16_t>(cp);
      s.miniKernRightClasses[rIdx].classId = rightRenumber[rc];
      rIdx++;
    }
  }

  // Step 6: read the full matrix's rows for each used left class, keep only
  // columns for used right classes. One SD seek + one read per used left class;
  // a row is kernRightClassCount bytes (~200 for Literata).
  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont for mini kern: %s", filePath_);
    freeStyleMiniKern(s);
    return false;
  }

  std::unique_ptr<int8_t[]> rowBuf(new (std::nothrow) int8_t[s.header.kernRightClassCount]);
  if (!rowBuf) {
    LOG_ERR("SDCF", "Failed to allocate row buffer (%u bytes)", s.header.kernRightClassCount);
    freeStyleMiniKern(s);
    return false;
  }

  for (uint16_t newL = 1; newL <= numLeft; newL++) {
    if (cancelled()) return false;
    const uint8_t oldL = newToOldLeft[newL];
    const uint32_t rowFileOff = s.kernMatrixFileOffset + (oldL - 1u) * s.header.kernRightClassCount;
    if (!file.seekSet(rowFileOff)) {
      LOG_ERR("SDCF", "Failed to seek to kern row %u", oldL);
      freeStyleMiniKern(s);
      return false;
    }
    if (file.read(reinterpret_cast<uint8_t*>(rowBuf.get()), s.header.kernRightClassCount) !=
        static_cast<int>(s.header.kernRightClassCount)) {
      LOG_ERR("SDCF", "Failed to read kern row %u", oldL);
      freeStyleMiniKern(s);
      return false;
    }
    int8_t* miniRow = s.miniKernMatrix + (newL - 1u) * numRight;
    for (uint16_t newR = 1; newR <= numRight; newR++) {
      miniRow[newR - 1] = rowBuf[newToOldRight[newR] - 1u];
    }
  }

  s.miniKernLeftEntryCount = lIdx;
  s.miniKernRightEntryCount = rIdx;
  s.miniKernLeftClassCount = numLeft;
  s.miniKernRightClassCount = numRight;

  LOG_DBG("SDCF", "Built mini kern: %u×%u matrix (%u bytes, full was %u×%u = %u bytes)", numLeft, numRight, matrixBytes,
          s.header.kernLeftClassCount, s.header.kernRightClassCount,
          static_cast<uint32_t>(s.header.kernLeftClassCount) * s.header.kernRightClassCount);
  return true;
}

// --- Glyph miss callback ---

void SdCardFont::applyGlyphMissCallback(uint8_t styleIdx) {
  overflowCtx_[styleIdx].self = this;
  overflowCtx_[styleIdx].styleIdx = styleIdx;

  auto& s = styles_[styleIdx];
  s.stubData.glyphMissHandler = &SdCardFont::onGlyphMiss;
  s.stubData.glyphMissCtx = &overflowCtx_[styleIdx];
  s.stubData.coverageHandler = &SdCardFont::onCoverageQuery;
}

bool SdCardFont::onCoverageQuery(void* ctx, const uint32_t codepoint) {
  const auto* octx = static_cast<OverflowContext*>(ctx);
  const PerStyle& s = octx->self->styles_[octx->styleIdx];
  if (!s.fullIntervals && !s.bmpIntervals && !s.intervalsAreBmpCoverage) return false;
  return octx->self->findGlobalGlyphIndex(s, codepoint) >= 0;
}

// --- Compute per-style file offsets from a base data offset ---

void SdCardFont::computeStyleFileOffsets(PerStyle& s, uint32_t baseOffset) {
  s.intervalsFileOffset = baseOffset;
  s.glyphsFileOffset = s.intervalsFileOffset + s.header.intervalCount * sizeof(EpdUnicodeInterval);
  s.kernLeftFileOffset = s.glyphsFileOffset + s.header.glyphCount * sizeof(EpdGlyph);
  s.kernRightFileOffset = s.kernLeftFileOffset + s.header.kernLeftEntryCount * sizeof(EpdKernClassEntry);
  s.kernMatrixFileOffset = s.kernRightFileOffset + s.header.kernRightEntryCount * sizeof(EpdKernClassEntry);
  s.ligatureFileOffset =
      s.kernMatrixFileOffset + static_cast<uint32_t>(s.header.kernLeftClassCount) * s.header.kernRightClassCount;
  s.bitmapFileOffset = s.ligatureFileOffset + s.header.ligaturePairCount * sizeof(EpdLigaturePair);
}

// --- Load ---

bool SdCardFont::load(const char* path) {
  freeAll();
  if (strlen(path) >= sizeof(filePath_)) {
    LOG_ERR("SDCF", "Path too long (%zu bytes, max %zu)", strlen(path), sizeof(filePath_) - 1);
    return false;
  }
  strncpy(filePath_, path, sizeof(filePath_) - 1);
  filePath_[sizeof(filePath_) - 1] = '\0';

  HalFile file;
  if (!Storage.openFileForRead("SDCF", path, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont: %s", path);
    return false;
  }

  // Read and validate global header
  uint8_t headerBuf[HEADER_SIZE];
  if (file.read(headerBuf, HEADER_SIZE) != HEADER_SIZE) {
    LOG_ERR("SDCF", "Failed to read header");
    return false;
  }

  if (memcmp(headerBuf, CPFONT_MAGIC, 8) != 0) {
    LOG_ERR("SDCF", "Invalid magic bytes");
    return false;
  }

  uint16_t fileVersion = readU16(headerBuf + 8);
  if (fileVersion != CPFONT_VERSION) {
    LOG_ERR("SDCF", "Unsupported version: %u (expected %u)", fileVersion, CPFONT_VERSION);
    return false;
  }

  // Begin content hash: accumulate global header
  uint32_t hash = fnv1a(headerBuf, HEADER_SIZE);

  bool is2Bit = (readU16(headerBuf + 10) & 1) != 0;

  uint8_t styleCount = headerBuf[12];
  if (styleCount == 0 || styleCount > MAX_STYLES) {
    LOG_ERR("SDCF", "Invalid style count: %u", styleCount);
    return false;
  }

  // Read style TOC
  for (uint8_t i = 0; i < styleCount; i++) {
    uint8_t tocBuf[STYLE_TOC_ENTRY_SIZE];
    if (file.read(tocBuf, STYLE_TOC_ENTRY_SIZE) != STYLE_TOC_ENTRY_SIZE) {
      LOG_ERR("SDCF", "Failed to read style TOC entry %u", i);
      freeAll();
      return false;
    }

    // Accumulate TOC entry into content hash
    hash = fnv1a(tocBuf, STYLE_TOC_ENTRY_SIZE, hash);

    uint8_t styleId = tocBuf[0];
    if (styleId >= MAX_STYLES) {
      LOG_ERR("SDCF", "Invalid styleId %u in TOC", styleId);
      file.close();
      freeAll();
      return false;
    }

    auto& s = styles_[styleId];
    s.present = true;
    s.header.intervalCount = readU32(tocBuf + 4);
    s.header.glyphCount = readU32(tocBuf + 8);
    s.header.advanceY = tocBuf[12];
    s.header.ascender = readI16(tocBuf + 13);
    s.header.descender = readI16(tocBuf + 15);
    s.header.kernLeftEntryCount = readU16(tocBuf + 17);
    s.header.kernRightEntryCount = readU16(tocBuf + 19);
    s.header.kernLeftClassCount = tocBuf[21];
    s.header.kernRightClassCount = tocBuf[22];
    s.header.ligaturePairCount = tocBuf[23];
    s.header.is2Bit = is2Bit;

    // Sanity-check counts to reject malformed files before allocating.
    // Kern class counts are uint8 (bounded by type). Entry counts are uint16
    // but in practice a sane font has far fewer than 4096 per-side kern entries.
    static constexpr uint32_t MAX_GLYPHS = 65536;
    static constexpr uint32_t MAX_INTERVALS = MAX_GLYPHS;
    static constexpr uint32_t MAX_KERN_ENTRIES = 4096;
    if (s.header.intervalCount > MAX_INTERVALS || s.header.glyphCount > MAX_GLYPHS ||
        s.header.intervalCount > s.header.glyphCount || s.header.kernLeftEntryCount > MAX_KERN_ENTRIES ||
        s.header.kernRightEntryCount > MAX_KERN_ENTRIES) {
      LOG_ERR("SDCF", "Style %u: unreasonable counts (iv=%u, gl=%u, kL=%u, kR=%u)", styleId, s.header.intervalCount,
              s.header.glyphCount, s.header.kernLeftEntryCount, s.header.kernRightEntryCount);
      file.close();
      freeAll();
      return false;
    }

    uint32_t dataOffset = readU32(tocBuf + 24);
    computeStyleFileOffsets(s, dataOffset);
  }

  styleCount_ = styleCount;
  contentHash_ = hash;

  // Load a RAM coverage index for each present style. Small BMP-only interval
  // tables use the compact 6-byte representation. Highly fragmented BMP fonts
  // use a page-packed coverage bitmap instead: rank within the bitmap is the
  // glyph index because validation below requires contiguous interval offsets.
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    auto& s = styles_[i];
    if (!s.present) continue;

    if (!file.seekSet(s.intervalsFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek to intervals for style %u", i);
      freeAll();
      return false;
    }

    // Validate interval contents before any later code (findGlobalGlyphIndex,
    // glyph reads) trusts them. A malformed file could otherwise drive
    // out-of-range glyph indices into bogus on-disk reads.
    bool canUseBmp16 = s.header.glyphCount <= UINT16_MAX;
    uint32_t expectedOffset = 0;
    uint32_t prevLast = 0;
    EpdUnicodeInterval iv{};
    for (uint32_t j = 0; j < s.header.intervalCount; ++j) {
      if (file.read(reinterpret_cast<uint8_t*>(&iv), sizeof(iv)) != sizeof(iv)) {
        LOG_ERR("SDCF", "Failed to read interval %u for style %u", j, i);
        freeAll();
        return false;
      }
      if (iv.first > iv.last) {
        LOG_ERR("SDCF", "Style %u: invalid interval %u (first 0x%lX > last 0x%lX)", i, j,
                static_cast<unsigned long>(iv.first), static_cast<unsigned long>(iv.last));
        file.close();
        freeAll();
        return false;
      }
      const uint32_t span = iv.last - iv.first + 1;
      const bool overlapsPrev = (j > 0 && iv.first <= prevLast);
      const bool spanTooBig = (span > s.header.glyphCount);
      const bool offsetMismatch = (iv.offset != expectedOffset);
      const bool offsetOverruns = (iv.offset > s.header.glyphCount - span);
      if (overlapsPrev || spanTooBig || offsetMismatch || offsetOverruns) {
        LOG_ERR("SDCF", "Style %u: invalid interval layout at %u (overlap=%d span=%u offMis=%d offOver=%d)", i, j,
                overlapsPrev, span, offsetMismatch, offsetOverruns);
        file.close();
        freeAll();
        return false;
      }
      if (iv.first > UINT16_MAX || iv.last > UINT16_MAX || iv.offset > UINT16_MAX) {
        canUseBmp16 = false;
      } else {
        const uint16_t firstPage = static_cast<uint16_t>(iv.first >> 8);
        const uint16_t lastPage = static_cast<uint16_t>(iv.last >> 8);
        for (uint16_t page = firstPage; page <= lastPage; ++page) {
          s.bmpCoveredPages[page / 32] |= 1u << (page % 32);
        }
      }
      expectedOffset += span;
      prevLast = iv.last;
    }

    if (!file.seekSet(s.intervalsFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek back to intervals for style %u", i);
      freeAll();
      return false;
    }

    const size_t compactIntervalBytes = s.header.intervalCount * sizeof(PerStyle::BmpInterval16);
    if (canUseBmp16 && compactIntervalBytes > BMP_INTERVAL_TABLE_MAX_BYTES) {
      for (uint16_t word = 0; word < PerStyle::BMP_PAGE_MAP_WORDS; ++word) {
        s.bmpCoveragePageCount += static_cast<uint16_t>(__builtin_popcount(s.bmpCoveredPages[word]));
      }
      const size_t coverageWordCount = s.bmpCoveragePageCount * PerStyle::BMP_WORDS_PER_PAGE;
      const size_t offsetWordCount = (s.bmpCoveragePageCount + 1) / 2;
      const size_t indexWordCount = coverageWordCount + offsetWordCount;
      // UI fallbacks normally use on-demand glyphs and never prewarm a page.
      // Do not pin an unused bitmap arena beside the permanent coverage index;
      // prewarmStyle() allocates a right-sized reusable bitmap only when needed.
      s.bmpMiniBitmapCapacity = 0;
      s.bmpCoverageData = new (std::nothrow) uint32_t[indexWordCount]();
      if (!s.bmpCoverageData) {
        LOG_ERR("SDCF", "Failed to allocate BMP coverage for style %u", i);
        s.bmpMiniBitmapCapacity = 0;
        freeAll();
        return false;
      }
      auto* pageGlyphOffsets = reinterpret_cast<uint16_t*>(s.bmpCoverageData + coverageWordCount);
      uint8_t pageSlots[PerStyle::BMP_PAGE_COUNT];
      memset(pageSlots, 0xFF, sizeof(pageSlots));
      uint16_t nextSlot = 0;
      for (uint16_t page = 0; page < PerStyle::BMP_PAGE_COUNT; ++page) {
        if ((s.bmpCoveredPages[page / 32] & (1u << (page % 32))) != 0) {
          pageSlots[page] = static_cast<uint8_t>(nextSlot++);
        }
      }

      for (uint32_t j = 0; j < s.header.intervalCount; ++j) {
        if (file.read(reinterpret_cast<uint8_t*>(&iv), sizeof(iv)) != sizeof(iv)) {
          LOG_ERR("SDCF", "Failed to read bitmap interval %u for style %u", j, i);
          freeAll();
          return false;
        }
        const uint16_t first = static_cast<uint16_t>(iv.first);
        const uint16_t last = static_cast<uint16_t>(iv.last);
        for (uint32_t cp = first; cp <= last; ++cp) {
          const uint16_t page = static_cast<uint16_t>(cp >> 8);
          const uint16_t bitInPage = static_cast<uint16_t>(cp & 0xFFu);
          const uint16_t wordIndex = pageSlots[page] * PerStyle::BMP_WORDS_PER_PAGE + bitInPage / 32;
          s.bmpCoverageData[wordIndex] |= 1u << (bitInPage % 32);
        }
      }

      uint32_t glyphOffset = 0;
      for (uint16_t slot = 0; slot < s.bmpCoveragePageCount; ++slot) {
        pageGlyphOffsets[slot] = static_cast<uint16_t>(glyphOffset);
        const uint16_t firstWord = slot * PerStyle::BMP_WORDS_PER_PAGE;
        for (uint16_t word = 0; word < PerStyle::BMP_WORDS_PER_PAGE; ++word) {
          glyphOffset += static_cast<uint32_t>(__builtin_popcount(s.bmpCoverageData[firstWord + word]));
        }
      }
      if (glyphOffset != s.header.glyphCount) {
        LOG_ERR("SDCF", "Style %u: BMP coverage count mismatch (%u != %u)", i, glyphOffset, s.header.glyphCount);
        freeAll();
        return false;
      }
      s.intervalsAreBmpCoverage = true;
    } else if (canUseBmp16) {
      // Read the compact table into a temporary, then hand it to the content-matched pool:
      // the 8/10/12 pt faces of one family share a single copy instead of three.
      std::unique_ptr<PerStyle::BmpInterval16[]> staging(new (std::nothrow)
                                                             PerStyle::BmpInterval16[s.header.intervalCount]);
      if (!staging) {
        LOG_ERR("SDCF", "Failed to allocate compact intervals for style %u", i);
        freeAll();
        return false;
      }
      for (uint32_t j = 0; j < s.header.intervalCount; ++j) {
        if (file.read(reinterpret_cast<uint8_t*>(&iv), sizeof(iv)) != sizeof(iv)) {
          LOG_ERR("SDCF", "Failed to read compact interval %u for style %u", j, i);
          freeAll();
          return false;
        }
        staging[j] = {static_cast<uint16_t>(iv.first), static_cast<uint16_t>(iv.last),
                      static_cast<uint16_t>(iv.offset)};
      }
      // Hand the filled buffer straight to the pool: no copy unless an identical table is
      // already shared, in which case the pool returns its copy and we free ours.
      PerStyle::BmpInterval16* ownedBmp = staging.release();
      const void* sharedBmp = SharedIntervals::adopt(SharedIntervals::Kind::Bmp, s.header.intervalCount, ownedBmp,
                                                     sizeof(PerStyle::BmpInterval16),
                                                     &SharedIntervals::typedDelete<PerStyle::BmpInterval16>);
      if (sharedBmp != ownedBmp) delete[] ownedBmp;
      s.bmpIntervals = const_cast<PerStyle::BmpInterval16*>(static_cast<const PerStyle::BmpInterval16*>(sharedBmp));
      if (!s.bmpIntervals) {
        LOG_ERR("SDCF", "Failed to share compact intervals for style %u", i);
        freeAll();
        return false;
      }
      s.intervalsAreBmp16 = true;
    } else {
      std::unique_ptr<EpdUnicodeInterval[]> staging(new (std::nothrow) EpdUnicodeInterval[s.header.intervalCount]);
      if (!staging) {
        LOG_ERR("SDCF", "Failed to allocate %u intervals for style %u", s.header.intervalCount, i);
        freeAll();
        return false;
      }
      size_t intervalsBytes = s.header.intervalCount * sizeof(EpdUnicodeInterval);
      if (file.read(reinterpret_cast<uint8_t*>(staging.get()), intervalsBytes) != static_cast<int>(intervalsBytes)) {
        LOG_ERR("SDCF", "Failed to read intervals for style %u", i);
        freeAll();
        return false;
      }
      EpdUnicodeInterval* ownedFull = staging.release();
      const void* sharedFull =
          SharedIntervals::adopt(SharedIntervals::Kind::Full, s.header.intervalCount, ownedFull,
                                 sizeof(EpdUnicodeInterval), &SharedIntervals::typedDelete<EpdUnicodeInterval>);
      if (sharedFull != ownedFull) delete[] ownedFull;
      s.fullIntervals = const_cast<EpdUnicodeInterval*>(static_cast<const EpdUnicodeInterval*>(sharedFull));
      if (!s.fullIntervals) {
        LOG_ERR("SDCF", "Failed to share %u intervals for style %u", s.header.intervalCount, i);
        freeAll();
        return false;
      }
    }

    // Initialize stub data
    memset(&s.stubData, 0, sizeof(s.stubData));
    s.stubData.advanceY = s.header.advanceY;
    s.stubData.ascender = s.header.ascender;
    s.stubData.descender = s.header.descender;
    s.stubData.is2Bit = s.header.is2Bit;

    s.epdFont.data = &s.stubData;
    applyGlyphMissCallback(i);
  }

  loaded_ = true;

  // Keep the handle resident: the glyph overflow path reads from it instead of opening a
  // file per miss (the throwing handle allocation aborted at maxAlloc=36).
  if (!residentFile_.isOpen() && !Storage.openFileForRead("SDCF", filePath_, residentFile_)) {
    LOG_ERR("SDCF", "Resident .cpfont handle unavailable: %s", filePath_);
    residentFile_ = HalFile();
  }

  LOG_DBG("SDCF", "Loaded: %s (v%u, %u styles)", path, CPFONT_VERSION, styleCount_);
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!styles_[i].present) continue;
    const auto& h = styles_[i].header;
    LOG_DBG("SDCF", "  style[%u]: %u intervals, %u glyphs, advY=%u, asc=%d, desc=%d, kernL=%u, kernR=%u, ligs=%u", i,
            h.intervalCount, h.glyphCount, h.advanceY, h.ascender, h.descender, h.kernLeftEntryCount,
            h.kernRightEntryCount, h.ligaturePairCount);
  }
  return true;
}

// --- Codepoint lookup ---

uint32_t SdCardFont::overflowBitmapBudget() const {
  const size_t freeHeap = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  if (freeHeap <= OVERFLOW_LOW_HEAP_RESERVE_BYTES) return 0;
  return std::min<uint32_t>(OVERFLOW_BITMAP_BUDGET_BYTES,
                            static_cast<uint32_t>(freeHeap - OVERFLOW_LOW_HEAP_RESERVE_BYTES));
}

int32_t SdCardFont::findGlobalGlyphIndex(const PerStyle& s, uint32_t codepoint) const {
  if (s.intervalsAreBmpCoverage) {
    if (codepoint > UINT16_MAX) return -1;
    const uint16_t bmpCodepoint = static_cast<uint16_t>(codepoint);
    const uint16_t page = bmpCodepoint >> 8;
    const uint16_t pageWord = page / 32;
    const uint32_t pageMask = 1u << (page % 32);
    if ((s.bmpCoveredPages[pageWord] & pageMask) == 0) return -1;

    uint16_t pageSlot = 0;
    for (uint16_t word = 0; word < pageWord; ++word) {
      pageSlot += static_cast<uint16_t>(__builtin_popcount(s.bmpCoveredPages[word]));
    }
    pageSlot += static_cast<uint16_t>(__builtin_popcount(s.bmpCoveredPages[pageWord] & (pageMask - 1u)));

    const uint16_t bitInPage = bmpCodepoint & 0xFFu;
    const uint16_t firstWord = pageSlot * PerStyle::BMP_WORDS_PER_PAGE;
    const uint16_t targetWord = bitInPage / 32;
    const uint32_t targetMask = 1u << (bitInPage % 32);
    if ((s.bmpCoverageData[firstWord + targetWord] & targetMask) == 0) return -1;

    const size_t coverageWordCount = s.bmpCoveragePageCount * PerStyle::BMP_WORDS_PER_PAGE;
    const auto* pageGlyphOffsets = reinterpret_cast<const uint16_t*>(s.bmpCoverageData + coverageWordCount);
    uint32_t glyphIndex = pageGlyphOffsets[pageSlot];
    for (uint16_t word = 0; word < targetWord; ++word) {
      glyphIndex += static_cast<uint32_t>(__builtin_popcount(s.bmpCoverageData[firstWord + word]));
    }
    const uint32_t precedingMask = targetMask - 1u;
    glyphIndex += static_cast<uint32_t>(__builtin_popcount(s.bmpCoverageData[firstWord + targetWord] & precedingMask));
    return static_cast<int32_t>(glyphIndex);
  }

  int left = 0;
  int right = static_cast<int>(s.header.intervalCount) - 1;
  while (left <= right) {
    int mid = left + (right - left) / 2;
    const uint32_t first = s.intervalsAreBmp16 ? s.bmpIntervals[mid].first : s.fullIntervals[mid].first;
    const uint32_t last = s.intervalsAreBmp16 ? s.bmpIntervals[mid].last : s.fullIntervals[mid].last;
    if (codepoint < first) {
      right = mid - 1;
    } else if (codepoint > last) {
      left = mid + 1;
    } else {
      const uint32_t offset = s.intervalsAreBmp16 ? s.bmpIntervals[mid].offset : s.fullIntervals[mid].offset;
      return static_cast<int32_t>(offset + (codepoint - first));
    }
  }
  return -1;
}

// --- Prewarm ---

int SdCardFont::prewarm(const char* utf8Text, uint8_t styleMask, bool metadataOnly, CancellationCallback isCancelled,
                        const void* cancellationContext) {
  if (!loaded_) return -1;
  if (cancellationRequested(isCancelled, cancellationContext)) {
    LOG_INF("PW", "fail reason=timeout need=0 maxAlloc=%u free=%u glyphs=0",
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)));
    LOG_INF("PW", "fail reason=timeout need=0 maxAlloc=%u free=%u glyphs=0",
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)));
    return PREWARM_CANCELLED;
  }
  styleMask = resolveStyleMask(styleMask);
  if (styleMask == 0) return 0;

  unsigned long startMs = millis();

  // Step 1: Extract unique codepoints from UTF-8 text (shared across all styles).
  // Dedup uses O(n^2) linear scan — worst case is MAX_PAGE_GLYPHS (512) unique codepoints
  // = ~131K comparisons, but in practice pages contain far fewer unique codepoints so the
  // actual cost is much lower. This is dwarfed by SD I/O that follows. Alternatives (hash
  // set, bitmap) exceed the 256-byte stack limit or add template bloat.
  // Heap-allocated because the stack limit is below 256 bytes. Size this to the
  // actual input instead of always reserving 2KB: font previews run after a
  // network transfer, where total free heap is sufficient but fragmentation
  // can leave the largest block slightly below 2KB.
  uint32_t textCodepointCount = 0;
  const unsigned char* countPtr = reinterpret_cast<const unsigned char*>(utf8Text);
  while (*countPtr && textCodepointCount < MAX_PAGE_GLYPHS) {
    if ((*countPtr & 0xC0) != 0x80) textCodepointCount++;
    countPtr++;
  }
  uint32_t possibleLigatureOutputs = 0;
  if (!metadataOnly) {
    for (uint8_t si = 0; si < MAX_STYLES; si++) {
      if ((styleMask & (1 << si)) && styles_[si].present) {
        possibleLigatureOutputs += styles_[si].header.ligaturePairCount;
      }
    }
  }
  const uint32_t codepointCapacity =
      std::min<uint32_t>(MAX_PAGE_GLYPHS, textCodepointCount + 1 + possibleLigatureOutputs);
  // The font already owns a codepoint scratch buffer (advanceScratch_, taken once with a
  // size the heap allowed). Reuse it when it is big enough: a fresh 1 KiB request here was
  // failing on the drained heaps and turning every page into the slow overflow path.
  uint32_t* codepointBuffer = nullptr;
  std::unique_ptr<uint32_t[]> codepointsOwned;
  if (advanceScratch_ != nullptr && advanceScratchCapacity_ >= codepointCapacity) {
    codepointBuffer = advanceScratch_;
  } else {
    codepointsOwned.reset(new (std::nothrow) uint32_t[codepointCapacity > 0 ? codepointCapacity : 1]);
    if (!codepointsOwned) {
      LOG_ERR("SDCF", "Failed to allocate codepoint buffer (%u bytes)", codepointCapacity * sizeof(uint32_t));
      return PREWARM_FAILED;
    }
    codepointBuffer = codepointsOwned.get();
  }
  uint32_t* const codepoints = codepointBuffer;
  uint32_t cpCount = 0;

  const unsigned char* p = reinterpret_cast<const unsigned char*>(utf8Text);
  while (*p && cpCount < codepointCapacity) {
    if ((cpCount & 0x0Fu) == 0 && cancellationRequested(isCancelled, cancellationContext)) {
      LOG_INF("PW", "fail reason=timeout need=0 maxAlloc=%u free=%u glyphs=0",
              static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)),
              static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)));
      return PREWARM_CANCELLED;
    }
    uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;

    bool found = false;
    for (uint32_t i = 0; i < cpCount; i++) {
      if (codepoints[i] == cp) {
        found = true;
        break;
      }
    }
    if (!found) {
      codepoints[cpCount++] = cp;
    }
  }

  const int result =
      prewarm(codepoints, cpCount, codepointCapacity, styleMask, metadataOnly, isCancelled, cancellationContext);
  if (result >= 0) stats_.prewarmTotalMs = millis() - startMs;
  return result;
}

int SdCardFont::prewarm(uint32_t* codepoints, uint32_t cpCount, uint32_t codepointCapacity, uint8_t styleMask,
                        bool metadataOnly, CancellationCallback isCancelled, const void* cancellationContext) {
  if (!loaded_ || !codepoints || !codepointCapacity || cpCount > codepointCapacity ||
      codepointCapacity > MAX_PAGE_GLYPHS) {
    LOG_ERR("PW", "prewarm exit reason=args glyphs=%u cap=%u loaded=%d", static_cast<unsigned>(cpCount),
            static_cast<unsigned>(codepointCapacity), loaded_ ? 1 : 0);
    return PREWARM_FAILED;
  }
  // Prewarm allocates a glyph arena plus kern tables. Under a drained heap the storage
  // layer's own allocations can throw, which aborts a -fno-exceptions build, so refuse
  // up front: the caller falls back to per-glyph overflow rendering.
  // Admission is sized from what prewarm actually allocates in one piece: the per-style
  // mapping array (8 B/slot) plus the read-order array (4 B/slot) and a little slack. The
  // old flat 4 KiB gate refused heaps that could satisfy this comfortably (maxAlloc
  // 1.1-3.2 KiB with 2-7.8 KiB free), pushing every page onto the slow overflow path.
  const size_t maxBlock = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  // One 512 B block for the mapping/read-order chunk chain plus a small header margin.
  const size_t prewarmNeed = 512 + 64;
  if (maxBlock < prewarmNeed) {
    LOG_ERR("PW", "fail reason=alloc need=%u maxAlloc=%u free=%u glyphs=%u", static_cast<unsigned>(prewarmNeed),
            static_cast<unsigned>(maxBlock), static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
            static_cast<unsigned>(cpCount));
    return PREWARM_FAILED;  // logged above with the real need
  }
  if (cancellationRequested(isCancelled, cancellationContext)) {
    LOG_INF("PW", "fail reason=timeout need=0 maxAlloc=%u free=%u glyphs=0",
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)));
    return PREWARM_CANCELLED;
  }
  styleMask = resolveStyleMask(styleMask);
  if (styleMask == 0) return 0;

  const unsigned long startMs = millis();
  prewarmCancelled_ = false;
  prewarmCancellationCallback_ = isCancelled;
  prewarmCancellationContext_ = cancellationContext;
  const auto finish = [this](const int result) {
    prewarmCancellationCallback_ = nullptr;
    prewarmCancellationContext_ = nullptr;
    prewarmCancelled_ = false;
    return result;
  };

  // Always include the replacement character
  {
    bool hasReplacement = false;
    for (uint32_t i = 0; i < cpCount; i++) {
      if (codepoints[i] == REPLACEMENT_GLYPH) {
        hasReplacement = true;
        break;
      }
    }
    if (!hasReplacement && cpCount < codepointCapacity) {
      codepoints[cpCount++] = REPLACEMENT_GLYPH;
    }
  }

  // Add ligature output codepoints from all styles being prewarmed.
  // Skip during metadata-only prewarm (layout measurement) to avoid loading
  // kern/lig data for all styles upfront (~22KB per style). Kern/lig is
  // loaded per-style in prewarmStyle() during the full render prewarm instead.
  if (!metadataOnly) {
    for (uint8_t si = 0; si < MAX_STYLES; si++) {
      if (cancellationRequested(isCancelled, cancellationContext)) return finish(PREWARM_CANCELLED);
      if (!(styleMask & (1 << si)) || !styles_[si].present) continue;
      auto& s = styles_[si];

      loadStyleKernLigatureData(s);
      if (prewarmCancelled_) return finish(PREWARM_CANCELLED);
      if (s.ligaturePairs && s.header.ligaturePairCount > 0) {
        for (uint8_t li = 0; li < s.header.ligaturePairCount && cpCount < codepointCapacity; li++) {
          if ((li & 0x0Fu) == 0 && cancellationRequested(isCancelled, cancellationContext)) {
            return finish(PREWARM_CANCELLED);
          }
          uint32_t leftCp = s.ligaturePairs[li].pair >> 16;
          uint32_t rightCp = s.ligaturePairs[li].pair & 0xFFFF;
          uint32_t outCp = s.ligaturePairs[li].ligatureCp;

          bool hasLeft = false, hasRight = false;
          for (uint32_t i = 0; i < cpCount; i++) {
            if (codepoints[i] == leftCp) hasLeft = true;
            if (codepoints[i] == rightCp) hasRight = true;
            if (hasLeft && hasRight) break;
          }
          if (!hasLeft || !hasRight) continue;

          bool hasOut = false;
          for (uint32_t i = 0; i < cpCount; i++) {
            if (codepoints[i] == outCp) {
              hasOut = true;
              break;
            }
          }
          if (!hasOut) {
            codepoints[cpCount++] = outCp;
          }
        }
      }
    }
  }

  // Sort codepoints for ordered interval building
  std::sort(codepoints, codepoints + cpCount);

  // Prewarm each requested style
  int totalMissed = 0;
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (cancellationRequested(isCancelled, cancellationContext)) return finish(PREWARM_CANCELLED);
    if (!(styleMask & (1 << si)) || !styles_[si].present) continue;
    const int styleResult = prewarmStyle(si, codepoints, cpCount, metadataOnly);
    if (prewarmCancelled_) return finish(PREWARM_CANCELLED);
    if (styleResult < 0) {
      // The per-style failure already logged its own [SDCF] line; name it here too so the
      // [PW] stream alone shows which style ended the prewarm.
      LOG_ERR("PW", "prewarm exit reason=style-failed style=%u maxAlloc=%u free=%u glyphs=%u",
              static_cast<unsigned>(si), static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)),
              static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)), static_cast<unsigned>(cpCount));
      return finish(PREWARM_FAILED);
    }
    totalMissed += styleResult;
  }

  stats_.prewarmTotalMs = millis() - startMs;
  return finish(totalMissed);
}

int SdCardFont::prewarmStyle(uint8_t styleIdx, const uint32_t* codepoints, uint32_t cpCount, bool metadataOnly) {
  auto& s = styles_[styleIdx];
  const auto cancel = [&s, this] {
    freeStyleMiniData(s);
    prewarmCancelled_ = true;
    return 0;
  };
  const auto cancelled = [this] {
    return cancellationRequested(prewarmCancellationCallback_, prewarmCancellationContext_);
  };
  if (cancelled()) return cancel();

  // Idle-prewarm hit: mini data persists across PrewarmScopes (resetStyleMiniData
  // keeps it), so when the previous scope -- typically the idle prewarm of this
  // exact page -- already loaded every requested codepoint the font covers, this
  // page needs zero SD reads. A mini built metadata-only cannot serve a full
  // request (no bitmaps). Any uncovered codepoint falls through to the rebuild.
  if (s.miniGlyphCount > 0 && !(s.miniMetadataOnly && !metadataOnly)) {
    bool covered = true;
    int missedInMini = 0;
    for (uint32_t i = 0; i < cpCount && covered; i++) {
      if ((i & 0x0Fu) == 0 && cancelled()) return cancel();
      const uint32_t cp = codepoints[i];
      bool inMini = false;
      for (uint32_t iv = 0; iv < s.miniIntervalCount; iv++) {
        if (cp < s.miniIntervals[iv].first) break;  // intervals sorted ascending
        if (cp <= s.miniIntervals[iv].last) {
          inMini = true;
          break;
        }
      }
      if (inMini) continue;
      if (findGlobalGlyphIndex(s, cp) < 0) {
        missedInMini++;  // not in font coverage: the rebuild couldn't load it either
      } else {
        covered = false;
      }
    }
    if (covered) {
      return missedInMini;
    }
  }

  // Map codepoints to global glyph indices for this style
  struct CpGlyphMapping {
    uint32_t codepoint;
    int32_t globalIndex;
  };
  // Both working arrays are block-chained: on the drained heaps seen on device a flat
  // 1.4-1.7 KB request fails while 512 B blocks still fit. Raised here so every early
  // return frees them automatically.
  SmallChunkArray<CpGlyphMapping, 512> mappings;
  if (!mappings.resize(cpCount)) {
    LOG_ERR("SDCF", "Failed to allocate mapping array for style %u", styleIdx);
    return PREWARM_FAILED;
  }

  uint32_t validCount = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    if ((i & 0x0Fu) == 0 && cancelled()) {
      return cancel();
    }
    int32_t idx = findGlobalGlyphIndex(s, codepoints[i]);
    if (idx >= 0) {
      mappings[validCount].codepoint = codepoints[i];
      mappings[validCount].globalIndex = idx;
      validCount++;
    }
  }
  int missed = static_cast<int>(cpCount - validCount);

  if (validCount == 0) {
    freeStyleMiniData(s);
    s.epdFont.data = &s.stubData;
    return missed;
  }

  // Build mini intervals from sorted codepoints. Reset counts and fall back to the
  // stub until the rebuild completes, but KEEP the existing buffers (keep-if-fits
  // reuse) — the free-and-realloc-per-page pattern here was a primary fragmenter.
  s.miniIntervalCount = 0;
  s.miniGlyphCount = 0;
  s.miniKernLeftEntryCount = 0;
  s.miniKernRightEntryCount = 0;
  s.miniKernLeftClassCount = 0;
  s.miniKernRightClassCount = 0;
  memset(&s.miniData, 0, sizeof(s.miniData));
  s.epdFont.data = &s.stubData;

  // The interval and glyph tables are contiguous arrays, so the number of glyphs one
  // prewarm can hold is bounded by the largest free block, not by the free total. Rather
  // than fail the whole style (and fall back to per-glyph SD reads for every glyph), keep
  // the glyphs that fit and let the rest come from the overflow path.
  {
    const size_t perGlyphBytes = sizeof(EpdUnicodeInterval) + sizeof(EpdGlyph);
    const size_t maxBlock = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    const size_t headroom = maxBlock > 1024 ? 1024 : maxBlock / 4;
    const uint32_t maxGlyphs = static_cast<uint32_t>((maxBlock > headroom ? maxBlock - headroom : 0) / perGlyphBytes);
    if (maxGlyphs > 0 && validCount > maxGlyphs) {
      LOG_INF("PW", "mini capped glyphs=%u of %u maxAlloc=%u style=%u", static_cast<unsigned>(maxGlyphs),
              static_cast<unsigned>(validCount), static_cast<unsigned>(maxBlock), static_cast<unsigned>(styleIdx));
      validCount = maxGlyphs;
      s.miniGlyphCount = 0;
    } else if (maxGlyphs == 0) {
      LOG_ERR("SDCF", "Failed to allocate mini intervals for style %u (no headroom)", styleIdx);
      return PREWARM_FAILED;
    }
  }

  if (!ensureArrayCapacity(s.miniIntervals, s.miniIntervalCapacity, validCount)) {
    LOG_ERR("SDCF", "Failed to allocate mini intervals for style %u", styleIdx);
    return PREWARM_FAILED;
  }

  s.miniIntervalCount = 0;
  uint32_t rangeStart = 0;
  for (uint32_t i = 1; i <= validCount; i++) {
    if ((i & 0x0Fu) == 0 && cancelled()) {
      return cancel();
    }
    if (i == validCount || mappings[i].codepoint != mappings[i - 1].codepoint + 1) {
      s.miniIntervals[s.miniIntervalCount].first = mappings[rangeStart].codepoint;
      s.miniIntervals[s.miniIntervalCount].last = mappings[i - 1].codepoint;
      s.miniIntervals[s.miniIntervalCount].offset = rangeStart;
      s.miniIntervalCount++;
      rangeStart = i;
    }
  }

  // Mini glyph array (reused across pages when it fits)
  if (!ensureArrayCapacity(s.miniGlyphs, s.miniGlyphCapacity, validCount)) {
    LOG_ERR("SDCF", "Failed to allocate mini glyphs for style %u", styleIdx);
    freeStyleMiniData(s);
    return PREWARM_FAILED;
  }
  s.miniGlyphCount = validCount;

  // Build sorted read order for sequential I/O
  SmallChunkArray<uint32_t, 512> readOrder;
  if (!readOrder.resize(validCount)) {
    LOG_ERR("SDCF", "Failed to allocate read order for style %u", styleIdx);
    freeStyleMiniData(s);
    return PREWARM_FAILED;
  }
  for (uint32_t i = 0; i < validCount; i++) readOrder[i] = i;
  std::sort(readOrder.begin(), readOrder.end(),
            [&](uint32_t a, uint32_t b) { return mappings[a].globalIndex < mappings[b].globalIndex; });

  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to reopen .cpfont for prewarm (style %u)", styleIdx);
    freeStyleMiniData(s);
    return PREWARM_FAILED;
  }

  unsigned long sdStart = millis();
  uint32_t seekCount = 0;

  // Read glyph metadata. lastReadIndex tracks sequential reads to skip redundant
  // seeks; INT32_MIN guarantees the first iteration always seeks to the correct
  // offset (otherwise when gIdx == 0, the "gIdx != lastReadIndex + 1" check would
  // be false and we'd read from the file's current position — the header — which
  // decodes to a garbage EpdGlyph with a massive advanceX, inflating any word
  // containing that codepoint beyond page width).
  int32_t lastReadIndex = INT32_MIN;
  for (uint32_t i = 0; i < validCount; i++) {
    if (cancelled()) {
      return cancel();
    }
    uint32_t mapIdx = readOrder[i];
    int32_t gIdx = mappings[mapIdx].globalIndex;

    uint32_t fileOff = s.glyphsFileOffset + static_cast<uint32_t>(gIdx) * sizeof(EpdGlyph);
    if (gIdx != lastReadIndex + 1) {
      if (!file.seekSet(fileOff)) {
        LOG_ERR("SDCF", "Prewarm: failed to seek to glyph %d (style %u)", gIdx, styleIdx);
        file.close();
        freeStyleMiniData(s);
        return PREWARM_FAILED;
      }
      seekCount++;
    }
    if (file.read(reinterpret_cast<uint8_t*>(&s.miniGlyphs[mapIdx]), sizeof(EpdGlyph)) != sizeof(EpdGlyph)) {
      LOG_ERR("SDCF", "Prewarm: short glyph read (style %u, glyph %d)", styleIdx, gIdx);
      freeStyleMiniData(s);
      return PREWARM_FAILED;
    }
    lastReadIndex = gIdx;
  }

  uint32_t totalBitmapSize = 0;

  if (!metadataOnly) {
    // Compute total bitmap size
    for (uint32_t i = 0; i < validCount; i++) {
      if ((i & 0x0Fu) == 0 && cancelled()) {
        return cancel();
      }
      totalBitmapSize += s.miniGlyphs[i].dataLength;
    }

    if (s.intervalsAreBmpCoverage && totalBitmapSize <= s.bmpMiniBitmapCapacity) {
      if (!s.miniBitmapUsesCoverageArena) delete[] s.miniBitmap;
      const size_t coverageWordCount = s.bmpCoveragePageCount * PerStyle::BMP_WORDS_PER_PAGE;
      const size_t offsetWordCount = (s.bmpCoveragePageCount + 1) / 2;
      s.miniBitmap = reinterpret_cast<uint8_t*>(s.bmpCoverageData + coverageWordCount + offsetWordCount);
      s.miniBitmapCapacity = s.bmpMiniBitmapCapacity;
      s.miniBitmapUsesCoverageArena = true;
    } else {
      if (s.miniBitmapUsesCoverageArena) {
        s.miniBitmap = nullptr;
        s.miniBitmapCapacity = 0;
        s.miniBitmapUsesCoverageArena = false;
      }
    }
    if (!s.miniBitmapUsesCoverageArena) {
      // Block-chained: a dense page needs tens of KB, which never fits as one run.
      if (!s.miniBitmapChunks.resize(totalBitmapSize)) {
        LOG_ERR("SDCF", "Failed to allocate mini bitmap (%u bytes in 2 KiB blocks) for style %u", totalBitmapSize,
                styleIdx);
        freeStyleMiniData(s);
        return PREWARM_FAILED;
      }
      s.miniBitmap = nullptr;  // not contiguous; glyphBitmap() goes through the resolver
      s.miniData.bitmapAt = &SdCardFont::resolveChunkedBitmap;
      s.miniData.bitmapCtx = &s;
      s.miniData.bitmap = s.miniBitmapScratch;  // non-null sentinel for glyphBitmap()
    }
    s.miniBitmapUsed = totalBitmapSize;  // underuse-hysteresis signal for resetStyleMiniData

    // Read bitmap data sorted by file offset
    std::sort(readOrder.begin(), readOrder.end(),
              [&](uint32_t a, uint32_t b) { return s.miniGlyphs[a].dataOffset < s.miniGlyphs[b].dataOffset; });

    uint32_t miniBitmapOffset = 0;
    uint32_t lastBitmapEnd = UINT32_MAX;
    for (uint32_t i = 0; i < validCount; i++) {
      if (cancelled()) {
        return cancel();
      }
      uint32_t mapIdx = readOrder[i];
      EpdGlyph& glyph = s.miniGlyphs[mapIdx];

      if (glyph.dataLength == 0) {
        glyph.dataOffset = miniBitmapOffset;
        continue;
      }

      uint32_t fileOff = s.bitmapFileOffset + glyph.dataOffset;
      if (fileOff != lastBitmapEnd) {
        if (!file.seekSet(fileOff)) {
          LOG_ERR("SDCF", "Prewarm: failed to seek to bitmap (style %u)", styleIdx);
          file.close();
          freeStyleMiniData(s);
          return PREWARM_FAILED;
        }
        seekCount++;
      }
      // Chunked storage reads through a scratch copy; the coverage arena is contiguous.
      if (!s.miniBitmapUsesCoverageArena && glyph.dataLength > sizeof(s.miniBitmapScratch)) {
        LOG_ERR("SDCF", "Prewarm: glyph %u bytes exceed the scratch (%u) for style %u", glyph.dataLength,
                static_cast<unsigned>(sizeof(s.miniBitmapScratch)), styleIdx);
        freeStyleMiniData(s);
        return PREWARM_FAILED;
      }
      uint8_t* const readInto = s.miniBitmapUsesCoverageArena ? (s.miniBitmap + miniBitmapOffset) : s.miniBitmapScratch;
      if (file.read(readInto, glyph.dataLength) != static_cast<int>(glyph.dataLength)) {
        LOG_ERR("SDCF", "Prewarm: short bitmap read (style %u)", styleIdx);
        freeStyleMiniData(s);
        return PREWARM_FAILED;
      }
      if (!s.miniBitmapUsesCoverageArena) {
        for (uint32_t byteIndex = 0; byteIndex < glyph.dataLength; ++byteIndex) {
          s.miniBitmapChunks[miniBitmapOffset + byteIndex] = s.miniBitmapScratch[byteIndex];
        }
      }
      lastBitmapEnd = fileOff + glyph.dataLength;

      glyph.dataOffset = miniBitmapOffset;
      miniBitmapOffset += glyph.dataLength;
    }
  }

  uint32_t sdTime = millis() - sdStart;

  if (cancelled()) return cancel();

  // Full render prewarm: load the persistent kern classes + ligatures (one-time
  // per style, small — the big matrix is NOT loaded here) and then build the
  // per-page mini kern matrix restricted to class pairs reachable from this
  // page's codepoints. Skip during metadata-only prewarm — layout only needs
  // advanceX and the mini kern would be thrown away before rendering.
  bool kernLigOk = false;
  if (!metadataOnly) {
    if (loadStyleKernLigatureData(s)) {
      kernLigOk = buildMiniKernMatrix(s, codepoints, cpCount);
    }
    if (prewarmCancelled_ || cancelled()) return cancel();
  }

  // Bitmap validity is what decides whether the chunked resolver may be published: a
  // metadata-only pass rebuilds advances but not bitmaps, so the retained chunks are stale.
  s.miniBitmapReady = !metadataOnly && !s.miniBitmapUsesCoverageArena;
  // Populate miniData and swap
  s.miniMetadataOnly = metadataOnly;
  s.miniHysteresisPending = !metadataOnly;  // one hysteresis evaluation per rebuild
  memset(&s.miniData, 0, sizeof(s.miniData));
  if (!s.miniBitmapUsesCoverageArena && s.miniBitmapReady && s.miniBitmapChunks.size() > 0) {
    // Block-chained bitmap: install the resolver after the memset (which clears it).
    s.miniData.bitmap = s.miniBitmapScratch;  // non-null sentinel for glyphBitmap()
    s.miniData.bitmapAt = &SdCardFont::resolveChunkedBitmap;
    s.miniData.bitmapCtx = &s;
  } else {
    s.miniData.bitmap = s.miniBitmap;
  }
  s.miniData.glyph = s.miniGlyphs;
  s.miniData.intervals = s.miniIntervals;
  s.miniData.intervalCount = s.miniIntervalCount;
  s.miniData.advanceY = s.header.advanceY;
  s.miniData.ascender = s.header.ascender;
  s.miniData.descender = s.header.descender;
  s.miniData.is2Bit = s.header.is2Bit;
  if (kernLigOk) {
    applyKernLigaturePointers(s, s.miniData);
  }
  s.miniData.glyphMissHandler = &SdCardFont::onGlyphMiss;
  s.miniData.glyphMissCtx = &overflowCtx_[styleIdx];
  s.miniData.coverageHandler = &SdCardFont::onCoverageQuery;

  s.epdFont.data = &s.miniData;

  // Accumulate stats
  stats_.sdReadTimeMs += sdTime;
  stats_.seekCount += seekCount;
  stats_.uniqueGlyphs += validCount;
  stats_.bitmapBytes += totalBitmapSize;

  return missed;
}

// --- Cache management ---

void SdCardFont::clearCache() {
  clearOverflow();
  // Note: advance table is intentionally preserved here. It persists across
  // layout passes so repeated section indexing amortizes SD reads. Use
  // clearPersistentCache() to wipe it.
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!styles_[i].present) continue;
    resetStyleMiniData(styles_[i]);
    applyGlyphMissCallback(i);
  }
}

// One allocation for the whole font lifetime, shrunk to what the heap can actually give.
uint32_t SdCardFont::acquireAdvanceScratch() {
  if (advanceScratch_ != nullptr) return advanceScratchCapacity_;

  // Never fall back to many small allocations: that is what shredded the heap.
  const size_t maxBlock = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  const size_t bytes = AdvanceBuffer::bytesFor(maxBlock);
  if (bytes == 0) return 0;
  const uint32_t codepoints = static_cast<uint32_t>(AdvanceBuffer::codepointsFor(bytes));
  uint32_t* buffer = new (std::nothrow) uint32_t[codepoints];
  if (buffer == nullptr) return 0;
  advanceScratch_ = buffer;
  advanceScratchCapacity_ = codepoints;
  HeapInventory::setAdvanceBytes(codepoints);
  LOG_INF("SDCF", "advance buffer=%u allocs=1 maxAlloc=%u", static_cast<unsigned>(bytes),
          static_cast<unsigned>(maxBlock));
  return advanceScratchCapacity_;
}

// --- Advance table ---

void SdCardFont::clearPersistentCache() {
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    advanceTable_[i].reset();
    advanceTableSize_[i] = 0;
  }
}

bool SdCardFont::advanceTableLookup(uint8_t styleIdx, uint32_t codepoint, uint16_t* outAdvance) const {
  const auto& table = advanceTable_[styleIdx];
  const uint32_t size = advanceTableSize_[styleIdx];
  if (table.size() == 0 || size == 0) return false;
  uint32_t lo = 0, hi = size;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (table[mid].codepoint < codepoint) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo < size && table[lo].codepoint == codepoint) {
    if (outAdvance) *outAdvance = table[lo].advanceX;
    return true;
  }
  return false;
}

bool SdCardFont::mergeIntoAdvanceTable(uint8_t styleIdx, const SmallChunkArray<AdvanceEntry, 512>& sortedNew,
                                       uint32_t newCount) {
  if (newCount == 0) return true;
  const uint32_t oldSize = advanceTableSize_[styleIdx];
  if (oldSize >= ADVANCE_CACHE_LIMIT) return true;  // already full

  // Cap the merged size at ADVANCE_CACHE_LIMIT. Anything past the cap is
  // dropped from the tail of the sorted merge — a deterministic, bounded loss
  // that doesn't bias which codepoints get cached on subsequent passes.
  uint32_t mergedCap = oldSize + newCount;
  if (mergedCap > ADVANCE_CACHE_LIMIT) mergedCap = ADVANCE_CACHE_LIMIT;

  SmallChunkArray<AdvanceEntry, 512> merged;
  if (!merged.resize(mergedCap)) {
    // Never silent: an abandoned merge leaves the advance table short and changes glyph
    // spacing with no other trace, so report the shortfall and let the caller decide.
    LOG_ERR("SDCF", "merge abandoned need=%u maxAlloc=%u style=%u", static_cast<unsigned>(512),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)), styleIdx);
    return false;
  }

  const auto& a = advanceTable_[styleIdx];
  const SmallChunkArray<AdvanceEntry, 512>& b = sortedNew;
  uint32_t i = 0, j = 0, k = 0;
  while (k < mergedCap && (i < oldSize || j < newCount)) {
    if (i < oldSize && (j >= newCount || a[i].codepoint <= b[j].codepoint)) {
      merged[k++] = a[i++];
    } else {
      merged[k++] = b[j++];
    }
  }

  advanceTable_[styleIdx] = std::move(merged);
  advanceTableSize_[styleIdx] = k;
  return true;
}

bool SdCardFont::hasAdvanceTable() const {
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (advanceTable_[i].size() > 0) return true;
  }
  return false;
}

uint16_t SdCardFont::getAdvance(uint32_t codepoint, uint8_t style) const {
  style &= (MAX_STYLES - 1);
  if (advanceTable_[style].size() == 0) return 0;
  const auto& table = advanceTable_[style];
  const uint32_t size = advanceTableSize_[style];
  // Binary search sorted by codepoint
  uint32_t lo = 0, hi = size;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (table[mid].codepoint < codepoint) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo < size && table[lo].codepoint == codepoint) {
    return table[lo].advanceX;
  }
  return 0;
}

bool SdCardFont::findCachedGlyphMetrics(uint32_t codepoint, uint8_t styleIdx, EpdGlyph* outGlyph) const {
  if (!outGlyph) return false;
  for (const auto& entry : metricsCache_) {
    if (entry.valid && entry.styleIdx == styleIdx && entry.codepoint == codepoint) {
      *outGlyph = entry.glyph;
      return true;
    }
  }
  return false;
}

bool SdCardFont::getGlyphMetrics(uint32_t codepoint, uint8_t style, EpdGlyph* outGlyph, HalFile* metricsFile) {
  if (!loaded_ || !outGlyph) return false;

  const uint8_t styleIdx = resolveStyle(style);
  if (!styles_[styleIdx].present) return false;

  if (findCachedGlyphMetrics(codepoint, styleIdx, outGlyph)) return true;
  const PerStyle& s = styles_[styleIdx];
  int32_t glyphIndex = findGlobalGlyphIndex(s, codepoint);
  if (glyphIndex < 0) glyphIndex = findGlobalGlyphIndex(s, REPLACEMENT_GLYPH);
  if (glyphIndex < 0) return false;

  HalFile localFile;
  HalFile* file = metricsFile;
  if (file == nullptr && residentFile_.isOpen()) file = &residentFile_;
  if (file == nullptr || !*file) {
    if (!Storage.openFileForRead("SDCF", filePath_, localFile)) return false;
    file = &localFile;
  }
  const uint32_t fileOffset = s.glyphsFileOffset + static_cast<uint32_t>(glyphIndex) * sizeof(EpdGlyph);
  const bool readOk = file->seekSet(fileOffset) &&
                      file->read(reinterpret_cast<uint8_t*>(outGlyph), sizeof(EpdGlyph)) == sizeof(EpdGlyph);
  if (!readOk) return false;

  MetricsCacheEntry& entry = metricsCache_[metricsCacheNext_];
  entry.glyph = *outGlyph;
  entry.codepoint = codepoint;
  entry.styleIdx = styleIdx;
  entry.valid = true;
  metricsCacheNext_ = (metricsCacheNext_ + 1) % METRICS_CACHE_CAPACITY;
  return true;
}

bool SdCardFont::beginOverflowRead(HalFile& file) {
  if (!loaded_ || overflowFile_ != nullptr) return false;
  overflowFile_ = &file;
  return true;
}

void SdCardFont::endOverflowRead(HalFile& file) {
  if (overflowFile_ == &file) overflowFile_ = nullptr;
}

// Given a sorted array of unique codepoints, resolve glyph indices per style,
// batch-read advanceX from SD, and merge into the persistent advance table.
// Caller owns the codepoints buffer.
int SdCardFont::fetchAdvancesForCodepoints(uint32_t* codepoints, uint32_t cpCount, uint8_t styleMask) {
  int totalMissed = 0;
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (!(styleMask & (1 << si)) || !styles_[si].present) continue;
    const auto& s = styles_[si];

    // Stop fetching once the cache is full — further inserts would be dropped
    // by the merge anyway. The renderer fast path tolerates missing entries
    // (returns 0); the slow path is still correct for those codepoints.
    if (advanceTableSize_[si] >= ADVANCE_CACHE_LIMIT) continue;

    // For each codepoint in `codepoints`, skip those already cached, then
    // resolve to a glyph index. Build a parallel array sorted by glyph index
    // for sequential SD reads.
    struct CpIdx {
      uint32_t codepoint;
      int32_t glyphIndex;
    };
    SmallChunkArray<CpIdx, 512> mappings;
    if (!mappings.resize(cpCount)) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to allocate mappings for style %u", si);
      totalMissed += cpCount;
      continue;
    }

    uint32_t needCount = 0;
    uint32_t missedThisStyle = 0;
    const int32_t replacementIdx = findGlobalGlyphIndex(s, REPLACEMENT_GLYPH);
    for (uint32_t i = 0; i < cpCount; i++) {
      const uint32_t cp = codepoints[i];
      if (advanceTableLookup(si, cp, nullptr)) continue;  // already cached
      int32_t idx = findGlobalGlyphIndex(s, cp);
      if (idx < 0) {
        if (replacementIdx < 0) {
          missedThisStyle++;
          continue;
        }
        idx = replacementIdx;
      }
      mappings[needCount].codepoint = cp;
      mappings[needCount].glyphIndex = idx;
      needCount++;
    }
    totalMissed += static_cast<int>(missedThisStyle);

    if (needCount == 0) continue;

    // Sort by glyph index so SD reads are mostly sequential.
    std::sort(mappings.begin(), mappings.begin() + needCount,
              [](const CpIdx& a, const CpIdx& b) { return a.glyphIndex < b.glyphIndex; });

    // Open file once and read advanceX for each needed glyph.
    HalFile file;
    if (!Storage.openFileForRead("SDCF", filePath_, file)) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to open .cpfont for style %u", si);
      continue;
    }

    // Block-chained staging: a flat AdvanceEntry[needCount] is ~1 KB for a full page, and
    // with maxAlloc around 1 KB that single request was what aborted the page.
    SmallChunkArray<AdvanceEntry, 512> staged;
    if (!staged.resize(needCount)) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to allocate staging for style %u", si);
      file.close();
      continue;
    }

    uint32_t fetched = 0;
    EpdGlyph tempGlyph;
    int32_t lastReadIndex = INT32_MIN;
    for (uint32_t i = 0; i < needCount; i++) {
      int32_t gIdx = mappings[i].glyphIndex;
      uint32_t fileOff = s.glyphsFileOffset + static_cast<uint32_t>(gIdx) * sizeof(EpdGlyph);
      if (gIdx != lastReadIndex + 1) {
        if (!file.seekSet(fileOff)) {
          LOG_ERR("SDCF", "buildAdvanceTable: failed to seek to glyph %d (style %u)", gIdx, si);
          break;
        }
      }
      if (file.read(reinterpret_cast<uint8_t*>(&tempGlyph), sizeof(EpdGlyph)) != sizeof(EpdGlyph)) {
        LOG_ERR("SDCF", "buildAdvanceTable: short glyph read (style %u, glyph %d)", si, gIdx);
        break;
      }
      lastReadIndex = gIdx;
      staged[fetched].codepoint = mappings[i].codepoint;
      staged[fetched].advanceX = tempGlyph.advanceX;
      fetched++;
    }
    file.close();

    if (fetched > 0) {
      // Sort staged by codepoint, then merge into the persistent table.
      std::sort(staged.begin(), staged.begin() + fetched,
                [](const AdvanceEntry& a, const AdvanceEntry& b) { return a.codepoint < b.codepoint; });
      // A failed merge is already logged with its shortfall; the table just stays short.
      mergeIntoAdvanceTable(si, staged, fetched);
    }

    LOG_DBG("SDCF", "Advance table style %u: +%u from SD, total=%u/%u", si, fetched, advanceTableSize_[si],
            ADVANCE_CACHE_LIMIT);
  }

  return totalMissed;
}

template <typename Iter>
int SdCardFont::buildAdvanceTableRange(Iter begin, Iter end, bool includeSpace, bool includeHyphen, uint8_t styleMask,
                                       const char* extraText) {
  if (!loaded_) return -1;
  styleMask = resolveStyleMask(styleMask);
  if (styleMask == 0) return 0;

  unsigned long startMs = millis();

  const uint32_t capacity = acquireAdvanceScratch();
  if (capacity == 0) {
    LOG_ERR("SDCF", "buildAdvanceTable: no codepoint buffer available");
    return -1;
  }
  uint32_t* codepoints = advanceScratch_;
  uint32_t cpCount = 0;
  bool hitCap = false;

  const uint32_t uniqueCapacity = capacity > 2 ? capacity - 2 : capacity;
  for (auto it = begin; it != end && !hitCap; ++it) {
    hitCap = collectUniqueCodepoints(asCStr(*it), codepoints, cpCount, uniqueCapacity);
  }
  if (extraText && !hitCap) {
    hitCap = collectUniqueCodepoints(extraText, codepoints, cpCount, uniqueCapacity);
  }

  if (includeSpace && std::none_of(codepoints, codepoints + cpCount, [](uint32_t c) { return c == ' '; }))
    codepoints[cpCount++] = ' ';
  if (includeHyphen && std::none_of(codepoints, codepoints + cpCount, [](uint32_t c) { return c == '-'; }))
    codepoints[cpCount++] = '-';

  if (hitCap) {
    LOG_ERR("SDCF", "buildAdvanceTable: unique codepoint cap (%u) hit, layout may be approximate",
            static_cast<unsigned>(capacity));
  }
  std::sort(codepoints, codepoints + cpCount);
  const int totalMissed = fetchAdvancesForCodepoints(codepoints, cpCount, styleMask);
  stats_.prewarmTotalMs = millis() - startMs;
  return totalMissed;
}

int SdCardFont::buildAdvanceTable(WordSourceFn source, void* ctx, uint32_t wordCount, bool includeHyphen,
                                  uint8_t styleMask, const char* extraText) {
  if (source == nullptr) return -1;
  return buildAdvanceTableRange(SourceWordIterator(source, ctx, 0), SourceWordIterator(source, ctx, wordCount), false,
                                includeHyphen, styleMask, extraText);
}

int SdCardFont::buildAdvanceTable(const char* utf8Text, uint8_t styleMask, const char* extraText) {
  return buildAdvanceTableRange(&utf8Text, &utf8Text + 1, false, false, styleMask, extraText);
}

int SdCardFont::buildAdvanceTable(const std::vector<std::string>& words, bool includeHyphen, uint8_t styleMask,
                                  const char* extraText) {
  return buildAdvanceTableRange(words.begin(), words.end(), words.size() > 1, includeHyphen, styleMask, extraText);
}

int SdCardFont::buildAdvanceTable(const char* wordArena, const uint32_t* wordOffsets, uint32_t wordCount,
                                  bool includeHyphen, uint8_t styleMask, const char* extraText) {
  return buildAdvanceTableRange(ArenaWordIterator(wordArena, wordOffsets),
                                ArenaWordIterator(wordArena, wordOffsets, wordCount), wordCount > 1, includeHyphen,
                                styleMask, extraText);
}

// --- Stats ---

void SdCardFont::logStats(const char* label) {
  uint32_t residentGlyphs = 0;
  uint32_t residentBitmapBytes = 0;
  uint8_t coverageArenaMask = 0;
  for (uint8_t styleIdx = 0; styleIdx < MAX_STYLES; ++styleIdx) {
    const auto& s = styles_[styleIdx];
    if (!s.present) continue;
    residentGlyphs += s.miniGlyphCount;
    residentBitmapBytes += s.miniBitmapUsed;
    if (s.miniBitmapUsesCoverageArena) coverageArenaMask |= static_cast<uint8_t>(1u << styleIdx);
  }
  LOG_DBG("SDCF", "[%s] total=%ums sd_read=%ums seeks=%u glyphs=%u bitmap=%u bytes resident=%u/%u arena=0x%02X", label,
          stats_.prewarmTotalMs, stats_.sdReadTimeMs, stats_.seekCount, stats_.uniqueGlyphs, stats_.bitmapBytes,
          residentGlyphs, residentBitmapBytes, coverageArenaMask);
}

void SdCardFont::resetStats() { stats_ = Stats{}; }

// --- Public accessors ---

EpdFont* SdCardFont::getEpdFont(uint8_t style) {
  style &= (MAX_STYLES - 1);
  if (!styles_[style].present) return nullptr;
  return &styles_[style].epdFont;
}

bool SdCardFont::hasStyle(uint8_t style) const { return styles_[style & (MAX_STYLES - 1)].present; }

uint8_t SdCardFont::resolveStyle(uint8_t style) const {
  static const uint8_t kFallbacks[MAX_STYLES][MAX_STYLES] = {
      // REGULAR: REGULAR -> BOLD -> ITALIC -> BOLD_ITALIC
      {EpdFontFamily::REGULAR, EpdFontFamily::BOLD, EpdFontFamily::ITALIC, EpdFontFamily::BOLD_ITALIC},
      // BOLD: BOLD -> REGULAR -> BOLD_ITALIC -> ITALIC
      {EpdFontFamily::BOLD, EpdFontFamily::REGULAR, EpdFontFamily::BOLD_ITALIC, EpdFontFamily::ITALIC},
      // ITALIC: ITALIC -> REGULAR -> BOLD_ITALIC -> BOLD
      {EpdFontFamily::ITALIC, EpdFontFamily::REGULAR, EpdFontFamily::BOLD_ITALIC, EpdFontFamily::BOLD},
      // BOLD_ITALIC: BOLD_ITALIC -> BOLD -> ITALIC -> REGULAR
      {EpdFontFamily::BOLD_ITALIC, EpdFontFamily::BOLD, EpdFontFamily::ITALIC, EpdFontFamily::REGULAR},
  };

  const uint8_t styleBits = style & (MAX_STYLES - 1);
  for (uint8_t candidate : kFallbacks[styleBits]) {
    if (styles_[candidate].present) return candidate;
  }
  return EpdFontFamily::REGULAR;
}

uint8_t SdCardFont::resolveStyleMask(uint8_t styleMask) const {
  uint8_t resolvedMask = 0;
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (styleMask & (1 << si)) {
      resolvedMask |= static_cast<uint8_t>(1u << resolveStyle(si));
    }
  }
  return resolvedMask;
}

// --- On-demand glyph loading (overflow buffer) ---

const EpdGlyph* SdCardFont::onGlyphMiss(void* ctx, uint32_t codepoint) {
  auto* oc = static_cast<OverflowContext*>(ctx);
  auto* self = oc->self;
  uint8_t styleIdx = oc->styleIdx;

  if (!self->loaded_ || styleIdx >= MAX_STYLES || !self->styles_[styleIdx].present) return nullptr;
  const auto& s = self->styles_[styleIdx];
  if (!s.fullIntervals && !s.bmpIntervals && !s.intervalsAreBmpCoverage) return nullptr;

#if SDCF_OVERFLOW_INSTRUMENTATION
  auto& trace = self->trace_;
  ++trace.misses;
  if (!trace.uniqueOverflow) {
    bool known = false;
    for (uint32_t i = 0; i < trace.unique; i++) {
      if (trace.uniqueCps[i] == codepoint) {
        known = true;
        break;
      }
    }
    if (known) {
      // already counted
    } else if (trace.unique < TRACE_UNIQUE_LIMIT) {
      trace.uniqueCps[trace.unique++] = codepoint;
    } else {
      trace.uniqueOverflow = 1;
    }
  }
  const uint32_t glyphStartUs = micros();
#endif

  // Check overflow cache first (matching both codepoint and style). On a hit,
  // swap the entry with the newest slot so FIFO eviction keeps it resident.
  // Without this, scrolling a page whose working set approaches or exceeds
  // capacity (the font-catalog family list, ~300 distinct CJK names) evicts
  // nearly every glyph between frames and reloads them from SD one at a time.
  for (uint32_t i = 0; i < self->overflowCount_; i++) {
    if (self->overflow_[i].codepoint == codepoint && self->overflow_[i].styleIdx == styleIdx) {
      const uint32_t newest = (self->overflowOldest_ + self->overflowCount_ - 1) % OVERFLOW_CAPACITY;
      if (i != newest) {
        OverflowEntry tmp = self->overflow_[i];
        self->overflow_[i] = self->overflow_[newest];
        self->overflow_[newest] = tmp;
      }
#if SDCF_OVERFLOW_INSTRUMENTATION
      ++trace.cached;
#endif
      return &self->overflow_[newest].glyph;
    }
  }

  // Look up global glyph index via full intervals
  int32_t globalIdx = self->findGlobalGlyphIndex(s, codepoint);
  if (globalIdx < 0) return nullptr;

  // Pick an overflow slot. Prefer an unused slot, but evict oldest entries
  // until both the slot count and aggregate bitmap-byte budget can admit the
  // new glyph. Reads happen into temporaries so failed I/O leaves the cache
  // unchanged.
  uint32_t slot = self->overflowNext_;
  bool wasAtCapacity = (self->overflowCount_ == OVERFLOW_CAPACITY);
  // Reuse metadata already fetched during width measurement. On a cache miss,
  // retain the existing metadata read before loading the bitmap.
  HalFile localFile;
  HalFile* file = self->overflowFile_;
  if (file != nullptr && !*file && !Storage.openFileForRead("SDCF", self->filePath_, *file)) {
    LOG_ERR("SDCF", "Overflow: failed to open .cpfont");
    return nullptr;
  }
  if (file == nullptr) {
    // The resident handle was opened at load; only fall back to a scoped open when it is
    // unavailable (load-time OOM), and that open is nothrow now.
    file = self->residentFile_.isOpen() ? &self->residentFile_ : &localFile;
    if (!*file && !Storage.openFileForRead("SDCF", self->filePath_, localFile)) {
      LOG_ERR("SDCF", "Overflow: failed to open .cpfont");
      return nullptr;
    }
  }
  const auto timedSeek = [&](uint32_t offset) {
#if SDCF_OVERFLOW_INSTRUMENTATION
    const uint32_t started = micros();
    const bool ok = file->seekSet(offset);
    trace.seekUs += micros() - started;
    return ok;
#else
    return file->seekSet(offset);
#endif
  };
  const auto timedRead = [&](uint8_t* dst, size_t len) {
#if SDCF_OVERFLOW_INSTRUMENTATION
    const uint32_t started = micros();
    const int read = file->read(dst, len);
    trace.readUs += micros() - started;
    return read;
#else
    return file->read(dst, len);
#endif
  };

  EpdGlyph tempGlyph = {};
  if (!self->findCachedGlyphMetrics(codepoint, styleIdx, &tempGlyph)) {
    const uint32_t glyphFileOff = s.glyphsFileOffset + static_cast<uint32_t>(globalIdx) * sizeof(EpdGlyph);
    if (!timedSeek(glyphFileOff)) {
      LOG_ERR("SDCF", "Overflow: failed to seek to glyph for U+%04X style %u", codepoint, styleIdx);
      return nullptr;
    }
    if (timedRead(reinterpret_cast<uint8_t*>(&tempGlyph), sizeof(EpdGlyph)) != static_cast<int>(sizeof(EpdGlyph))) {
      LOG_ERR("SDCF", "Overflow: failed to read glyph metadata for U+%04X style %u", codepoint, styleIdx);
      return nullptr;
    }
  }
  // Read bitmap data into temporary (if any)
  uint8_t* tempBitmap = nullptr;
  if (tempGlyph.dataLength > 0) {
    tempBitmap = new (std::nothrow) uint8_t[tempGlyph.dataLength];
    if (!tempBitmap) {
      LOG_ERR("SDCF", "Overflow: failed to allocate %u bytes for U+%04X bitmap", tempGlyph.dataLength, codepoint);
      return nullptr;
    }
    const uint32_t bitmapOffset = s.bitmapFileOffset + tempGlyph.dataOffset;
#if SDCF_OVERFLOW_INSTRUMENTATION
    if (trace.hasLastOffset && bitmapOffset < trace.lastOffset) trace.monotonic = false;
    trace.lastOffset = bitmapOffset;
    trace.hasLastOffset = true;
#endif
    if (!timedSeek(bitmapOffset)) {
      LOG_ERR("SDCF", "Overflow: failed to seek to bitmap for U+%04X", codepoint);
      delete[] tempBitmap;
      return nullptr;
    }
    if (timedRead(tempBitmap, tempGlyph.dataLength) != static_cast<int>(tempGlyph.dataLength)) {
      LOG_ERR("SDCF", "Overflow: failed to read bitmap for U+%04X", codepoint);
      delete[] tempBitmap;
      return nullptr;
    }
  }

  const uint32_t bitmapBudget = self->overflowBitmapBudget();
  // All reads succeeded. Evict the oldest entries until the aggregate bitmap
  // budget can accommodate this glyph. Glyphs larger than the whole budget are
  // still served, but occupy the cache alone rather than failing to render.
  while (self->overflowCount_ > 0 && self->overflowBitmapBytes_ + tempGlyph.dataLength > bitmapBudget) {
    const uint32_t evictSlot = self->overflowOldest_;
    self->overflowBitmapBytes_ -= self->overflow_[evictSlot].glyph.dataLength;
    delete[] self->overflow_[evictSlot].bitmap;
    self->overflow_[evictSlot] = OverflowEntry{};
    self->overflowOldest_ = (evictSlot + 1) % OVERFLOW_CAPACITY;
    self->overflowCount_--;
    wasAtCapacity = false;
  }

  slot = self->overflowNext_;
  wasAtCapacity = (self->overflowCount_ == OVERFLOW_CAPACITY);
  if (wasAtCapacity) {
    self->overflowBitmapBytes_ -= self->overflow_[slot].glyph.dataLength;
    delete[] self->overflow_[slot].bitmap;
    self->overflowOldest_ = (self->overflowOldest_ + 1) % OVERFLOW_CAPACITY;
  } else {
    self->overflowCount_++;
  }
  self->overflowNext_ = (slot + 1) % OVERFLOW_CAPACITY;
  self->overflow_[slot].glyph = tempGlyph;
  self->overflow_[slot].bitmap = tempBitmap;
  self->overflowBitmapBytes_ += tempGlyph.dataLength;
  self->overflow_[slot].codepoint = codepoint;
  self->overflow_[slot].styleIdx = styleIdx;

#if SDCF_OVERFLOW_INSTRUMENTATION
  const uint32_t glyphUs = micros() - glyphStartUs;
  ++trace.reads;
  if (glyphUs > trace.glyphUsMax) trace.glyphUsMax = glyphUs;
  const uint32_t ms = glyphUs / 1000;
  trace.sampleMs[trace.sampleNext] = static_cast<uint16_t>(ms > TRACE_MS_CLAMP ? TRACE_MS_CLAMP : ms);
  trace.sampleNext = static_cast<uint8_t>((trace.sampleNext + 1) % TRACE_SAMPLE_LIMIT);
  if (trace.samples < TRACE_SAMPLE_LIMIT) ++trace.samples;
#endif

#if SDCF_OVERFLOW_TRACE
  LOG_DBG("SDCF", "Overflow: loaded U+%04X style %u on demand (slot %u/%u)", codepoint, styleIdx, slot,
          OVERFLOW_CAPACITY);
#endif
  return &self->overflow_[slot].glyph;
}

void SdCardFont::beginOverflowPage() {
#if SDCF_OVERFLOW_INSTRUMENTATION
  trace_ = OverflowTrace{};
#endif
}

void SdCardFont::logOverflowStats(int fontId) {
#if SDCF_OVERFLOW_INSTRUMENTATION
  if (trace_.misses == 0 && trace_.reads == 0) {
    trace_ = OverflowTrace{};
    return;
  }
  // The ring keeps the most recent samples; the median covers exactly those.
  uint16_t sorted[TRACE_SAMPLE_LIMIT];
  const uint32_t samples = trace_.samples;
  for (uint32_t i = 0; i < samples; i++) sorted[i] = trace_.sampleMs[i];
  std::sort(sorted, sorted + samples);
  const uint32_t medianMs = samples > 0 ? sorted[samples / 2] : 0;

  LOG_INF("SDCF",
          "overflow page font=%d: misses=%u reads=%u cached=%u seek_ms=%u read_ms=%u max_ms=%u median_ms=%u "
          "samples=%u uniq=%u%s monotonic=%d slots=%u bytes=%u",
          fontId, trace_.misses, trace_.reads, trace_.cached, trace_.seekUs / 1000, trace_.readUs / 1000,
          trace_.glyphUsMax / 1000, medianMs, samples, trace_.unique, trace_.uniqueOverflow ? "+" : "",
          trace_.monotonic ? 1 : 0, overflowCount_, overflowBitmapBytes_);

  trace_ = OverflowTrace{};
#else
  (void)fontId;
#endif
}

bool SdCardFont::isOverflowGlyph(const EpdGlyph* glyph) const {
  for (uint32_t i = 0; i < OVERFLOW_CAPACITY; i++) {
    if (&overflow_[i].glyph == glyph) return true;
  }
  return false;
}

const uint8_t* SdCardFont::getOverflowBitmap(const EpdGlyph* glyph) const {
  for (uint32_t i = 0; i < OVERFLOW_CAPACITY; i++) {
    if (&overflow_[i].glyph == glyph) {
      return overflow_[i].bitmap;
    }
  }
  return nullptr;
}

SdCardFont* SdCardFont::fromMissCtx(void* ctx) { return static_cast<OverflowContext*>(ctx)->self; }
