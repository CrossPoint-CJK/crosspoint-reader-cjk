#pragma once

#include <EpdFontFamily.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "SmallChunkArray.h"
#include "WordArena.h"
#include "blocks/BlockStyle.h"
#include "blocks/TextBlock.h"

class GfxRenderer;

// One width per word; a 512 B block holds 256 widths, so a dense paragraph never asks
// for a contiguous block bigger than that.
using WordWidths = SmallChunkArray<uint16_t, 512>;

// The six parallel token arrays. Same reasoning as WordWidths: a drained heap can still
// hand out one 512 B block, and a refused block is a plain false instead of an abort.
// The three flags were std::vector<bool>; one byte per token keeps the same 0/1 reads.
using TokenOffsets = SmallChunkArray<uint32_t, 512>;
using TokenLengths = SmallChunkArray<uint16_t, 512>;
using TokenStyles = SmallChunkArray<EpdFontFamily::Style, 512>;
using TokenFlags = SmallChunkArray<uint8_t, 512>;

// Break indices are paragraph-sized (one per line, up to one per word), so the DP tables
// and the returned index list use the same 512 B blocks instead of flat vectors.
using LineBreaks = SmallChunkArray<size_t, 512>;

class ParsedText {
  // Store all tokens in a contiguous byte arena.  CJK parsing can emit hundreds
  // of tokens per paragraph; offsets avoid one heap allocation per token.
  WordArena wordArena;
  TokenOffsets wordOffsets;
  TokenLengths wordLengths;
  TokenStyles wordStyles;
  TokenFlags wordContinues;      // 1 = word attaches to previous with no break
  TokenFlags wordNoSpaceBefore;  // may break before token, but no synthetic space when joined
  TokenFlags wordIsFocusSuffix;  // regular tail of a focus bold-prefix split
  BlockStyle blockStyle;
  bool extraParagraphSpacing;
  bool firstLineIndent;
  bool hyphenationEnabled;
  bool focusReadingEnabled;
  uint8_t wordSpacingPercent = 100;
  bool isNaturalAlign;
  bool hasRtlWord;
  // Set once a token growth request could not be satisfied from the largest free
  // block. The paragraph keeps its already-parsed tokens and drops the rest instead
  // of letting std::vector reserve abort the firmware under -fno-exceptions.
  bool tokenCapacityExhausted_ = false;
  uint32_t tokenCapacityDrops_ = 0;
  // Line scratch columns, all block-chained; TextBlock's chunked constructor flattens
  // them into the block's arena, so no line ever builds a flat vector.
  TextBlockWords reorderedWordsScratch;
  TextBlockStyles reorderedStylesScratch;
  SmallChunkArray<uint16_t, 512> reorderedWidthsScratch;
  SmallChunkArray<uint8_t, 512> reorderedContinuesScratch;
  SmallChunkArray<uint8_t, 512> reorderedNoSpaceBeforeScratch;
  SmallChunkArray<uint8_t, 512> reorderedFocusSuffixScratch;
  SmallChunkArray<uint16_t, 512> visualOrderScratch;

  std::string_view wordView(size_t index) const { return wordArena.view(wordOffsets[index], wordLengths[index]); }
  // Words dropped because the block-chained arena could not obtain another block.
  uint32_t wordArenaDrops_ = 0;
  bool lineDropped_ = false;
  static const char* wordAt(void* ctx, uint32_t index);
  // Refuses (and records once) a growth the largest free block cannot satisfy.
  bool reserveTokens(size_t requiredSize);
  void pushWord(std::string_view word, EpdFontFamily::Style style, bool continues, bool noSpaceBefore = false,
                bool isFocusSuffix = false);
  void eraseFront(size_t count);

  int resolveFirstLineIndent(bool isFirstLine, const GfxRenderer& renderer, int fontId) const;
  LineBreaks computeLineBreaks(const GfxRenderer& renderer, int fontId, int pageWidth, WordWidths& wordWidths,
                               const TokenFlags& continuesVec, const TokenFlags& noSpaceBeforeVec);
  LineBreaks computeHyphenatedLineBreaks(const GfxRenderer& renderer, int fontId, int pageWidth, WordWidths& wordWidths,
                                         const TokenFlags& continuesVec, const TokenFlags& noSpaceBeforeVec);
  bool hyphenateWordAtIndex(size_t wordIndex, int availableWidth, const GfxRenderer& renderer, int fontId,
                            WordWidths& wordWidths, bool allowFallbackBreaks);
  // Returns false when the line could not be produced (scratch/TextBlock refused).
  bool extractLine(size_t breakIndex, int pageWidth, const WordWidths& wordWidths, const TokenFlags& continuesVec,
                   const TokenFlags& noSpaceBeforeVec, const LineBreaks& lineBreakIndices,
                   const std::function<void(std::unique_ptr<TextBlock>)>& processLine, const GfxRenderer& renderer,
                   int fontId);
  WordWidths calculateWordWidths(const GfxRenderer& renderer, int fontId);

 public:
  explicit ParsedText(const bool extraParagraphSpacing, const bool hyphenationEnabled = false,
                      const bool focusReadingEnabled = false, const BlockStyle& blockStyle = BlockStyle(),
                      const bool firstLineIndent = false)
      : blockStyle(blockStyle),
        extraParagraphSpacing(extraParagraphSpacing),
        firstLineIndent(firstLineIndent),
        hyphenationEnabled(hyphenationEnabled),
        focusReadingEnabled(focusReadingEnabled),
        isNaturalAlign(false),
        hasRtlWord(false) {}
  ~ParsedText() = default;

  void addWord(std::string_view word, EpdFontFamily::Style fontStyle, bool underline = false,
               bool attachToPrevious = false);
  void setBlockStyle(const BlockStyle& blockStyle) { this->blockStyle = blockStyle; }
  BlockStyle& getBlockStyle() { return blockStyle; }
  size_t size() const { return wordOffsets.size(); }
  uint32_t tokenOffsetAt(const size_t index) const { return wordOffsets[index]; }
  uint16_t tokenLengthAt(const size_t index) const { return wordLengths[index]; }
  size_t arenaSize() const { return wordArena.totalBytes(); }
  // Tokens dropped because a growth request could not be admitted (diagnostics).
  uint32_t tokenCapacityDrops() const { return tokenCapacityDrops_; }
  // True when the last layout pass could not produce a line: the page would be missing
  // text, so the caller must fail the build instead of committing it.
  bool lineDropped() const { return lineDropped_; }
  void clearLineDropped() { lineDropped_ = false; }
  bool isEmpty() const { return wordOffsets.empty(); }
  void layoutAndExtractLines(const GfxRenderer& renderer, int fontId, uint16_t viewportWidth,
                             const std::function<void(std::unique_ptr<TextBlock>)>& processLine,
                             bool includeLastLine = true, int8_t characterSpacing = 0,
                             uint8_t wordSpacingPercent = 100);
};

#if defined(__riscv) || defined(__XTENSA__)
// The parser allocates ParsedText with new in the hot path; the object must stay a single
// <=512 B heap block or a drained heap aborts in operator new before any token lands.
static_assert(sizeof(ParsedText) <= 512, "ParsedText must fit one 512 B heap block");
#endif
