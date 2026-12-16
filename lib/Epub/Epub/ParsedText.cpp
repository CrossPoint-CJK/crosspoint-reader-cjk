#include "ParsedText.h"

#include <BidiUtils.h>
#include <GfxRenderer.h>
#include <HeapInventory.h>
#include <Logging.h>
#include <Utf8.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "TokenCapacityGuard.h"

// The width array must never ask for more than one 512 B block at a time: that is the
// largest contiguous request the drained heap can still satisfy during layout.
static_assert(WordWidths::kElementsPerBlock * sizeof(uint16_t) == 512, "word width blocks must stay at 512 B");
#include "hyphenation/Hyphenator.h"

// Arduino.h (pulled in via Logging.h) defines a function-like macro word(...).
// Keep local std::string variable names usable in this translation unit.
#undef word

constexpr int MAX_COST = std::numeric_limits<int>::max();

namespace {

// Soft hyphen byte pattern used throughout EPUBs (UTF-8 for U+00AD).
constexpr char SOFT_HYPHEN_UTF8[] = "\xC2\xAD";
constexpr size_t SOFT_HYPHEN_BYTES = 2;
// Paragraph-level direction: scan the first N words to find base direction.
constexpr size_t RTL_PARAGRAPH_PROBE_WORDS = 3;
// Per-word: scan enough chars to see through leading neutrals (quotes, numbers)
// before giving up. 64 is a hedge for pathological cases like long numeric tokens.
constexpr int RTL_PER_WORD_PROBE_DEPTH = 64;
constexpr size_t MIN_JUSTIFY_GAPS = 1;

// Byte-level pre-check: Hebrew UTF-8 lead bytes 0xD6-0xD7, Arabic/Syriac 0xD8-0xDB.
bool mayContainRtlBytes(const std::string_view str) {
  for (const auto* p = reinterpret_cast<const unsigned char*>(str.data());
       p != reinterpret_cast<const unsigned char*>(str.data()) + str.size(); ++p) {
    if (*p >= 0xD6 && *p <= 0xDB) return true;
  }
  return false;
}

// Returns the first rendered codepoint of a word (skipping leading soft hyphens).
uint32_t firstCodepoint(const std::string_view word) {
  const auto* ptr = reinterpret_cast<const unsigned char*>(word.data());
  while (true) {
    const uint32_t cp = utf8NextCodepoint(&ptr);
    if (cp == 0) return 0;
    if (cp != 0x00AD) return cp;  // skip soft hyphens
  }
}

// Returns the last codepoint of a word by scanning backward for the start of the last UTF-8 sequence.
uint32_t lastCodepoint(const std::string_view word) {
  if (word.empty()) return 0;
  // UTF-8 continuation bytes start with 10xxxxxx; scan backward to find the leading byte.
  size_t i = word.size() - 1;
  while (i > 0 && (static_cast<uint8_t>(word[i]) & 0xC0) == 0x80) {
    --i;
  }
  const auto* ptr = reinterpret_cast<const unsigned char*>(word.data() + i);
  return utf8NextCodepoint(&ptr);
}

bool containsSoftHyphen(const std::string_view word) { return word.find(SOFT_HYPHEN_UTF8) != std::string::npos; }

bool isNoBreakBeforeCjkPunctuation(const uint32_t cp) {
  switch (cp) {
    case '.':
    case ',':
    case ':':
    case ';':
    case '!':
    case '?':
    case ')':
    case ']':
    case '}':
    case 0x00BB:  // 禄
    case 0x2019:  // 鈥?
    case 0x201D:  // 鈥?
    case 0x3001:  // 銆?
    case 0x3002:  // 銆?
    case 0x3009:  // 銆?
    case 0x300B:  // 銆?
    case 0x300D:  // 銆?
    case 0x300F:  // 銆?
    case 0x3011:  // 銆?
    case 0x3015:  // 銆?
    case 0x3017:  // 銆?
    case 0x3019:  // 銆?
    case 0x301B:  // 銆?
    case 0xFF01:  // 锛?
    case 0xFF09:  // 锛?
    case 0xFF0C:  // 锛?
    case 0xFF0E:  // 锛?
    case 0xFF1A:  // 锛?
    case 0xFF1B:  // 锛?
    case 0xFF1F:  // 锛?
    case 0xFF3D:  // 锛?
    case 0xFF5D:  // 锝?
      return true;
    default:
      return false;
  }
}

bool isNoBreakAfterCjkPunctuation(const uint32_t cp) {
  switch (cp) {
    case '(':
    case '[':
    case '{':
    case 0x00AB:  // 芦
    case 0x2018:  // 鈥?
    case 0x201C:  // 鈥?
    case 0x3008:  // 銆?
    case 0x300A:  // 銆?
    case 0x300C:  // 銆?
    case 0x300E:  // 銆?
    case 0x3010:  // 銆?
    case 0x3014:  // 銆?
    case 0x3016:  // 銆?
    case 0x3018:  // 銆?
    case 0x301A:  // 銆?
    case 0xFF08:  // 锛?
    case 0xFF3B:  // 锛?
    case 0xFF5B:  // 锝?
      return true;
    default:
      return false;
  }
}

bool containsCjkBreakableCodepoint(const std::string_view text) {
  const auto* ptr = reinterpret_cast<const unsigned char*>(text.data());
  const auto* const end = ptr + text.size();
  while (ptr < end) {
    const uint32_t cp = utf8NextCodepoint(&ptr);
    if (utf8IsCjkBreakable(cp)) {
      return true;
    }
  }
  return false;
}

bool hasCjkBreakOpportunityBetween(const uint32_t leftCp, const uint32_t rightCp) {
  if (!utf8IsCjkBreakable(leftCp) && !utf8IsCjkBreakable(rightCp)) return false;
  if (isNoBreakAfterCjkPunctuation(leftCp) || isNoBreakBeforeCjkPunctuation(rightCp)) return false;
  if (utf8IsCombiningMark(rightCp)) return false;
  return true;
}

// A breakable CJK word can carry one break opportunity per codepoint, so the buffer is
// sized from the longest word layout accepts (MAX_WORD_SIZE bytes) rather than from a
// small constant: a healthy heap must never lose breaks. Growth here would throw on a
// drained heap, and -fno-exceptions turns that into an abort.
constexpr size_t MAX_WORD_SIZE = 768;
constexpr size_t MAX_CJK_BREAK_OFFSETS = 256;
static_assert(MAX_CJK_BREAK_OFFSETS * 3 <= MAX_WORD_SIZE, "break buffer must cover the longest word");

size_t cjkCharacterBreakByteOffsets(const std::string_view text, uint16_t* offsets, const size_t capacity) {
  const auto* ptr = reinterpret_cast<const unsigned char*>(text.data());
  const auto* const start = ptr;
  bool hasCjkBreakable = false;
  bool havePrevious = false;
  uint32_t previousCp = 0;
  uint16_t previousEnd = 0;
  size_t count = 0;

  while (*ptr) {
    const uint32_t cp = utf8NextCodepoint(&ptr);
    if (cp == 0) break;
    if (utf8IsCjkBreakable(cp)) hasCjkBreakable = true;
    const size_t endOffset = static_cast<size_t>(ptr - start);
    if (havePrevious && hasCjkBreakOpportunityBetween(previousCp, cp)) {
      if (count == capacity) return 0;  // longer than the fixed buffer: degrade to no breaks
      offsets[count++] = previousEnd;
    }
    if (!havePrevious) havePrevious = true;
    previousCp = cp;
    previousEnd = static_cast<uint16_t>(endOffset);
  }

  if (!hasCjkBreakable) return 0;
  return count;
}

int computeJustifyExtra(const int spareSpace, const size_t gapCount) {
  if (gapCount < MIN_JUSTIFY_GAPS || spareSpace <= 0) return 0;
  // Distribute the spare space evenly across gaps. Do NOT bail out to 0 when the
  // per-gap stretch is large: a sparse line (few words on a wide page) legitimately
  // needs big gaps to reach the margin. Returning 0 there disables justification for
  // that line, leaving it right-aligned (RTL) / left-aligned (LTR) 鈥?the mismatched
  // alignment bug. Match the un-capped behavior of the old code.
  return spareSpace / static_cast<int>(gapCount);
}

// Returns the advance width for a word while ignoring soft hyphen glyphs and optionally appending a visible hyphen.
// Uses advance width (sum of glyph advances + kerning) rather than bounding box width so that italic glyph overhangs
// don't inflate inter-word spacing.
uint16_t measureWordWidth(const GfxRenderer& renderer, const int fontId, const std::string_view word,
                          const EpdFontFamily::Style style, const int8_t characterSpacing,
                          const uint8_t wordSpacingPercent, const bool appendHyphen = false) {
  if (word.size() == 1 && word[0] == ' ' && !appendHyphen) {
    return TextSpacing::scaleWordSpace(renderer.getSpaceWidth(fontId, style), wordSpacingPercent);
  }
  const bool hasSoftHyphen = containsSoftHyphen(word);
  if (!hasSoftHyphen && !appendHyphen) {
    return renderer.getTextAdvanceX(fontId, word.data(), style, characterSpacing);
  }

  // Stack sanitize: this runs per candidate breakpoint in the layout loops, and a
  // std::string here was one heap allocation per call (request=128 on a drained heap).
  char sanitized[MAX_WORD_SIZE + 2];
  size_t length = 0;
  for (size_t i = 0; i < word.size();) {
    if (word[i] == SOFT_HYPHEN_UTF8[0] && i + 1 < word.size() && word[i + 1] == SOFT_HYPHEN_UTF8[1]) {
      i += SOFT_HYPHEN_BYTES;
      continue;
    }
    sanitized[length++] = word[i++];
  }
  if (appendHyphen) {
    sanitized[length++] = '-';
  }
  sanitized[length] = '\0';
  return renderer.getTextAdvanceX(fontId, sanitized, style, characterSpacing);
}

// Gap at a break opportunity with no inserted space (e.g. between CJK characters): only character spacing,
// using the same pair rule drawText() applies inside a token.
int noSpaceGap(const std::string_view left, const std::string_view right, const int8_t characterSpacing) {
  return TextSpacing::trackingBetween(lastCodepoint(left), firstCodepoint(right), characterSpacing);
}

// Checks if a UTF-8 codepoint should be counted as part of a word for Focus Reading
bool isWordCharacter(uint32_t cp) {
  // ASCII range (Catches 95%+ of characters immediately)
  if (cp < 128) {
    // Bitwise trick: (cp | 0x20) converts uppercase ASCII to lowercase.
    // This checks for A-Z and a-z mathematically, avoiding memory lookups and <cctype>
    return ((cp | 0x20) >= 'a' && (cp | 0x20) <= 'z') || cp == '\'';
  }

  // General Punctuation Block, Currency, Math, Arrows, & Symbols (0x2000 - 0x2BFF)
  if (cp >= 0x2000 && cp <= 0x2BFF) {
    // Explicitly allow smart quotes, reject all other general punctuation (em-dashes, etc.)
    return cp == 0x2018 || cp == 0x2019;
  }

  // Latin-1 Punctuation Block (0x00A1 - 0x00BF)
  if (cp >= 0x00A1 && cp <= 0x00BF) {
    // Allow ordinal indicators and micro sign, reject the rest (隆, 驴, 芦, 禄, etc.)
    return cp == 0x00AA || cp == 0x00B5 || cp == 0x00BA;
  }

  // Rejects Two-em dash, Three-em dash, Double oblique hyphen, etc.
  if (cp >= 0x2E00 && cp <= 0x2E7F) return false;

  // Rejects Modifier Minus (0x02D7), Small Hyphen (0xFE63), and Fullwidth Hyphen (0xFF0D)
  if (cp == 0x02D7 || cp == 0xFE63 || cp == 0xFF0D) return false;
  // Assume all other Unicode ranges (accented letters, Cyrillic, Greek, etc.) are valid

  return true;
}

}  // namespace

bool ParsedText::heapAllowsGrowth(const size_t bytes) {
  if (TokenCapacityGuard::canAllocate(bytes, heap_caps_get_largest_free_block(MALLOC_CAP_8BIT))) return true;
  if (!tokenCapacityExhausted_) {
    tokenCapacityExhausted_ = true;
    LOG_ERR("PTX", "Heap growth refused: need=%u maxAlloc=%u free=%u tokens=%u", static_cast<unsigned>(bytes),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)), static_cast<unsigned>(size()));
  }
  ++tokenCapacityDrops_;
  return false;
}

const char* ParsedText::wordAt(void* ctx, const uint32_t index) {
  // Each word stays NUL-terminated inside its block, so the view's data pointer is a
  // valid C string without ever building a flat buffer.
  return static_cast<const ParsedText*>(ctx)->wordView(index).data();
}

bool ParsedText::reserveTokens(const size_t requiredSize) {
  const size_t minCapacity =
      std::min({wordOffsets.capacity(), wordLengths.capacity(), wordStyles.capacity(), wordContinues.capacity(),
                wordNoSpaceBefore.capacity(), wordIsFocusSuffix.capacity()});
  if (minCapacity >= requiredSize) return true;

  size_t newCapacity = minCapacity < 16 ? 16 : minCapacity * 2;
  while (newCapacity < requiredSize) newCapacity *= 2;

  // Every array takes its own blocks; the guard's byte estimate is for the flat vectors it
  // was written against, so it stays a conservative floor here: all six must be admitted
  // before any token is added, or a refused block would leave the arrays at different lengths.
  const size_t maxBlock = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (!TokenCapacityGuard::canGrow(newCapacity, maxBlock)) {
    [[maybe_unused]] const size_t requiredBytes = TokenCapacityGuard::bytesFor(newCapacity);
    if (!tokenCapacityExhausted_) {
      tokenCapacityExhausted_ = true;
      LOG_ERR("PTX", "Token capacity exhausted: need=%u maxAlloc=%u free=%u tokens=%u",
              static_cast<unsigned>(requiredBytes), static_cast<unsigned>(maxBlock),
              static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)), static_cast<unsigned>(size()));
    }
    ++tokenCapacityDrops_;
    return false;
  }

  const bool offsetsOk = wordOffsets.reserve(newCapacity);
  const bool lengthsOk = wordLengths.reserve(newCapacity);
  const bool stylesOk = wordStyles.reserve(newCapacity);
  const bool continuesOk = wordContinues.reserve(newCapacity);
  const bool noSpaceOk = wordNoSpaceBefore.reserve(newCapacity);
  const bool focusOk = wordIsFocusSuffix.reserve(newCapacity);
  if (!(offsetsOk && lengthsOk && stylesOk && continuesOk && noSpaceOk && focusOk)) {
    ++tokenCapacityDrops_;
    return false;
  }
  return true;
}

void ParsedText::pushWord(const std::string_view word, const EpdFontFamily::Style style, const bool continues,
                          const bool noSpaceBefore, const bool isFocusSuffix) {
  // Every token growth goes through the guard, including the single-token path that never
  // calls ensureTokenCapacity(): six arrays take one 512 B block each before a token lands.
  if (!reserveTokens(size() + 1)) return;
  // Probe first: append() would otherwise take a block on every word and fail on the ones
  // that do not fit, and each failure would run the allocator's reclaim path.
  // The arena drop is a refused growth like any other, so it is reported through the same
  // counter the admission diagnostics use.
  if (!wordArena.canAppend(word.size())) {
    ++tokenCapacityDrops_;
    return;
  }
  uint32_t offset = 0;
  if (!wordArena.append(word, offset)) {
    ++tokenCapacityDrops_;
    return;
  }
  const bool offsetsOk = wordOffsets.push_back(offset);
  const bool lengthsOk = wordLengths.push_back(static_cast<uint16_t>(word.size()));
  const bool stylesOk = wordStyles.push_back(style);
  const bool continuesOk = wordContinues.push_back(continues);
  const bool noSpaceOk = wordNoSpaceBefore.push_back(noSpaceBefore);
  const bool focusOk = wordIsFocusSuffix.push_back(isFocusSuffix);
  if (!(offsetsOk && lengthsOk && stylesOk && continuesOk && noSpaceOk && focusOk)) {
    ++tokenCapacityDrops_;  // capacity was admitted; a failure here is a broken invariant
  }
}

void ParsedText::replaceWord(const size_t index, const std::string_view word) {
  uint32_t offset = 0;
  if (!wordArena.append(word, offset)) {
    ++wordArenaDrops_;
    return;
  }
  wordOffsets[index] = offset;
  wordLengths[index] = static_cast<uint16_t>(word.size());
}

void ParsedText::eraseFront(const size_t count) {
  if (count == 0) return;

  const size_t totalWords = wordOffsets.size();
  if (count >= totalWords) {
    wordOffsets.clear();
    wordLengths.clear();
    wordStyles.clear();
    wordContinues.clear();
    wordNoSpaceBefore.clear();
    wordIsFocusSuffix.clear();
    wordArena.clear();
    return;
  }

  // Soft flushes consume the front of a long CJK paragraph. The old flat arena compacted
  // in place with memmove; a block-chained arena cannot move bytes between blocks, so the
  // retained words are rebuilt into a fresh arena and swapped in only when every block was
  // obtained. A failed rebuild keeps the previous arena intact and reports it instead of
  // silently dropping words.
  {
    WordArena rebuilt;
    SmallChunkArray<uint32_t, 512> newOffsets;
    bool rebuiltOk = true;
    for (size_t i = count; i < totalWords; ++i) {
      uint32_t offset = 0;
      if (!rebuilt.append(wordView(i), offset)) {
        rebuiltOk = false;
        break;
      }
      if (!newOffsets.push_back(offset)) {
        rebuiltOk = false;
        break;
      }
    }
    if (rebuiltOk) {
      wordArena = std::move(rebuilt);
      for (size_t i = 0; i < newOffsets.size(); ++i) wordOffsets[i] = newOffsets[i];
      wordOffsets.resize(newOffsets.size());
    } else {
      LOG_ERR("PTX", "eraseFront rebuild failed blocks=%u", static_cast<unsigned>(rebuilt.blockCount()));
      wordOffsets.eraseFront(count);
    }
  }
  wordLengths.eraseFront(count);
  wordStyles.eraseFront(count);
  wordContinues.eraseFront(count);
  wordNoSpaceBefore.eraseFront(count);
  wordIsFocusSuffix.eraseFront(count);

  // Blocks are kept here: the compacted suffix prevents unbounded text growth, while
  // reusing the blocks avoids new allocations in the embedded parser's hot path.
}

void ParsedText::addWord(const std::string_view inputWord, const EpdFontFamily::Style fontStyle, const bool underline,
                         const bool attachToPrevious) {
  if (inputWord.empty()) return;

  // The device fonts carry no combining-mark positioning, so EPUB text stored in NFD
  // (a base letter followed by separate combining accents -- common for Vietnamese, and
  // used for many EPUB <h1> chapter headings) renders with the marks detached or
  // misplaced. Only text that actually carries a combining mark needs composing, so scan
  // first: an ordinary word stays a view with no heap at all, and a marked word is
  // composed into a stack buffer. The previous per-word string copy plus compose result was
  // two allocations whose guard under-estimated the request (device: request=64
  // maxAlloc=60 -> abort).
  char composedBuf[MAX_WORD_SIZE + 1];
  std::string_view word = inputWord;
  if (utf8HasCombiningMark(inputWord)) {
    if (inputWord.size() > MAX_WORD_SIZE) return;  // refuse rather than overflow the buffer
    const size_t composedLength = utf8ComposeNfcTo(inputWord, composedBuf, sizeof(composedBuf));
    if (composedLength == 0) return;
    word = std::string_view(composedBuf, composedLength);
  }
  EpdFontFamily::Style baseStyle = fontStyle;
  if (underline) {
    baseStyle = static_cast<EpdFontFamily::Style>(baseStyle | EpdFontFamily::UNDERLINE);
  }
  const bool wordStartsRtl =
      !hasRtlWord && mayContainRtlBytes(word) && BidiUtils::startsWithRtl(word.data(), RTL_PER_WORD_PROBE_DEPTH);

  const auto pushToken = [&](const std::string_view token, const bool continues, const bool noSpaceBefore,
                             const bool isFocusSuffix) {
    pushWord(token, baseStyle, continues, noSpaceBefore, isFocusSuffix);
  };

  bool effectiveAttachToPrevious = attachToPrevious;
  bool effectiveNoSpaceBefore = false;
  if (attachToPrevious && !wordOffsets.empty() &&
      hasCjkBreakOpportunityBetween(lastCodepoint(wordView(size() - 1)), firstCodepoint(word))) {
    effectiveAttachToPrevious = false;
    effectiveNoSpaceBefore = true;
  }

  // Grow the six token arrays through the shared admission (one 512 B block each).
  const auto ensureTokenCapacity = [&](const size_t additionalTokens) {
    if (additionalTokens == 0) return true;
    return reserveTokens(size() + additionalTokens);
  };

  uint16_t breakOffsets[MAX_CJK_BREAK_OFFSETS];
  const size_t breakCount = cjkCharacterBreakByteOffsets(word, breakOffsets, MAX_CJK_BREAK_OFFSETS);
  if (breakCount > 0) {
    // CJK-heavy paragraphs can push hundreds of tiny tokens quickly when CSS toggles
    // inline styles. Reserve once up front to avoid repeated vector growth reallocations.
    if (!ensureTokenCapacity(breakCount + 1)) return;
    bool firstToken = true;
    size_t tokenStart = 0;
    for (size_t breakIndex = 0; breakIndex < breakCount; ++breakIndex) {
      const size_t breakOffset = breakOffsets[breakIndex];
      if (breakOffset <= tokenStart || breakOffset > word.size()) continue;
      pushToken(word.substr(tokenStart, breakOffset - tokenStart), firstToken ? effectiveAttachToPrevious : false,
                firstToken ? effectiveNoSpaceBefore : true, false);
      firstToken = false;
      tokenStart = breakOffset;
    }
    if (tokenStart < word.size()) {
      pushToken(word.substr(tokenStart), firstToken ? effectiveAttachToPrevious : false,
                firstToken ? effectiveNoSpaceBefore : true, false);
    }
    if (wordStartsRtl) {
      hasRtlWord = true;
    }
    return;
  }

  if (containsCjkBreakableCodepoint(word)) {
    pushToken(word, effectiveAttachToPrevious, effectiveNoSpaceBefore, false);
    if (wordStartsRtl) {
      hasRtlWord = true;
    }
    return;
  }

  // Already-bold text should stay fully bold; focus splitting would make its suffix regular later.
  if (!this->focusReadingEnabled || (baseStyle & EpdFontFamily::BOLD) != 0) {
    pushToken(word, effectiveAttachToPrevious, effectiveNoSpaceBefore, false);
    if (wordStartsRtl) {
      hasRtlWord = true;
    }
    return;
  }

  // --- FOCUS READING LOGIC BELOW ---

  // Worst case: a segment boundary on each byte (highly punctuated UTF-8 text).
  if (!ensureTokenCapacity(word.size())) return;

  // Lambda helper to process and push individual sub-segments of the string
  // Use std::string_view to avoid heap allocations when slicing
  auto processSegment = [&](std::string_view segment, bool isWord, bool attach, bool noSpaceBefore) {
    if (!isWord) {
      // Punctuation and Numbers stay regular
      pushWord(segment, baseStyle, attach, noSpaceBefore, false);
    } else {
      size_t charCount = 0;
      const unsigned char* countPtr = reinterpret_cast<const unsigned char*>(segment.data());
      const unsigned char* countEnd = countPtr + segment.length();

      while (countPtr < countEnd) {
        utf8NextCodepoint(&countPtr);
        charCount++;
      }

      // Target 45% for 1-bold at 4 chars and 3-bold at 7 chars with floor truncation
      constexpr size_t FOCUS_READING_PERCENT = 45;
      size_t targetBoldChars = (charCount * FOCUS_READING_PERCENT) / 100;
      targetBoldChars = std::clamp<size_t>(targetBoldChars, 1, 9);

      if (targetBoldChars >= charCount) {
        // Whole segment is bold - no suffix split needed
        pushWord(segment, static_cast<EpdFontFamily::Style>(baseStyle | EpdFontFamily::BOLD), attach, noSpaceBefore,
                 false);
      } else {
        countPtr = reinterpret_cast<const unsigned char*>(segment.data());
        for (size_t i = 0; i < targetBoldChars; ++i) {
          utf8NextCodepoint(&countPtr);
        }
        size_t splitByteOffset = countPtr - reinterpret_cast<const unsigned char*>(segment.data());

        // Bold prefix
        pushWord(segment.substr(0, splitByteOffset), static_cast<EpdFontFamily::Style>(baseStyle | EpdFontFamily::BOLD),
                 attach, noSpaceBefore, false);

        // Regular suffix - marked so extractLine can merge it back into single TextBlock entry
        pushWord(segment.substr(splitByteOffset), baseStyle, true, false, true);
      }
    }
  };

  // Tokenize the string by alternating states (Word vs. Non-Word)
  const unsigned char* ptr = reinterpret_cast<const unsigned char*>(word.data());
  const unsigned char* end = ptr + word.size();

  const unsigned char* segmentStart = ptr;
  uint32_t firstCp = utf8NextCodepoint(&ptr);  // Consume the first char to determine initial state
  bool inWordSegment = isWordCharacter(firstCp);

  bool isFirstSegment = true;

  while (ptr < end) {
    const unsigned char* currentCpStart = ptr;
    uint32_t cp = utf8NextCodepoint(&ptr);
    bool isWordChar = isWordCharacter(cp);

    // Whenever the character type flips, slice off the segment we just completed and process it
    if (isWordChar != inWordSegment) {
      size_t segmentLen = currentCpStart - segmentStart;
      std::string_view segment(reinterpret_cast<const char*>(segmentStart), segmentLen);

      // Only the very first segment inherits the original attachToPrevious flag.
      // Every subsequent segment MUST attach=true so it glues seamlessly to the prefix.
      processSegment(segment, inWordSegment, isFirstSegment ? effectiveAttachToPrevious : true,
                     isFirstSegment ? effectiveNoSpaceBefore : false);

      // Setup for the next segment
      segmentStart = currentCpStart;
      inWordSegment = isWordChar;
      isFirstSegment = false;
    }
  }

  // Process the final remaining segment
  size_t segmentLen = end - segmentStart;
  std::string_view segment(reinterpret_cast<const char*>(segmentStart), segmentLen);
  processSegment(segment, inWordSegment, isFirstSegment ? effectiveAttachToPrevious : true,
                 isFirstSegment ? effectiveNoSpaceBefore : false);
  if (wordStartsRtl) {
    hasRtlWord = true;
  }
}

int ParsedText::resolveFirstLineIndent(const bool isFirstLine, const GfxRenderer& renderer, const int fontId) const {
  if (!isFirstLine || !isNaturalAlign) {
    return 0;
  }
  if (blockStyle.textIndentDefined) {
    // Preserve structural hanging indents even when decorative indentation is disabled.
    if (blockStyle.textIndent < 0) return blockStyle.textIndent;
    return firstLineIndent ? blockStyle.textIndent : 0;
  }
  if (!firstLineIndent) return 0;

  // Two ideographs match the conventional CJK paragraph indent. Fall back to
  // six spaces for fonts without the probe glyph.
  // Character spacing is included so the indent stays on the same ideograph grid as the following lines.
  const int ideographWidth = renderer.getTextAdvanceX(fontId, "\xE4\xB8\x80", EpdFontFamily::REGULAR);
  if (ideographWidth > 0) return (ideographWidth + blockStyle.characterSpacing) * 2;
  return TextSpacing::scaleWordSpace(renderer.getSpaceWidth(fontId, EpdFontFamily::REGULAR), wordSpacingPercent) * 6;
}
namespace {
template <typename T>
size_t chunkBytes(const SmallChunkArray<T, 512>& array) {
  return array.capacity() * sizeof(T);
}
}  // namespace

// Consumes data to minimize memory usage
void ParsedText::layoutAndExtractLines(const GfxRenderer& renderer, const int fontId, const uint16_t viewportWidth,
                                       const std::function<void(std::unique_ptr<TextBlock>)>& processLine,
                                       const bool includeLastLine, const int8_t characterSpacing,
                                       const uint8_t wordSpacingPercent) {
  if (wordOffsets.empty()) {
    return;
  }
  // [LAY] telemetry: free/maxAlloc plus the per-object capacities that outlive this call.
  const auto bytes = [](const auto& array) {
    return array.capacity() * sizeof(typename std::decay_t<decltype(array)>::value_type);
  };
  const auto layLog = [this, &bytes](const char* stage) {
    LOG_INF("LAY", "stage=%s free=%u maxAlloc=%u words=%u arena=%u off=%u len=%u sty=%u flg=%u scratch=%u", stage,
            static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()),
            static_cast<unsigned>(wordOffsets.size()), static_cast<unsigned>(wordArena.capacityBytes()),
            static_cast<unsigned>(chunkBytes(wordOffsets)), static_cast<unsigned>(chunkBytes(wordLengths)),
            static_cast<unsigned>(chunkBytes(wordStyles)),
            static_cast<unsigned>(chunkBytes(wordContinues) + chunkBytes(wordNoSpaceBefore) +
                                  chunkBytes(wordIsFocusSuffix)),
            static_cast<unsigned>(chunkBytes(reorderedWordsScratch) + chunkBytes(reorderedStylesScratch) +
                                  chunkBytes(reorderedWidthsScratch) + chunkBytes(reorderedContinuesScratch) +
                                  chunkBytes(reorderedNoSpaceBeforeScratch) + chunkBytes(reorderedFocusSuffixScratch) +
                                  chunkBytes(visualOrderScratch)));
  };
  layLog("enter");
  // Stamped here rather than at construction: the parser replaces blockStyle as CSS resolves.
  blockStyle.characterSpacing = characterSpacing;
  this->wordSpacingPercent = wordSpacingPercent;

  // Per-paragraph RTL auto-detection: only when CSS/HTML didn't explicitly set direction.
  // Explicit dir="ltr" must be respected and not overridden by content heuristic.
  if (!blockStyle.directionDefined && hasRtlWord) {
    // Check the first few words for RTL letter codepoints (no heap allocation).
    const size_t wordsToScan = std::min(size(), RTL_PARAGRAPH_PROBE_WORDS);
    for (size_t i = 0; i < wordsToScan; ++i) {
      const std::string_view word = wordView(i);
      if (BidiUtils::startsWithRtl(word.data(), BidiUtils::RTL_PARAGRAPH_PROBE_DEPTH)) {
        blockStyle.isRtl = true;
        break;
      }
    }
  }

  isNaturalAlign =
      blockStyle.alignment == CssTextAlign::Justify ||
      (blockStyle.isRtl ? blockStyle.alignment == CssTextAlign::Right : blockStyle.alignment == CssTextAlign::Left);

  // Ensure SD card font glyph metrics are loaded before measuring word widths.
  // For flash-based fonts isSdCardFont() returns false and this block is skipped
  // entirely 鈥?no heap allocation. For SD card fonts this reads glyph metadata
  // (advanceX only, no bitmaps) for all unique codepoints in this paragraph so
  // that calculateWordWidths() can measure text without on-demand SD I/O.
  if (renderer.isSdCardFont(fontId)) {
    // The bounded advance table is paragraph-local for SD fonts. A Chinese
    // chapter can contain thousands of distinct ideographs; accumulating the
    // whole chapter fills the 768-entry table and makes later paragraphs fall
    // back to one random SD read per glyph. Resetting advances here preserves
    // the page bitmap prewarm while keeping every paragraph on the batched
    // metadata path.
    renderer.resetSdCardFontAdvances(fontId);
    // Style mask: only ask the SD font to load advances for styles actually
    // used in this paragraph. Style index is the low two bits (regular/bold/
    // italic/bold-italic); the underline bit is irrelevant to advance metrics.
    uint8_t styleMask = 0;
    for (auto s : wordStyles) {
      styleMask |= static_cast<uint8_t>(1u << (static_cast<uint8_t>(s) & 0x03));
    }
    if (styleMask == 0) styleMask = 0x01;  // defensive: regular only
    renderer.ensureSdCardFontReady(fontId, &ParsedText::wordAt, const_cast<ParsedText*>(this),
                                   static_cast<uint32_t>(size()), hyphenationEnabled, styleMask);
  }

  layLog("after-sdfont-ready");
  const int pageWidth = viewportWidth;
  auto wordWidths = calculateWordWidths(renderer, fontId);
  if (wordWidths.size() == 0) return;  // no width block: leave the tokens for a later pass

  LineBreaks lineBreakIndices;
  if (hyphenationEnabled) {
    // Use greedy layout that can split words mid-loop when a hyphenated prefix fits.
    lineBreakIndices =
        computeHyphenatedLineBreaks(renderer, fontId, pageWidth, wordWidths, wordContinues, wordNoSpaceBefore);
  } else {
    lineBreakIndices = computeLineBreaks(renderer, fontId, pageWidth, wordWidths, wordContinues, wordNoSpaceBefore);
  }
  layLog("after-linebreaks");
  if (lineBreakIndices.empty()) return;  // no break block admitted: keep the tokens for a later pass
  const size_t lineCount = includeLastLine ? lineBreakIndices.size() : lineBreakIndices.size() - 1;

  for (size_t i = 0; i < lineCount; ++i) {
    extractLine(i, pageWidth, wordWidths, wordContinues, wordNoSpaceBefore, lineBreakIndices, processLine, renderer,
                fontId);
  }

  layLog("after-lines");
  // Remove consumed words so size() reflects only remaining words
  if (lineCount > 0) {
    const size_t consumed = lineBreakIndices[lineCount - 1];
    eraseFront(consumed);
  }
  layLog("exit");
}

WordWidths ParsedText::calculateWordWidths(const GfxRenderer& renderer, const int fontId) {
  WordWidths wordWidths;
  for (size_t i = 0; i < size(); ++i) {
    // Each 512 B block holds 256 widths; a refused block stops measuring instead of
    // aborting, and the caller lays out only the words that have a width.
    if (i >= wordWidths.size() && !wordWidths.resize(wordWidths.size() + 1)) {
      ++tokenCapacityDrops_;
      LOG_ERR("PTX", "Word width block refused: need=%u maxAlloc=%u measured=%u words=%u",
              static_cast<unsigned>(SmallChunkArray<uint16_t, 512>::kElementsPerBlock * sizeof(uint16_t)),
              static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)), static_cast<unsigned>(i),
              static_cast<unsigned>(size()));
      break;
    }
    wordWidths[i] =
        measureWordWidth(renderer, fontId, wordView(i), wordStyles[i], blockStyle.characterSpacing, wordSpacingPercent);
  }
  return wordWidths;
}

LineBreaks ParsedText::computeLineBreaks(const GfxRenderer& renderer, const int fontId, const int pageWidth,
                                         WordWidths& wordWidths, const TokenFlags& continuesVec,
                                         const TokenFlags& noSpaceBeforeVec) {
  if (wordOffsets.empty()) {
    return LineBreaks{};
  }

  const int firstLineIndent = resolveFirstLineIndent(true, renderer, fontId);

  // Ensure any word that would overflow even as the first entry on a line is split using fallback hyphenation.
  for (size_t i = 0; i < wordWidths.size(); ++i) {
    // First word needs to fit in reduced width if there's an indent
    const int effectiveWidth = i == 0 ? pageWidth - firstLineIndent : pageWidth;
    while (wordWidths[i] > effectiveWidth) {
      if (!hyphenateWordAtIndex(i, effectiveWidth, renderer, fontId, wordWidths, /*allowFallbackBreaks=*/true)) {
        break;
      }
    }
  }

  // Words without a measured width (block refused) stay for a later pass.
  const size_t totalWordCount = wordWidths.size();

  // DP table to store the minimum badness (cost) of lines starting at index i
  SmallChunkArray<int, 512> dp;
  // 'ans[i]' stores the index 'j' of the *last word* in the optimal line starting at 'i'
  SmallChunkArray<size_t, 512> ans;
  if (!dp.resize(totalWordCount) || !ans.resize(totalWordCount)) {
    ++tokenCapacityDrops_;
    LOG_ERR("PTX", "Line break table refused: words=%u maxAlloc=%u", static_cast<unsigned>(totalWordCount),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
    return LineBreaks{};
  }
  LOG_INF("LAY", "stage=dp-tables words=%u dp=%u ans=%u free=%u maxAlloc=%u", static_cast<unsigned>(totalWordCount),
          static_cast<unsigned>(dp.capacity() * sizeof(int)), static_cast<unsigned>(ans.capacity() * sizeof(size_t)),
          static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()));

  // Base Case
  dp[totalWordCount - 1] = 0;
  ans[totalWordCount - 1] = totalWordCount - 1;

  for (int i = totalWordCount - 2; i >= 0; --i) {
    int currlen = 0;
    dp[i] = MAX_COST;

    // First line has reduced width due to text-indent
    const int effectivePageWidth = i == 0 ? pageWidth - firstLineIndent : pageWidth;

    for (size_t j = i; j < totalWordCount; ++j) {
      // Add space before word j, unless it's the first word on the line or a continuation
      int gap = 0;
      if (j > static_cast<size_t>(i) && noSpaceBeforeVec[j]) {
        gap = noSpaceGap(wordView(j - 1), wordView(j), blockStyle.characterSpacing);
      } else if (j > static_cast<size_t>(i) && !continuesVec[j]) {
        gap = TextSpacing::scaleWordSpace(renderer.getSpaceAdvance(fontId, lastCodepoint(wordView(j - 1)),
                                                                   firstCodepoint(wordView(j)), wordStyles[j - 1]),
                                          wordSpacingPercent);
      } else if (j > static_cast<size_t>(i) && continuesVec[j]) {
        // Cross-boundary kerning for continuation words (e.g. nonbreaking spaces, attached punctuation)
        gap = renderer.getKerning(fontId, lastCodepoint(wordView(j - 1)), firstCodepoint(wordView(j)),
                                  wordStyles[j - 1], blockStyle.characterSpacing);
      }
      currlen += wordWidths[j] + gap;

      if (currlen > effectivePageWidth) {
        break;
      }

      // Cannot break after word j if the next word attaches to it (continuation group)
      if (j + 1 < totalWordCount && continuesVec[j + 1]) {
        continue;
      }

      int cost;
      if (j == totalWordCount - 1) {
        cost = 0;  // Last line
      } else {
        const int remainingSpace = effectivePageWidth - currlen;
        // Use long long for the square to prevent overflow
        const long long cost_ll = static_cast<long long>(remainingSpace) * remainingSpace + dp[j + 1];

        if (cost_ll > MAX_COST) {
          cost = MAX_COST;
        } else {
          cost = static_cast<int>(cost_ll);
        }
      }

      if (cost < dp[i]) {
        dp[i] = cost;
        ans[i] = j;  // j is the index of the last word in this optimal line
      }
    }

    // Handle oversized word: if no valid configuration found, force single-word line
    // This prevents cascade failure where one oversized word breaks all preceding words
    if (dp[i] == MAX_COST) {
      ans[i] = i;  // Just this word on its own line
      // Inherit cost from next word to allow subsequent words to find valid configurations
      if (i + 1 < static_cast<int>(totalWordCount)) {
        dp[i] = dp[i + 1];
      } else {
        dp[i] = 0;
      }
    }
  }

  // Stores the index of the word that starts the next line (last_word_index + 1)
  LineBreaks lineBreakIndices;
  size_t currentWordIndex = 0;

  while (currentWordIndex < totalWordCount) {
    size_t nextBreakIndex = ans[currentWordIndex] + 1;

    // Safety check: prevent infinite loop if nextBreakIndex doesn't advance
    if (nextBreakIndex <= currentWordIndex) {
      // Force advance by at least one word to avoid infinite loop
      nextBreakIndex = currentWordIndex + 1;
    }

    if (!lineBreakIndices.push_back(nextBreakIndex)) {
      ++tokenCapacityDrops_;
      LOG_ERR("PTX", "Line break block refused: words=%u maxAlloc=%u", static_cast<unsigned>(totalWordCount),
              static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
      break;
    }
    currentWordIndex = nextBreakIndex;
  }

  return lineBreakIndices;
}

// Builds break indices while opportunistically splitting the word that would overflow the current line.
LineBreaks ParsedText::computeHyphenatedLineBreaks(const GfxRenderer& renderer, const int fontId, const int pageWidth,
                                                   WordWidths& wordWidths, const TokenFlags& continuesVec,
                                                   const TokenFlags& noSpaceBeforeVec) {
  const int firstLineIndent = resolveFirstLineIndent(true, renderer, fontId);

  LineBreaks lineBreakIndices;
  size_t currentIndex = 0;
  bool isFirstLine = true;

  while (currentIndex < wordWidths.size()) {
    const size_t lineStart = currentIndex;
    int lineWidth = 0;

    // First line has reduced width due to text-indent
    const int effectivePageWidth = isFirstLine ? pageWidth - firstLineIndent : pageWidth;

    // Consume as many words as possible for current line, splitting when prefixes fit
    while (currentIndex < wordWidths.size()) {
      const bool isFirstWord = currentIndex == lineStart;
      int spacing = 0;
      if (!isFirstWord && noSpaceBeforeVec[currentIndex]) {
        spacing = noSpaceGap(wordView(currentIndex - 1), wordView(currentIndex), blockStyle.characterSpacing);
      } else if (!isFirstWord && !continuesVec[currentIndex]) {
        spacing = TextSpacing::scaleWordSpace(
            renderer.getSpaceAdvance(fontId, lastCodepoint(wordView(currentIndex - 1)),
                                     firstCodepoint(wordView(currentIndex)), wordStyles[currentIndex - 1]),
            wordSpacingPercent);
      } else if (!isFirstWord && continuesVec[currentIndex]) {
        // Cross-boundary kerning for continuation words (e.g. nonbreaking spaces, attached punctuation)
        spacing = renderer.getKerning(fontId, lastCodepoint(wordView(currentIndex - 1)),
                                      firstCodepoint(wordView(currentIndex)), wordStyles[currentIndex - 1],
                                      blockStyle.characterSpacing);
      }
      const int candidateWidth = spacing + wordWidths[currentIndex];

      // Word fits on current line
      if (lineWidth + candidateWidth <= effectivePageWidth) {
        lineWidth += candidateWidth;
        ++currentIndex;
        continue;
      }

      // Word would overflow 鈥?try to split based on hyphenation points
      const int availableWidth = effectivePageWidth - lineWidth - spacing;
      const bool allowFallbackBreaks = isFirstWord;  // Only for first word on line

      if (availableWidth > 0 &&
          hyphenateWordAtIndex(currentIndex, availableWidth, renderer, fontId, wordWidths, allowFallbackBreaks)) {
        // Prefix now fits; append it to this line and move to next line
        lineWidth += spacing + wordWidths[currentIndex];
        ++currentIndex;
        break;
      }

      // Could not split: force at least one word per line to avoid infinite loop
      if (currentIndex == lineStart) {
        lineWidth += candidateWidth;
        ++currentIndex;
      }
      break;
    }

    // Don't break before a continuation word (e.g., orphaned "?" after "question").
    // Backtrack to the start of the continuation group so the whole group moves to the next line.
    while (currentIndex > lineStart + 1 && currentIndex < wordWidths.size() && continuesVec[currentIndex]) {
      --currentIndex;
    }

    if (!lineBreakIndices.push_back(currentIndex)) {
      ++tokenCapacityDrops_;
      LOG_ERR("PTX", "Line break block refused: words=%u maxAlloc=%u", static_cast<unsigned>(wordWidths.size()),
              static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
      break;
    }
    isFirstLine = false;
  }

  return lineBreakIndices;
}

// Splits words[wordIndex] into prefix (adding a hyphen only when needed) and remainder when a legal breakpoint fits the
// available width.
bool ParsedText::hyphenateWordAtIndex(const size_t wordIndex, const int availableWidth, const GfxRenderer& renderer,
                                      const int fontId, WordWidths& wordWidths, const bool allowFallbackBreaks) {
  // Guard against invalid indices or zero available width before attempting to split.
  if (availableWidth <= 0 || wordIndex >= size()) {
    return false;
  }

  const std::string_view word = wordView(wordIndex);
  const auto style = wordStyles[wordIndex];

  // Collect candidate breakpoints (byte offsets and hyphen requirements).
  auto breakInfos = Hyphenator::breakOffsets(word, allowFallbackBreaks);
  if (breakInfos.empty()) {
    return false;
  }

  size_t chosenOffset = 0;
  int chosenWidth = -1;
  bool chosenNeedsHyphen = true;

  // Iterate over each legal breakpoint and retain the widest prefix that still fits.
  for (const auto& info : breakInfos) {
    const size_t offset = info.byteOffset;
    if (offset == 0 || offset >= word.size()) {
      continue;
    }

    const bool needsHyphen = info.requiresInsertedHyphen;
    const int prefixWidth = measureWordWidth(renderer, fontId, word.substr(0, offset), style,
                                             blockStyle.characterSpacing, wordSpacingPercent, needsHyphen);
    if (prefixWidth > availableWidth || prefixWidth <= chosenWidth) {
      continue;  // Skip if too wide or not an improvement
    }

    chosenWidth = prefixWidth;
    chosenOffset = offset;
    chosenNeedsHyphen = needsHyphen;
  }

  if (chosenWidth < 0) {
    // No hyphenation point produced a prefix that fits in the remaining space.
    return false;
  }

  const int naturalSpaceWidth = renderer.getSpaceWidth(fontId, style);
  const int excessiveRaggedGap = naturalSpaceWidth > 0 ? naturalSpaceWidth * 2 : 16;
  if (availableWidth - chosenWidth > excessiveRaggedGap) {
    const auto mergedBreakInfos = Hyphenator::breakOffsets(word, /*includeFallback=*/true, /*mergeFallback=*/true);
    for (const auto& info : mergedBreakInfos) {
      const size_t offset = info.byteOffset;
      if (offset == 0 || offset >= word.size()) {
        continue;
      }

      const bool needsHyphen = info.requiresInsertedHyphen;
      const int prefixWidth = measureWordWidth(renderer, fontId, word.substr(0, offset), style,
                                               blockStyle.characterSpacing, wordSpacingPercent, needsHyphen);
      if (prefixWidth > availableWidth || prefixWidth <= chosenWidth) {
        continue;
      }

      chosenWidth = prefixWidth;
      chosenOffset = offset;
      chosenNeedsHyphen = needsHyphen;
    }
  }

  // Every growth this split performs (arena, six token vectors, width vector) has to be
  // admitted before the first mutation, or a refused allocation aborts the firmware
  // halfway through the split. Refusing leaves the word unsplit: it stays on the page
  // intact, which is the safe degradation.
  if (!reserveTokens(size() + 1)) return false;
  // One more width only needs a block when the current one is full; admit that block
  // before any mutation so a refusal leaves the word unsplit.
  constexpr size_t kWidthBlockBytes = SmallChunkArray<uint16_t, 512>::kElementsPerBlock * sizeof(uint16_t);
  if (!wordWidths.canAppendOne() && !heapAllowsGrowth(kWidthBlockBytes)) {
    ++tokenCapacityDrops_;
    return false;
  }

  // Both halves must fit before the first is appended: a half-applied split would drop the
  // remainder of the word from the page instead of leaving it intact.
  const size_t splitChars = word.size() + (chosenNeedsHyphen ? 1u : 0u);
  if (!wordArena.canAppend(splitChars + 1)) {  // both halves plus their two terminators
    ++tokenCapacityDrops_;
    return false;
  }

  // Split the word at the selected breakpoint and append a hyphen if required. The prefix
  // goes through a stack buffer so the split does not allocate a std::string per attempt.
  char prefixBuf[MAX_WORD_SIZE + 2];
  size_t prefixLength = chosenOffset;
  if (prefixLength + (chosenNeedsHyphen ? 1u : 0u) + 1 > sizeof(prefixBuf)) {
    ++tokenCapacityDrops_;
    LOG_ERR("PTX", "Word too long to hyphenate: %u bytes", static_cast<unsigned>(word.size()));
    return false;
  }
  memcpy(prefixBuf, word.data(), prefixLength);
  if (chosenNeedsHyphen) {
    prefixBuf[prefixLength++] = '-';
  }
  replaceWord(wordIndex, std::string_view(prefixBuf, prefixLength));

  // Insert the remainder word (with matching style and continuation flag) directly after the prefix.
  const std::string_view remainder = word.substr(chosenOffset);
  uint32_t remainderOffset = 0;
  if (!wordArena.append(remainder, remainderOffset)) {
    ++wordArenaDrops_;
    return false;
  }
  // Capacity was admitted above, so every insert below fits into existing blocks; the
  // results are still checked together so a broken invariant is counted, not ignored.
  const bool offsetsInsOk = wordOffsets.insert(wordIndex + 1, remainderOffset);
  const bool lengthsInsOk = wordLengths.insert(wordIndex + 1, static_cast<uint16_t>(remainder.size()));
  const bool stylesInsOk = wordStyles.insert(wordIndex + 1, style);
  // The hyphen remainder is not a focus suffix - it starts fresh on the next line.
  const bool focusInsOk = wordIsFocusSuffix.insert(wordIndex + 1, false);
  if (!(offsetsInsOk && lengthsInsOk && stylesInsOk && focusInsOk)) {
    ++tokenCapacityDrops_;
    return false;
  }

  // Continuation flag handling after splitting a word into prefix + remainder.
  //
  // The prefix keeps the original word's continuation flag so that no-break-space groups
  // stay linked. The remainder always gets continues=false because it starts on the next
  // line and is not attached to the prefix.
  //
  // Example: "200&#xA0;Quadratkilometer" produces tokens:
  //   [0] "200"               continues=false
  //   [1] " "                 continues=true
  //   [2] "Quadratkilometer"  continues=true   <-- the word being split
  //
  // After splitting "Quadratkilometer" at "Quadrat-" / "kilometer":
  //   [0] "200"         continues=false
  //   [1] " "           continues=true
  //   [2] "Quadrat-"    continues=true   (KEPT 鈥?still attached to the no-break group)
  //   [3] "kilometer"   continues=false  (NEW 鈥?starts fresh on the next line)
  //
  // This lets the backtracking loop keep the entire prefix group ("200 Quadrat-") on one
  // line, while "kilometer" moves to the next line.
  // wordContinues[wordIndex] is intentionally left unchanged 鈥?the prefix keeps its original attachment.
  // The width slot goes first: if the block for it cannot be taken, the word stays whole
  // and none of the token vectors below have been touched yet.
  const uint16_t remainderWidth =
      measureWordWidth(renderer, fontId, remainder, style, blockStyle.characterSpacing, wordSpacingPercent);
  if (!wordWidths.insert(wordIndex + 1, remainderWidth)) {
    ++tokenCapacityDrops_;
    return false;
  }
  wordWidths[wordIndex] = static_cast<uint16_t>(chosenWidth);
  const bool continuesInsOk = wordContinues.insert(wordIndex + 1, false);
  const bool noSpaceInsOk = wordNoSpaceBefore.insert(wordIndex + 1, false);
  if (!(continuesInsOk && noSpaceInsOk)) {
    ++tokenCapacityDrops_;
    return false;
  }
  return true;
}

void ParsedText::extractLine(const size_t breakIndex, const int pageWidth, const WordWidths& wordWidths,
                             const TokenFlags& continuesVec, const TokenFlags& noSpaceBeforeVec,
                             const LineBreaks& lineBreakIndices,
                             const std::function<void(std::unique_ptr<TextBlock>)>& processLine,
                             const GfxRenderer& renderer, const int fontId) {
  const size_t lineBreak = lineBreakIndices[breakIndex];
  const size_t lastBreakAt = breakIndex > 0 ? lineBreakIndices[breakIndex - 1] : 0;
  const size_t lineWordCount = lineBreak - lastBreakAt;

  const int firstLineIndent = resolveFirstLineIndent(breakIndex == 0, renderer, fontId);

  // Line columns are block-chained views; TextBlock copies them into its own arena.
  TextBlockWords lineWords;
  TextBlockStyles lineWordStyles;
  if (!lineWords.reserve(lineWordCount) || !lineWordStyles.reserve(lineWordCount)) {
    ++tokenCapacityDrops_;
    LOG_ERR("PTX", "Line scratch refused: words=%u maxAlloc=%u", static_cast<unsigned>(lineWordCount),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
    return;
  }
  // Line-local byte pool for text that does not live in the arena (soft-hyphen-stripped
  // and focus-merged words). It must outlive processLine, so it lives in this scope, and
  // one 512 B block holds several short words without any word straddling two blocks.
  constexpr size_t kLinePoolBlockBytes = SmallChunkArray<char, 512>::kElementsPerBlock;
  SmallChunkArray<char, 512> lineTextPool;
  const auto reserveLineText = [&](const size_t bytes, char*& dest) -> bool {
    if (bytes > kLinePoolBlockBytes) return false;
    size_t start = lineTextPool.size();
    const size_t withinBlock = start % kLinePoolBlockBytes;
    if (withinBlock + bytes > kLinePoolBlockBytes) start += kLinePoolBlockBytes - withinBlock;
    if (!lineTextPool.resize(start + bytes)) return false;
    dest = &lineTextPool[start];
    return true;
  };
  for (size_t i = 0; i < lineWordCount; ++i) {
    std::string_view word = wordView(lastBreakAt + i);
    if (containsSoftHyphen(word)) {
      char* dest = nullptr;
      if (!reserveLineText(word.size(), dest)) {
        ++tokenCapacityDrops_;
        LOG_ERR("PTX", "Line text scratch refused: words=%u maxAlloc=%u", static_cast<unsigned>(lineWordCount),
                static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
        return;
      }
      size_t length = 0;
      for (size_t j = 0; j < word.size();) {
        if (word[j] == SOFT_HYPHEN_UTF8[0] && j + 1 < word.size() && word[j + 1] == SOFT_HYPHEN_UTF8[1]) {
          j += SOFT_HYPHEN_BYTES;
          continue;
        }
        dest[length++] = word[j++];
      }
      word = std::string_view(dest, length);
    }
    lineWords.push_back(word);
    lineWordStyles.push_back(wordStyles[lastBreakAt + i]);
  }

  // Calculate total word width for this line, count actual word gaps,
  // and accumulate total natural gap widths (including space kerning adjustments).
  int lineWordWidthSum = 0;
  size_t actualGapCount = 0;
  int totalNaturalGaps = 0;

  for (size_t wordIdx = 0; wordIdx < lineWordCount; wordIdx++) {
    lineWordWidthSum += wordWidths[lastBreakAt + wordIdx];
    // Count gaps: each word after the first creates a gap, unless it's a continuation
    if (wordIdx > 0 && noSpaceBeforeVec[lastBreakAt + wordIdx]) {
      // Unicode break opportunity with no inserted Latin-style space. It is still
      // a stretchable gap for justified CJK/Korean text.
      actualGapCount++;
      totalNaturalGaps += noSpaceGap(lineWords[wordIdx - 1], lineWords[wordIdx], blockStyle.characterSpacing);
    } else if (wordIdx > 0 && !continuesVec[lastBreakAt + wordIdx]) {
      actualGapCount++;
      totalNaturalGaps += TextSpacing::scaleWordSpace(
          renderer.getSpaceAdvance(fontId, lastCodepoint(lineWords[wordIdx - 1]), firstCodepoint(lineWords[wordIdx]),
                                   lineWordStyles[wordIdx - 1]),
          wordSpacingPercent);
    } else if (wordIdx > 0 && continuesVec[lastBreakAt + wordIdx]) {
      // Non-breaking space tokens (" " with continues=true) are visible, stretchable spaces 鈥?
      // count them as justifiable gaps so justifyExtra is distributed to them too.
      if (lineWords[wordIdx] == " ") {
        actualGapCount++;
      }
      // Cross-boundary kerning for continuation words (e.g. nonbreaking spaces, attached punctuation)
      totalNaturalGaps +=
          renderer.getKerning(fontId, lastCodepoint(lineWords[wordIdx - 1]), firstCodepoint(lineWords[wordIdx]),
                              lineWordStyles[wordIdx - 1], blockStyle.characterSpacing);
    }
  }

  // Calculate spacing (account for indent reducing effective page width on first line)
  const int effectivePageWidth = pageWidth - firstLineIndent;
  const bool isLastLine = breakIndex == lineBreakIndices.size() - 1;

  // For RTL, implicit/default Left alignment becomes Right alignment.
  // Explicit text-align:left must remain left for CSS correctness.
  const CssTextAlign effectiveAlignment =
      (blockStyle.isRtl && !blockStyle.textAlignDefined && blockStyle.alignment == CssTextAlign::Left)
          ? CssTextAlign::Right
          : blockStyle.alignment;

  // For justified text, compute per-gap extra to distribute remaining space evenly
  const int spareSpace = effectivePageWidth - lineWordWidthSum - totalNaturalGaps;
  const int justifyExtra = (effectiveAlignment == CssTextAlign::Justify && !isLastLine)
                               ? computeJustifyExtra(spareSpace, actualGapCount)
                               : 0;

  // BiDi processing: reorder words with UAX#9 in full-line context.
  visualOrderScratch.clear();
  // Skip expensive visual-order resolution for pure LTR paragraphs that have no RTL words.
  const bool shouldResolveVisualOrder = blockStyle.isRtl || hasRtlWord;
  bool willReorder = false;
  if (shouldResolveVisualOrder) {
    if (!visualOrderScratch.reserve(lineWordCount)) {
      ++tokenCapacityDrops_;
      LOG_ERR("PTX", "Visual order scratch refused: words=%u maxAlloc=%u", static_cast<unsigned>(lineWordCount),
              static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
    } else {
      willReorder = BidiUtils::computeVisualWordOrder(lineWords, blockStyle.isRtl, visualOrderScratch);
    }
  }

  TextBlockXPos lineXPos;
  if (!lineXPos.reserve(lineWordCount)) {
    ++tokenCapacityDrops_;
    LOG_ERR("PTX", "Line xpos scratch refused: words=%u maxAlloc=%u", static_cast<unsigned>(lineWordCount),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
    return;
  }

  if (willReorder) {
    const size_t reorderCount = visualOrderScratch.size();
    reorderedWordsScratch.clear();
    reorderedStylesScratch.clear();
    reorderedWidthsScratch.clear();
    reorderedContinuesScratch.clear();
    reorderedNoSpaceBeforeScratch.clear();
    reorderedFocusSuffixScratch.clear();
    const bool wordsOk = reorderedWordsScratch.reserve(reorderCount);
    const bool stylesOk = reorderedStylesScratch.reserve(reorderCount);
    const bool widthsOk = reorderedWidthsScratch.reserve(reorderCount);
    const bool continuesOk = reorderedContinuesScratch.reserve(reorderCount);
    const bool noSpaceOk = reorderedNoSpaceBeforeScratch.reserve(reorderCount);
    const bool focusOk = reorderedFocusSuffixScratch.reserve(reorderCount);
    if (!(wordsOk && stylesOk && widthsOk && continuesOk && noSpaceOk && focusOk)) {
      ++tokenCapacityDrops_;
      LOG_ERR("PTX", "Reorder scratch refused: words=%u maxAlloc=%u", static_cast<unsigned>(reorderCount),
              static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
      return;
    }

    bool scratchOk = true;
    for (size_t i = 0; i < reorderCount; ++i) {
      const uint16_t src = visualOrderScratch[i];
      scratchOk &= reorderedWordsScratch.push_back(lineWords[src]);
      scratchOk &= reorderedStylesScratch.push_back(lineWordStyles[src]);
      scratchOk &= reorderedWidthsScratch.push_back(wordWidths[lastBreakAt + src]);
      scratchOk &= reorderedFocusSuffixScratch.push_back(wordIsFocusSuffix[lastBreakAt + src]);

      // Continuation means "no break/gap between two adjacent logical tokens".
      // After visual reordering (common in RTL), an adjacent logical pair can appear
      // as either (prev -> curr) or (curr -> prev) in visual order; preserve both.
      bool continues = false;
      if (i > 0) {
        const size_t prevSrc = visualOrderScratch[i - 1];
        const size_t currSrc = src;
        const bool forwardAdjacent = currSrc == prevSrc + 1;
        const bool reverseAdjacent = prevSrc == currSrc + 1;

        if (forwardAdjacent && continuesVec[lastBreakAt + currSrc]) {
          continues = true;
        } else if (reverseAdjacent && continuesVec[lastBreakAt + prevSrc]) {
          continues = true;
        }
      }
      scratchOk &= reorderedContinuesScratch.push_back(continues);
      scratchOk &= reorderedNoSpaceBeforeScratch.push_back(!continues && noSpaceBeforeVec[lastBreakAt + src]);
    }
    if (!scratchOk) {
      ++tokenCapacityDrops_;
      LOG_ERR("PTX", "Reorder scratch push refused: words=%u maxAlloc=%u", static_cast<unsigned>(reorderCount),
              static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
      return;
    }

    int reorderedWordWidthSum = 0;
    size_t reorderedGapCount = 0;
    int reorderedNaturalGaps = 0;
    for (size_t wordIdx = 0; wordIdx < reorderedWidthsScratch.size(); wordIdx++) {
      reorderedWordWidthSum += reorderedWidthsScratch[wordIdx];
      if (wordIdx > 0 && reorderedNoSpaceBeforeScratch[wordIdx]) {
        // Unicode break opportunity with no inserted Latin-style space. It is still
        // a stretchable gap for justified CJK/Korean text.
        reorderedGapCount++;
        reorderedNaturalGaps +=
            noSpaceGap(reorderedWordsScratch[wordIdx - 1], reorderedWordsScratch[wordIdx], blockStyle.characterSpacing);
      } else if (wordIdx > 0 && !reorderedContinuesScratch[wordIdx]) {
        reorderedGapCount++;
        reorderedNaturalGaps += TextSpacing::scaleWordSpace(
            renderer.getSpaceAdvance(fontId, lastCodepoint(reorderedWordsScratch[wordIdx - 1]),
                                     firstCodepoint(reorderedWordsScratch[wordIdx]),
                                     reorderedStylesScratch[wordIdx - 1]),
            wordSpacingPercent);
      } else if (wordIdx > 0 && reorderedContinuesScratch[wordIdx]) {
        if (reorderedWordsScratch[wordIdx] == " ") {
          reorderedGapCount++;
        }
        reorderedNaturalGaps += renderer.getKerning(fontId, lastCodepoint(reorderedWordsScratch[wordIdx - 1]),
                                                    firstCodepoint(reorderedWordsScratch[wordIdx]),
                                                    reorderedStylesScratch[wordIdx - 1], blockStyle.characterSpacing);
      }
    }

    const int reorderedSpare = effectivePageWidth - reorderedWordWidthSum - reorderedNaturalGaps;
    const int reorderedJustifyExtra = (effectiveAlignment == CssTextAlign::Justify && !isLastLine)
                                          ? computeJustifyExtra(reorderedSpare, reorderedGapCount)
                                          : 0;

    const int justifyContribution = (effectiveAlignment == CssTextAlign::Justify && !isLastLine)
                                        ? reorderedJustifyExtra * static_cast<int>(reorderedGapCount)
                                        : 0;
    const int contentWidth = reorderedWordWidthSum + reorderedNaturalGaps + justifyContribution;

    int xpos = 0;
    if (blockStyle.isRtl) {
      if (effectiveAlignment == CssTextAlign::Right || effectiveAlignment == CssTextAlign::Justify) {
        xpos = effectivePageWidth - contentWidth;
      } else if (effectiveAlignment == CssTextAlign::Center) {
        xpos = (effectivePageWidth - contentWidth) / 2;
      }
    } else {
      xpos = firstLineIndent;
      if (effectiveAlignment == CssTextAlign::Right) {
        xpos = effectivePageWidth - contentWidth;
      } else if (effectiveAlignment == CssTextAlign::Center) {
        xpos = (effectivePageWidth - contentWidth) / 2;
      }
    }

    for (size_t wordIdx = 0; wordIdx < reorderedWidthsScratch.size(); wordIdx++) {
      lineXPos.push_back(static_cast<int16_t>(xpos));
      xpos += reorderedWidthsScratch[wordIdx];

      const bool nextIsContinuation =
          wordIdx + 1 < reorderedWidthsScratch.size() && reorderedContinuesScratch[wordIdx + 1];
      if (nextIsContinuation) {
        int advance = renderer.getKerning(fontId, lastCodepoint(reorderedWordsScratch[wordIdx]),
                                          firstCodepoint(reorderedWordsScratch[wordIdx + 1]),
                                          reorderedStylesScratch[wordIdx], blockStyle.characterSpacing);
        // wordIdx > 0 mirrors the gap accounting above (which skips index 0): a leading
        // no-break space must not receive justifyExtra, or the line over-stretches by one
        // gap and the last word is pushed past the right margin (issue #2185).
        if (wordIdx > 0 && reorderedWordsScratch[wordIdx] == " " && reorderedContinuesScratch[wordIdx] &&
            effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
          advance += reorderedJustifyExtra;
        }
        xpos += advance;
      } else if (wordIdx + 1 < reorderedWidthsScratch.size()) {
        const bool nextNoSpace = reorderedNoSpaceBeforeScratch[wordIdx + 1];
        int gap = nextNoSpace ? noSpaceGap(reorderedWordsScratch[wordIdx], reorderedWordsScratch[wordIdx + 1],
                                           blockStyle.characterSpacing)
                              : TextSpacing::scaleWordSpace(
                                    renderer.getSpaceAdvance(fontId, lastCodepoint(reorderedWordsScratch[wordIdx]),
                                                             firstCodepoint(reorderedWordsScratch[wordIdx + 1]),
                                                             reorderedStylesScratch[wordIdx]),
                                    wordSpacingPercent);
        if (effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
          gap += reorderedJustifyExtra;
        }
        xpos += gap;
      }
    }

    lineWords.swap(reorderedWordsScratch);
    lineWordStyles.swap(reorderedStylesScratch);
  } else {
    // Standard LTR/RTL positioning loop when no visual reordering is needed
    if (blockStyle.isRtl) {
      // RTL: position words from right to left
      int xpos = effectivePageWidth;
      if (effectiveAlignment == CssTextAlign::Left) {
        // Explicit left alignment in RTL context
        xpos = lineWordWidthSum + totalNaturalGaps;
      } else if (effectiveAlignment == CssTextAlign::Center) {
        xpos = (effectivePageWidth + lineWordWidthSum + totalNaturalGaps) / 2;
      }
      // For Right and Justify, start from right edge (xpos = effectivePageWidth)

      for (size_t wordIdx = 0; wordIdx < lineWordCount; wordIdx++) {
        xpos -= wordWidths[lastBreakAt + wordIdx];
        lineXPos.push_back(static_cast<int16_t>(xpos));

        const bool nextIsContinuation = wordIdx + 1 < lineWordCount && continuesVec[lastBreakAt + wordIdx + 1];
        if (nextIsContinuation) {
          // Cross-boundary kerning for continuation words
          int advance =
              renderer.getKerning(fontId, lastCodepoint(lineWords[wordIdx]), firstCodepoint(lineWords[wordIdx + 1]),
                                  lineWordStyles[wordIdx], blockStyle.characterSpacing);
          // wordIdx > 0: see the LTR branch 鈥?a leading no-break space is not a justifiable gap.
          if (wordIdx > 0 && lineWords[wordIdx] == " " && continuesVec[lastBreakAt + wordIdx] &&
              effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
            advance += justifyExtra;
          }
          xpos -= advance;
        } else {
          int gap = 0;
          bool nextNoSpace = false;
          if (wordIdx + 1 < lineWordCount) {
            nextNoSpace = noSpaceBeforeVec[lastBreakAt + wordIdx + 1];
            gap = nextNoSpace
                      ? noSpaceGap(lineWords[wordIdx], lineWords[wordIdx + 1], blockStyle.characterSpacing)
                      : TextSpacing::scaleWordSpace(
                            renderer.getSpaceAdvance(fontId, lastCodepoint(lineWords[wordIdx]),
                                                     firstCodepoint(lineWords[wordIdx + 1]), lineWordStyles[wordIdx]),
                            wordSpacingPercent);
          }
          if (wordIdx + 1 < lineWordCount && effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
            gap += justifyExtra;
          }
          xpos -= gap;
        }
      }
    } else {
      // LTR: position words from left to right
      int xpos = firstLineIndent;
      if (effectiveAlignment == CssTextAlign::Right) {
        xpos = effectivePageWidth - lineWordWidthSum - totalNaturalGaps;
      } else if (effectiveAlignment == CssTextAlign::Center) {
        xpos = (effectivePageWidth - lineWordWidthSum - totalNaturalGaps) / 2;
      }

      for (size_t wordIdx = 0; wordIdx < lineWordCount; wordIdx++) {
        lineXPos.push_back(static_cast<int16_t>(xpos));

        const bool nextIsContinuation = wordIdx + 1 < lineWordCount && continuesVec[lastBreakAt + wordIdx + 1];
        if (nextIsContinuation) {
          int advance = wordWidths[lastBreakAt + wordIdx];
          advance +=
              renderer.getKerning(fontId, lastCodepoint(lineWords[wordIdx]), firstCodepoint(lineWords[wordIdx + 1]),
                                  lineWordStyles[wordIdx], blockStyle.characterSpacing);
          // wordIdx > 0 mirrors the gap accounting above (which skips index 0): a leading
          // no-break space must not receive justifyExtra, or the line over-stretches by one
          // gap and the last word is pushed past the right margin (issue #2185).
          if (wordIdx > 0 && lineWords[wordIdx] == " " && continuesVec[lastBreakAt + wordIdx] &&
              effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
            advance += justifyExtra;
          }
          xpos += advance;
        } else {
          int gap = 0;
          bool nextNoSpace = false;
          if (wordIdx + 1 < lineWordCount) {
            nextNoSpace = noSpaceBeforeVec[lastBreakAt + wordIdx + 1];
            gap = nextNoSpace
                      ? noSpaceGap(lineWords[wordIdx], lineWords[wordIdx + 1], blockStyle.characterSpacing)
                      : TextSpacing::scaleWordSpace(
                            renderer.getSpaceAdvance(fontId, lastCodepoint(lineWords[wordIdx]),
                                                     firstCodepoint(lineWords[wordIdx + 1]), lineWordStyles[wordIdx]),
                            wordSpacingPercent);
          }
          if (wordIdx + 1 < lineWordCount && effectiveAlignment == CssTextAlign::Justify && !isLastLine) {
            gap += justifyExtra;
          }
          xpos += wordWidths[lastBreakAt + wordIdx] + gap;
        }
      }
    }
  }

  const auto isFocusSuffixAt = [&](const size_t idx) {
    return (willReorder ? reorderedFocusSuffixScratch[idx] : wordIsFocusSuffix[lastBreakAt + idx]) != 0;
  };

  // Fast path: when no word on this line was split for focus reading, skip the merge work
  // entirely and pass empty boundary/suffixX vectors. TextBlock pays zero per-word RAM cost
  // for these annotations when the vectors are empty.
  bool lineHasFocusSplit = false;
  for (size_t i = 0; i < lineWordCount; i++) {
    if (isFocusSuffixAt(i)) {
      lineHasFocusSplit = true;
      break;
    }
  }

  if (!lineHasFocusSplit) {
    // TextBlock flattens the chunked columns into its arena; they stay owned here and die at return.
    // nothrow: make_shared would abort on OOM in the control-block allocation, and this runs
    // once per line while the heap is at its most loaded.
    auto block = std::unique_ptr<TextBlock>(new (std::nothrow) TextBlock(
        lineWords, lineXPos, lineWordStyles, TextBlockFocusBoundary{}, TextBlockFocusSuffixX{}, blockStyle));
    if (block == nullptr) {
      ++tokenCapacityDrops_;
      LOG_ERR("PTX", "Dropping line: TextBlock allocation failed");
      return;
    }
    if (!block->valid()) {
      LOG_ERR("PTX", "Dropping line: TextBlock arena allocation failed");
      return;
    }
    processLine(std::move(block));
    return;
  }

  // Slow path: merge focus suffix tokens back into their preceding word entry so each
  // original word occupies one TextBlock slot. Splits are recorded as per-word annotations
  // applied at render time, cutting the token count significantly when the feature is active.
  TextBlockWords outWords;
  TextBlockXPos outXPos;
  TextBlockStyles outStyles;
  TextBlockFocusBoundary outBoundaries;
  TextBlockFocusSuffixX outSuffixX;
  const bool outWordsOk = outWords.reserve(lineWordCount);
  const bool outXPosOk = outXPos.reserve(lineWordCount);
  const bool outStylesOk = outStyles.reserve(lineWordCount);
  const bool outBoundariesOk = outBoundaries.reserve(lineWordCount);
  const bool outSuffixXOk = outSuffixX.reserve(lineWordCount);
  if (!(outWordsOk && outXPosOk && outStylesOk && outBoundariesOk && outSuffixXOk)) {
    ++tokenCapacityDrops_;
    LOG_ERR("PTX", "Focus output scratch refused: words=%u maxAlloc=%u", static_cast<unsigned>(lineWordCount),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
    return;
  }

  bool outOk = true;
  for (size_t i = 0; i < lineWordCount; i++) {
    if (isFocusSuffixAt(i) && outWords.size() > 0) {
      // Focus suffix: merge into the preceding bold-prefix entry (owned text keeps the view valid).
      const size_t last = outWords.size() - 1;
      const std::string_view prefix = outWords[last];
      const std::string_view suffix = lineWords[i];
      char* dest = nullptr;
      if (!reserveLineText(prefix.size() + suffix.size(), dest)) {
        ++tokenCapacityDrops_;
        LOG_ERR("PTX", "Line text scratch refused: words=%u maxAlloc=%u", static_cast<unsigned>(lineWordCount),
                static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
        return;
      }
      memcpy(dest, prefix.data(), prefix.size());
      memcpy(dest + prefix.size(), suffix.data(), suffix.size());
      outWords[last] = std::string_view(dest, prefix.size() + suffix.size());
    } else {
      // Normal word: check for a following focus suffix to record the byte boundary.
      uint8_t boundary = 0;
      uint16_t suffixX = 0;
      if (i + 1 < lineWordCount && isFocusSuffixAt(i + 1)) {
        boundary = static_cast<uint8_t>(std::min(lineWords[i].size(), size_t{255}));
        // Suffix x offset = layout-time advance of the bold prefix, already known from xpos table.
        const int suffixDelta = static_cast<int>(lineXPos[i + 1]) - static_cast<int>(lineXPos[i]);
        suffixX = static_cast<uint16_t>(suffixDelta > 0 ? suffixDelta : 0);
      }
      outOk &= outWords.push_back(lineWords[i]);
      outOk &= outXPos.push_back(lineXPos[i]);
      // For focus entries with a suffix, strip BOLD from the stored style.
      // Render re-applies it to the prefix portion only, via the boundary field.
      const EpdFontFamily::Style storedStyle =
          boundary > 0 ? static_cast<EpdFontFamily::Style>(lineWordStyles[i] & ~EpdFontFamily::BOLD)
                       : lineWordStyles[i];
      outOk &= outStyles.push_back(storedStyle);
      outOk &= outBoundaries.push_back(boundary);
      outOk &= outSuffixX.push_back(suffixX);
    }
  }
  if (!outOk) {
    ++tokenCapacityDrops_;
    LOG_ERR("PTX", "Focus output push refused: words=%u maxAlloc=%u", static_cast<unsigned>(lineWordCount),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
    return;
  }

  auto block = std::unique_ptr<TextBlock>(
      new (std::nothrow) TextBlock(outWords, outXPos, outStyles, outBoundaries, outSuffixX, blockStyle));
  if (block == nullptr) {
    ++tokenCapacityDrops_;
    LOG_ERR("PTX", "Dropping line: TextBlock allocation failed");
    return;
  }
  if (!block->valid()) {
    LOG_ERR("PTX", "Dropping line: TextBlock arena allocation failed");
    return;
  }
  processLine(std::move(block));
}
