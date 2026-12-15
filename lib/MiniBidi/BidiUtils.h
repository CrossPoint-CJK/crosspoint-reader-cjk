#pragma once

#include <SmallChunkArray.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace BidiUtils {

// Paragraph-level P2/P3: scan the first N strong chars per word to find base direction.
inline constexpr int RTL_PARAGRAPH_PROBE_DEPTH = 5;

bool startsWithRtl(const char* utf8, int maxStrongChars = RTL_PARAGRAPH_PROBE_DEPTH);

int detectParagraphLevel(const char* utf8, int fallbackLevel = 0, int maxStrongChars = 64);

// True for RTL-script non-spacing marks (Hebrew niqqud/cantillation, Arabic
// harakat and Quranic annotation): zero-width for measurement, transparent for
// Arabic joining, and rendered as overlays on the preceding base glyph when
// the active font carries their glyphs (SD fonts; built-in fonts don't).
// Latin combining marks (U+0300-U+036F) intentionally return false — they are
// handled by the utf8IsCombiningMark() rendering path.
bool isTransparentMark(uint32_t cp);

// paragraphLevel: -1 = auto-detect, 0 = LTR, 1 = RTL
// On failure (including workspace OOM), returns false and leaves out unchanged.
bool applyBidiVisual(const char* utf8, std::string& out, int paragraphLevel = -1);

// words is the line's chunked word view (ParsedText builds it in 512 B blocks) and
// visualOrder is its chunked uint16 array; neither needs a flat vector. Returns false with
// empty visualOrder when no order is produced, including OOM.
bool computeVisualWordOrder(const SmallChunkArray<std::string_view, 512>& words, bool paragraphIsRtl,
                            SmallChunkArray<uint16_t, 512>& visualOrder);

}  // namespace BidiUtils
