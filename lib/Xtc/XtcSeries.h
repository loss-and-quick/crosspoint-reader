/**
 * XtcSeries.h
 *
 * A folder of XTC/XTCH chapter files read as one book, described by its
 * `series.idx` (format in Xtc/XtcSeriesFormat.h).
 *
 * Only a table of idx line offsets (4 bytes per chapter) stays in RAM; chapter
 * names and titles are re-read from the idx on demand, so a 1000-chapter series
 * costs ~4 KB while it is open.
 */

#pragma once

#include <HalStorage.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "Xtc/XtcSeriesFormat.h"

class XtcSeries {
 public:
  // 255 bytes of FAT name plus NUL: parseEntry accepts full-length names, so
  // reader-side buffers (Entry, progress lookup, fallback pool) must too.
  static constexpr size_t FILE_NAME_BYTES = 256;
  static constexpr size_t TITLE_BYTES = 128;

  struct Entry {
    char file[FILE_NAME_BYTES];
    char title[TITLE_BYTES];  // falls back to the file stem when the idx has none
    uint32_t pages;
  };

  // indexPath is the series.idx path; cache files go to <cacheDir>/xtcs_<hash>.
  XtcSeries(std::string indexPath, const std::string& cacheDir);
  static std::string cachePathFor(const std::string& indexPath, const std::string& cacheDir);

  // Validates the header and indexes chapter lines. A header-only idx lists the
  // folder's .xtc/.xtch files in natural name order instead.
  bool load();
  // Reads only the idx header and metadata (title, author, cover); cheap enough for
  // list rows. load() does this too.
  bool loadMetadata();

  uint32_t chapterCount() const { return lineOffsetCount; }
  // Title and author come from the idx `#title` / `#author` lines; the title falls
  // back to the folder name.
  const std::string& getTitle() const { return title; }
  const std::string& getAuthor() const { return author; }
  const std::string& getCachePath() const { return cachePath; }

  // Reads chapter `index` from the list file; pass an open list file (see
  // openList) to avoid reopening it per call.
  bool readEntry(uint32_t index, Entry& out) const;
  bool readEntry(HalFile& list, uint32_t index, Entry& out) const;
  bool openList(HalFile& file) const;

  // The series cover is a per-height thumbnail, like any other book's: the idx
  // `#cover` BMP scaled to the slot when the folder has one, else the thumbnail of
  // the first existing chapter. getThumbBmpPath() is the "[HEIGHT]" token form
  // UITheme::getCoverThumbPath fills in. The cover and the chapter fallback use
  // different file names, so adding a `#cover` later never leaves a stale chapter
  // thumbnail in place. Needs load() or loadMetadata().
  std::string getThumbBmpPath() const;
  std::string getThumbBmpPath(int height) const;
  // Needs load(). Returns true when the thumbnail exists afterwards.
  bool generateThumbBmp(int height) const;

  std::string chapterPath(const char* file) const;
  bool isChapterAvailable(uint32_t index) const;

  // Context for xtc::series::findAvailable/planTurn: keeps the list file open
  // across a scan over many missing chapters instead of reopening it per chapter.
  // The scratch buffer is the scan's own: availability probes run on the main
  // task while chapter-list rows read entries on the render task, and the shared
  // member scratch would let either side parse the other's line.
  struct AvailabilityScan {
    explicit AvailabilityScan(const XtcSeries& series) : series(series) {}
    const XtcSeries& series;
    HalFile list;
    std::unique_ptr<Entry> entry;     // allocated on the first probe only
    std::unique_ptr<char[]> scratch;  // allocated on the first probe only
  };
  static bool isAvailable(void* scan, uint32_t index);

  // Progress (xtc::series::encodeProgress) lives in the cache dir, never in the
  // series folder, which another tool may own or rewrite.
  void setupCacheDir() const;
  // Returns false when there is no usable progress; chapter is re-resolved by file name.
  bool loadProgress(uint32_t& chapter, uint32_t& page) const;

 private:
  std::string indexPath;
  std::string folder;
  std::string cachePath;
  std::string listPath;  // indexPath, or the generated natural-order list
  std::string title;
  std::string author;
  std::string cover;  // bare .bmp name from `#cover`, empty when none
  // Checked storage: allocated once by load() at MAX_CHAPTERS entries; a failed
  // allocation fails the load instead of aborting under -fno-exceptions.
  std::unique_ptr<uint32_t[]> lineOffsets;
  uint32_t lineOffsetCount = 0;
  // Line scratch shared by load() and readEntry(); kept off the task stack.
  mutable char lineBuf[xtc::series::MAX_LINE_BYTES];

  bool indexList(HalFile& file, xtc::series::Metadata* meta, bool& headerOnly);
  bool writeNaturalOrderList();
  // readEntry with a caller-provided line scratch (see AvailabilityScan).
  bool readEntry(HalFile& list, uint32_t index, Entry& out, char* scratch, size_t scratchCap) const;
  // The `#cover` BMP path when it exists in the folder, else empty.
  std::string getCoverBmpPath() const;
  bool generateThumbFromCover(int height, const std::string& coverPath, const std::string& outPath) const;
};
