#include "XtcSeries.h"

#include <Bitmap.h>
#include <FsHelpers.h>
#include <Logging.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>
#include <functional>

#include "../Memory/Memory.h"
#include "Xtc.h"
#include "Xtc/XtcThumbScaler.h"

namespace series = xtc::series;

namespace {

constexpr size_t READ_CHUNK_BYTES = 512;

using series::copyTruncated;

struct IndexState {
  uint32_t* offsets;
  uint32_t* count;
  series::Metadata* meta;  // null when the list holds no metadata (generated order list)
  bool sawHeader = false;
  bool headerOk = false;
  uint32_t skipped = 0;
};

void onIndexLine(void* ctx, const uint32_t offset, const std::string_view line, bool /*truncated*/) {
  auto* state = static_cast<IndexState*>(ctx);
  if (!state->sawHeader) {
    state->sawHeader = true;
    state->headerOk = series::isHeaderLine(line);
    return;
  }
  if (!state->headerOk) return;
  if (state->meta && state->meta->consumeLine(line)) return;
  series::EntryView entry;
  if (!series::parseEntry(line, entry)) {
    if (!line.empty() && line != "\r" && line.front() != '#') ++state->skipped;
    return;
  }
  if (*state->count >= series::MAX_CHAPTERS) {
    ++state->skipped;
    return;
  }
  state->offsets[(*state->count)++] = offset;
}

}  // namespace

XtcSeries::XtcSeries(std::string indexPath, const std::string& cacheDir) : indexPath(std::move(indexPath)), lineBuf{} {
  folder = FsHelpers::extractFolderPath(this->indexPath);
  const size_t slash = folder.find_last_of('/');
  title = slash == std::string::npos ? folder : folder.substr(slash + 1);
  if (title.empty()) title = folder.empty() ? "/" : folder;  // root-level series.idx
  cachePath = cachePathFor(this->indexPath, cacheDir);
  listPath = this->indexPath;
}

std::string XtcSeries::cachePathFor(const std::string& indexPath, const std::string& cacheDir) {
  return cacheDir + "/xtcs_" + std::to_string(std::hash<std::string>{}(indexPath));
}

void XtcSeries::setupCacheDir() const {
  if (!Storage.exists(cachePath.c_str())) Storage.mkdir(cachePath.c_str());
}

bool XtcSeries::indexList(HalFile& file, series::Metadata* meta, bool& headerOnly) {
  auto chunk = makeUniqueNoThrow<char[]>(READ_CHUNK_BYTES);
  if (!chunk) {
    LOG_ERR("XTS", "OOM: idx read chunk");
    return false;
  }

  if (!lineOffsets) {
    lineOffsets = makeUniqueNoThrow<uint32_t[]>(series::MAX_CHAPTERS);
    if (!lineOffsets) {
      LOG_ERR("XTS", "OOM: idx offsets");
      return false;
    }
  }
  lineOffsetCount = 0;

  IndexState state{lineOffsets.get(), &lineOffsetCount, meta};
  series::LineSplitter splitter(lineBuf, &onIndexLine, &state);
  for (;;) {
    const int n = file.read(chunk.get(), READ_CHUNK_BYTES);
    if (n < 0) {
      // SdFat: -1 is an I/O error, 0 is EOF. Accepting a prefix here would
      // silently drop the chapters after the error.
      LOG_ERR("XTS", "idx read failed: %s", listPath.c_str());
      return false;
    }
    if (n == 0) break;
    splitter.feed(chunk.get(), static_cast<size_t>(n));
    if (state.sawHeader && !state.headerOk) break;
  }
  splitter.finish();

  if (!state.headerOk) {
    LOG_ERR("XTS", "Not a series index: %s", listPath.c_str());
    return false;
  }
  if (state.skipped > 0) LOG_ERR("XTS", "Skipped %lu invalid idx lines", static_cast<unsigned long>(state.skipped));
  headerOnly = lineOffsetCount == 0;
  return true;
}

bool XtcSeries::writeNaturalOrderList() {
  auto dir = Storage.open(folder.empty() ? "/" : folder.c_str());
  if (!dir || !dir.isDirectory()) {
    LOG_ERR("XTS", "Cannot open series folder: %s", folder.c_str());
    return false;
  }

  // Count matching files first so the name pool is sized (and checked) exactly.
  // Names are needed together only to sort them; freed before reading starts.
  // A checked pool + index sort replaces vector<string>: string growth would
  // abort on OOM under -fno-exceptions instead of failing the load.
  size_t candidates = 0;
  for (auto file = dir.openNextFile(); file; file = dir.openNextFile()) {
    file.getName(lineBuf, sizeof(lineBuf));
    if (file.isDirectory() || lineBuf[0] == '.' || !FsHelpers::hasXtcExtension(std::string_view(lineBuf))) continue;
    if (strlen(lineBuf) < FILE_NAME_BYTES) ++candidates;
  }
  dir.rewindDirectory();
  if (candidates > series::MAX_FALLBACK_FILES) candidates = series::MAX_FALLBACK_FILES;

  auto pool = makeUniqueNoThrow<char[]>(candidates * FILE_NAME_BYTES);
  auto order = makeUniqueNoThrow<uint16_t[]>(candidates);
  if (!pool || !order) {
    LOG_ERR("XTS", "OOM: natural order names");
    return false;
  }
  size_t orderCount = 0;
  for (auto file = dir.openNextFile(); file && orderCount < candidates; file = dir.openNextFile()) {
    file.getName(lineBuf, sizeof(lineBuf));
    if (file.isDirectory() || lineBuf[0] == '.' || !FsHelpers::hasXtcExtension(std::string_view(lineBuf))) continue;
    const size_t len = strlen(lineBuf);
    if (len >= FILE_NAME_BYTES) continue;
    memcpy(pool.get() + orderCount * FILE_NAME_BYTES, lineBuf, len + 1);
    order[orderCount] = static_cast<uint16_t>(orderCount);
    ++orderCount;
  }
  dir.close();
  std::sort(order.get(), order.get() + orderCount, [&pool](const uint16_t a, const uint16_t b) {
    return FsHelpers::naturalLess(std::string_view(pool.get() + a * FILE_NAME_BYTES),
                                  std::string_view(pool.get() + b * FILE_NAME_BYTES));
  });

  setupCacheDir();
  const std::string generated = cachePath + "/order.idx";
  HalFile out;
  if (!Storage.openFileForWrite("XTS", generated, out)) return false;
  out.write(series::HEADER.data(), series::HEADER.size());
  out.write("\n", 1);
  for (size_t i = 0; i < orderCount; ++i) {
    const std::string_view name(pool.get() + order[i] * FILE_NAME_BYTES);
    // Empty title: readEntry derives the stem, and repeating it here would
    // overflow the line buffer for long filenames (silently dropping chapters).
    const size_t n = series::formatEntry(lineBuf, sizeof(lineBuf), name, 0, {});
    if (n == 0 || out.write(lineBuf, n) != n) {
      LOG_ERR("XTS", "Cannot write chapter %s to generated list", name.data());
      return false;
    }
  }
  // The destructor closes too, but discards the result; pending data and
  // directory writes happen at close, so only report success after it.
  if (!out.close()) {
    LOG_ERR("XTS", "Close failed: %s", generated.c_str());
    return false;
  }
  listPath = generated;
  LOG_DBG("XTS", "Natural order list: %u files", static_cast<unsigned>(orderCount));
  return true;
}

bool XtcSeries::load() {
  listPath = indexPath;
  bool headerOnly = false;
  series::Metadata meta;  // ~320 bytes of stack, once per load
  {
    HalFile file;
    if (!Storage.openFileForRead("XTS", indexPath, file) || !indexList(file, &meta, headerOnly)) return false;
  }
  if (meta.title[0] != '\0') title = meta.title;
  author = meta.author;
  cover = meta.cover;

  if (headerOnly) {
    HalFile file;
    if (!writeNaturalOrderList() || !Storage.openFileForRead("XTS", listPath, file) ||
        !indexList(file, nullptr, headerOnly)) {
      return false;
    }
  }

  LOG_DBG("XTS", "Loaded series %s: %lu chapters", title.c_str(), static_cast<unsigned long>(chapterCount()));
  return chapterCount() > 0;
}

bool XtcSeries::openList(HalFile& file) const { return Storage.openFileForRead("XTS", listPath, file); }

bool XtcSeries::readEntry(HalFile& list, const uint32_t index, Entry& out) const {
  return readEntry(list, index, out, lineBuf, sizeof(lineBuf));
}

bool XtcSeries::readEntry(HalFile& list, const uint32_t index, Entry& out, char* const scratch,
                          const size_t scratchCap) const {
  if (index >= lineOffsetCount || !list.isOpen() || !list.seek(lineOffsets[index])) return false;
  const int n = list.read(scratch, scratchCap);
  if (n <= 0) return false;
  std::string_view line(scratch, static_cast<size_t>(n));
  const size_t newline = line.find('\n');
  if (newline != std::string_view::npos) line = line.substr(0, newline);

  series::EntryView entry;
  if (!series::parseEntry(line, entry) || entry.file.size() >= sizeof(out.file)) return false;
  copyTruncated(out.file, sizeof(out.file), entry.file);
  copyTruncated(out.title, sizeof(out.title), entry.title.empty() ? series::fileStem(entry.file) : entry.title);
  out.pages = entry.pages;
  return true;
}

bool XtcSeries::readEntry(const uint32_t index, Entry& out) const {
  HalFile list;
  return openList(list) && readEntry(list, index, out);
}

std::string XtcSeries::chapterPath(const char* file) const {
  return folder == "/" ? "/" + std::string(file) : folder + "/" + file;
}

bool XtcSeries::isAvailable(void* scan, const uint32_t index) {
  auto* s = static_cast<AvailabilityScan*>(scan);
  if (!s->entry) {
    s->entry = makeUniqueNoThrow<Entry>();
    s->scratch = makeUniqueNoThrow<char[]>(series::MAX_LINE_BYTES);
    if (!s->entry || !s->scratch || !s->series.openList(s->list)) return false;
  }
  return s->series.readEntry(s->list, index, *s->entry, s->scratch.get(), series::MAX_LINE_BYTES) &&
         Storage.exists(s->series.chapterPath(s->entry->file).c_str());
}

bool XtcSeries::isChapterAvailable(const uint32_t index) const {
  AvailabilityScan scan(*this);
  return isAvailable(&scan, index);
}

bool XtcSeries::loadProgress(uint32_t& chapter, uint32_t& page) const {
  if (chapterCount() == 0) return false;
  // Own scratch: this runs on the main task while the render task may be
  // reading entries through the shared member buffer.
  auto scratch = makeUniqueNoThrow<char[]>(series::MAX_LINE_BYTES);
  if (!scratch) return false;
  char savedFile[FILE_NAME_BYTES];
  series::Progress progress;
  {
    HalFile f;
    if (!Storage.openFileForRead("XTS", cachePath + "/progress.bin", f)) return false;
    static_assert(series::MAX_LINE_BYTES >= series::MAX_PROGRESS_BYTES, "progress must fit the scratch");
    auto* data = reinterpret_cast<uint8_t*>(scratch.get());
    const int n = f.read(data, series::MAX_PROGRESS_BYTES);
    if (n <= 0 || !series::decodeProgress(data, static_cast<size_t>(n), progress)) return false;
    if (progress.file.size() >= sizeof(savedFile)) return false;
    copyTruncated(savedFile, sizeof(savedFile), progress.file);
  }

  auto entry = makeUniqueNoThrow<Entry>();
  HalFile list;
  if (!entry || !openList(list)) return false;
  page = progress.page;
  if (progress.chapter < chapterCount() &&
      readEntry(list, progress.chapter, *entry, scratch.get(), series::MAX_LINE_BYTES) &&
      strcmp(entry->file, savedFile) == 0) {
    chapter = progress.chapter;
    return true;
  }
  // The idx was rewritten (chapters inserted or removed): find the file again.
  for (uint32_t i = 0; i < chapterCount(); ++i) {
    if (readEntry(list, i, *entry, scratch.get(), series::MAX_LINE_BYTES) && strcmp(entry->file, savedFile) == 0) {
      chapter = i;
      return true;
    }
  }
  chapter = progress.chapter < chapterCount() ? progress.chapter : chapterCount() - 1;
  page = 0;
  return true;
}

bool XtcSeries::loadMetadata() {
  HalFile file;
  if (!Storage.openFileForRead("XTS", indexPath, file)) return false;
  // Reader state is ~700 bytes: heap, not the (possibly UI) caller's stack.
  auto reader = makeUniqueNoThrow<series::MetadataReader>();
  if (!reader) {
    LOG_ERR("XTS", "OOM: idx metadata reader");
    return false;
  }
  reader->readFrom(file);
  if (!reader->headerOk()) return false;
  const series::Metadata& meta = reader->metadata();
  if (meta.title[0] != '\0') title = meta.title;
  author = meta.author;
  cover = meta.cover;
  return true;
}

std::string XtcSeries::getCoverBmpPath() const {
  if (cover.empty()) return {};
  std::string path = chapterPath(cover.c_str());
  return Storage.exists(path.c_str()) ? path : std::string();
}

std::string XtcSeries::getThumbBmpPath() const {
  return cachePath + (getCoverBmpPath().empty() ? "/thumb_[HEIGHT].bmp" : "/cthumb_[HEIGHT].bmp");
}

std::string XtcSeries::getThumbBmpPath(const int height) const {
  return cachePath + (getCoverBmpPath().empty() ? "/thumb_" : "/cthumb_") + std::to_string(height) + ".bmp";
}

// Streams the cover BMP into a 1-bit thumbnail of at most 0.6*height x height, as
// Xtc::generateThumbBmp does for a chapter page. Heap: one work block (the Bitmap
// parser is ~330 B, over the stack budget) and one scratch block holding the source
// row, its 2-bit packing, one output row and one 4-byte sum per output column.
bool XtcSeries::generateThumbFromCover(const int height, const std::string& coverPath,
                                       const std::string& outPath) const {
  struct Work {
    HalFile src;
    HalFile dst;
    Bitmap bmp;
    Work() : bmp(src) {}
  };
  auto work = makeUniqueNoThrow<Work>();
  if (!work) {
    LOG_ERR("XTCS", "OOM: cover thumbnail");
    return false;
  }
  if (!Storage.openFileForRead("XTCS", coverPath, work->src)) return false;
  const BmpReaderError parsed = work->bmp.parseHeaders();
  if (parsed != BmpReaderError::Ok) {
    LOG_ERR("XTCS", "Cover BMP rejected: %s", Bitmap::errorToString(parsed));
    return false;
  }
  const uint32_t srcW = work->bmp.getWidth();
  const uint32_t srcH = work->bmp.getHeight();
  if (!Storage.openFileForWrite("XTCS", outPath, work->dst)) return false;

  uint16_t dstW = 0, dstH = 0;
  bool ok = true;
  if (!xtc::ThumbScaler::fitSize(srcW, srcH, height * 6 / 10, height, dstW, dstH)) {
    // Already fits the slot (never upscaled): keep the file as is.
    ok = work->src.seek(0);
    uint8_t chunk[128];
    for (int n; ok && (n = work->src.read(chunk, sizeof(chunk))) > 0;) {
      ok = work->dst.write(chunk, n) == static_cast<size_t>(n);
    }
  } else {
    const size_t srcRow = work->bmp.getRowBytes();
    const size_t packedRow = xtc::ThumbScaler::srcRowBytes(srcW);
    const size_t outRow = xtc::ThumbScaler::outRowBytes(dstW);
    const size_t words = dstW + (srcRow + packedRow + outRow + 3) / 4;
    auto scratch = makeUniqueNoThrow<uint32_t[]>(words);
    if (!scratch) {
      LOG_ERR("XTCS", "OOM: cover thumbnail rows (%u bytes)", static_cast<unsigned>(words * 4));
      ok = false;
    } else {
      uint32_t* sums = scratch.get();
      auto* srcBuf = reinterpret_cast<uint8_t*>(sums + dstW);
      uint8_t* packedBuf = srcBuf + srcRow;
      uint8_t* outBuf = packedBuf + packedRow;
      xtc::ThumbScaler scaler(srcW, srcH, dstW, dstH, sums);

      BmpHeader header;
      // Rows are written in the order the source stores them, so the thumbnail keeps its orientation.
      createBmpHeader(&header, dstW, dstH, work->bmp.isTopDown() ? BmpRowOrder::TopDown : BmpRowOrder::BottomUp);
      ok = work->dst.write(reinterpret_cast<const uint8_t*>(&header), sizeof(header)) == sizeof(header);
      uint8_t rowsSinceYield = 0;
      for (uint32_t y = 0; ok && y < srcH; y++) {
        ok = work->bmp.readNextRow(packedBuf, srcBuf) == BmpReaderError::Ok;
        if (ok && scaler.pushRow(packedBuf, outBuf)) ok = work->dst.write(outBuf, outRow) == outRow;
        if (++rowsSinceYield >= 8) {
          rowsSinceYield = 0;
          vTaskDelay(1);
        }
      }
    }
  }

  work->src.close();
  work->dst.close();
  if (!ok) {
    LOG_ERR("XTCS", "Failed to scale series cover");
    Storage.remove(outPath.c_str());
    return false;
  }
  LOG_DBG("XTCS", "Generated series cover thumb %ux%u: %s", static_cast<unsigned>(dstW ? dstW : srcW),
          static_cast<unsigned>(dstH ? dstH : srcH), outPath.c_str());
  return true;
}

bool XtcSeries::generateThumbBmp(const int height) const {
  const std::string out = getThumbBmpPath(height);
  if (Storage.exists(out.c_str())) return true;

  setupCacheDir();
  const std::string coverPath = getCoverBmpPath();
  if (!coverPath.empty() && generateThumbFromCover(height, coverPath, out)) return true;

  AvailabilityScan scan(*this);
  if (series::findAvailable(0, 1, chapterCount(), &isAvailable, &scan) < 0 || !scan.entry) return false;
  // After a successful probe `scan.entry` holds the first available chapter. Its
  // thumbnail is written straight to this series' slot at the requested size.
  auto chapter = makeUniqueNoThrow<Xtc>(chapterPath(scan.entry->file), "/.crosspoint");
  if (!chapter || !chapter->load()) return false;
  return chapter->generateThumbBmp(height, out);
}
