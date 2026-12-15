#pragma once

#include <cstdint>

// Where a section build gave up, and whether the reader should retry instead of declaring
// the book invalid. A drained heap or an SD glitch is transient: retrying the build (with
// the smaller parse buffer / a fresh tmp file) can still succeed. A malformed document is
// not: retrying would just burn the reader's time, so the caller surfaces the error.
// This lives in its own header so the classification can be unit tested without SD, expat
// or an Epub.
namespace section_build {

enum class FailSite : uint8_t {
  None,
  StartActive,      // startBuild while a build is already active (caller bug)
  StreamContents,   // unzipping the spine HTML failed after retries
  OpenTmpFile,      // cannot open the temporary .bin for writing
  BuildContextOom,  // BuildContext allocation failed
  ParserOom,        // ChapterHtmlSlimParser allocation failed
  BeginParse,       // XML parser creation or file open failed
  NoActiveBuild,    // buildSomeMore without an active build (caller bug)
  BufferOom,        // the parser could not get even the smallest XML buffer
  ReadError,        // reading the HTML from SD failed
  ParseError,       // expat rejected the document
  PageWrite,        // writing a laid-out page to the tmp .bin failed
  FinalizeCommit,   // LUT/anchor write or the tmp -> cache swap failed
  ZeroPages,        // the section finalized with no pages at all
};

inline const char* name(const FailSite site) {
  switch (site) {
    case FailSite::None:
      return "none";
    case FailSite::StartActive:
      return "start-active";
    case FailSite::StreamContents:
      return "stream-contents";
    case FailSite::OpenTmpFile:
      return "open-tmp";
    case FailSite::BuildContextOom:
      return "build-context-oom";
    case FailSite::ParserOom:
      return "parser-oom";
    case FailSite::BeginParse:
      return "begin-parse";
    case FailSite::NoActiveBuild:
      return "no-active-build";
    case FailSite::BufferOom:
      return "buffer-oom";
    case FailSite::ReadError:
      return "read-error";
    case FailSite::ParseError:
      return "parse-error";
    case FailSite::PageWrite:
      return "page-write";
    case FailSite::FinalizeCommit:
      return "finalize-commit";
    case FailSite::ZeroPages:
      return "zero-pages";
  }
  return "unknown";
}

// Transient resource failures the reader retries; everything else is reported as-is.
inline bool isRetryable(const FailSite site) {
  switch (site) {
    case FailSite::StreamContents:
    case FailSite::OpenTmpFile:
    case FailSite::BuildContextOom:
    case FailSite::ParserOom:
    case FailSite::BeginParse:
    case FailSite::BufferOom:
    case FailSite::ReadError:
    case FailSite::PageWrite:
    case FailSite::FinalizeCommit:
      return true;
    case FailSite::None:
    case FailSite::StartActive:
    case FailSite::NoActiveBuild:
    case FailSite::ParseError:
    case FailSite::ZeroPages:
      return false;
  }
  return false;
}

}  // namespace section_build
