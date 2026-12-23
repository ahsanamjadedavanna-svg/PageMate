// PageMate feature logic. No LVGL here.
#include "features.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <new>

#ifdef ARDUINO
#include <Arduino.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_random.h>
#endif

namespace pm {
namespace features {

// ===== SHARED HELPERS =====
namespace {

const char* const LIBRARY_PATH = "/data/library.bin";
const char* const EVENTS_PATH = "/data/events.bin";
const char* const DECKS_PATH = "/data/decks.bin";
const char* const NOTES_PATH = "/data/notes.bin";
const char* const TASKS_PATH = "/data/tasks.bin";

// Copies and always terminates; never cuts a UTF-8 character in half.
void copyText(char* out, size_t size, const char* in) {
  if (!size) return;
  size_t n = strlen(in);
  if (n >= size) {
    n = size - 1;
    while (n && (static_cast<uint8_t>(in[n]) & 0xC0) == 0x80) --n;
  }
  memmove(out, in, n);
  out[n] = '\0';
}

char lower(char c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

bool sameNoCase(const char* a, const char* b) {
  for (; *a && *b; ++a, ++b) {
    if (lower(*a) != lower(*b)) return false;
  }
  return *a == *b;
}

bool containsNoCase(const char* text, const char* part) {
  if (!*part) return true;
  for (; *text; ++text) {
    size_t i = 0;
    while (part[i] && lower(text[i]) == lower(part[i])) ++i;
    if (!part[i]) return true;
  }
  return false;
}

bool endsWithNoCase(const char* s, const char* suffix) {
  size_t n = strlen(s), m = strlen(suffix);
  return n > m && sameNoCase(s + n - m, suffix);
}

// A missing file just means "nothing saved yet".
template <typename T>
Result loadList(FileSystem& fs, const char* path, T* items, size_t cap,
                size_t& count) {
  Result r = storage::loadTable(fs, path, items, sizeof(T), cap, count);
  return r == Result::NotFound ? Result::Ok : r;
}

template <typename T>
Result saveList(FileSystem& fs, const char* path, const T* items, size_t count) {
  return storage::saveTable(fs, path, items, sizeof(T), count);
}

template <typename T>
void removeAt(T* items, size_t& count, size_t i) {
  memmove(&items[i], &items[i + 1], (count - i - 1) * sizeof(T));
  --count;
}

// Removes an item and saves; puts it back if the save fails.
template <typename T>
Result removeSaved(FileSystem& fs, const char* path, T* items, size_t& count,
                   size_t i) {
  if (i >= count) return Result::Invalid;
  T* old = new (std::nothrow) T(items[i]);
  if (!old) return Result::Full;
  removeAt(items, count, i);
  Result r = saveList(fs, path, items, count);
  if (r != Result::Ok) {
    memmove(&items[i + 1], &items[i], (count - i) * sizeof(T));
    items[i] = *old;
    ++count;
  }
  delete old;
  return r;
}

template <typename T>
uint32_t nextIdFor(const T* items, size_t count) {
  uint32_t id = 1;
  for (size_t i = 0; i < count; ++i) {
    if (items[i].id >= id) id = items[i].id + 1;
  }
  return id;
}

void removeWithSides(FileSystem& fs, const char* path) {
  const char* const suffixes[] = {"", ".bak", ".tmp", ".bad"};
  for (const char* s : suffixes) {
    char p[PATH_LEN];
    snprintf(p, sizeof(p), "%s%s", path, s);
    if (fs.exists(p)) fs.remove(p);
  }
}

}  // namespace

// ===== CLOCK AND DATE =====
void Clock::begin(int16_t utcOffsetMin) { setOffset(utcOffsetMin); }

void Clock::setOffset(int16_t utcOffsetMin) { offsetMin_ = utcOffsetMin; }

void Clock::tick(uint32_t, bool online) {
  if (online && !ntpStarted_) {
#ifdef ARDUINO
    configTime(0, 0, "pool.ntp.org", "time.google.com");  // returns at once
#endif
    ntpStarted_ = true;
  }
  // Any time after late 2023 means the clock has been set.
  if (ntpStarted_ && !synced_ && time(nullptr) > 1700000000) synced_ = true;
}

bool Clock::synced() const { return synced_; }

bool Clock::now(DateTime& out) const {
  if (!synced_) return false;
  time_t t = time(nullptr) + static_cast<long>(offsetMin_) * 60;
  struct tm v;
  if (!gmtime_r(&t, &v)) return false;
  out.date = {static_cast<uint16_t>(v.tm_year + 1900),
              static_cast<uint8_t>(v.tm_mon + 1),
              static_cast<uint8_t>(v.tm_mday)};
  out.hour = v.tm_hour;
  out.minute = v.tm_min;
  out.second = v.tm_sec;
  return true;
}

// ===== NAVIGATION =====
bool Navigator::go(ScreenId screen) {
  if (static_cast<uint8_t>(screen) >= static_cast<uint8_t>(ScreenId::Count)) {
    return false;
  }
  if (screen == current_) return true;
  if (screen == ScreenId::Home) {
    depth_ = 0;
  } else {
    if (depth_ == NAV_DEPTH) {
      memmove(history_, history_ + 1, (NAV_DEPTH - 1) * sizeof(history_[0]));
      --depth_;
    }
    history_[depth_++] = current_;
  }
  current_ = screen;
  ++revision_;
  return true;
}

bool Navigator::back() {
  if (current_ == ScreenId::Home) return false;
  current_ = depth_ ? history_[--depth_] : ScreenId::Home;
  ++revision_;
  return true;
}

// ===== HOME DASHBOARD =====
const char* greetingForHour(int hour) {
  if (hour < 0 || hour > 23) return "Hello";
  if (hour < 5) return "Good night";
  if (hour < 12) return "Good morning";
  if (hour < 17) return "Good afternoon";
  return "Good evening";
}

// ===== LIBRARY LOGIC =====
namespace {

struct ScanContext {
  DocumentMeta* found;
  size_t count;
  bool overflow;
};

void collectBook(const DirEntry& e, void* context) {
  ScanContext& c = *static_cast<ScanContext*>(context);
  if (e.isDir || !storage::isSafeFileName(e.name)) return;
  bool epub = endsWithNoCase(e.name, ".epub");
  if (!epub && !endsWithNoCase(e.name, ".txt")) return;
  if (c.count == MAX_DOCS) {
    c.overflow = true;
    return;
  }
  DocumentMeta& d = c.found[c.count++];
  memset(&d, 0, sizeof(d));
  copyText(d.name, sizeof(d.name), e.name);
  d.type = epub ? DocType::Epub : DocType::Txt;
  d.sizeBytes = e.size;
}

int compareName(const void* a, const void* b) {
  const char* x = static_cast<const DocumentMeta*>(a)->name;
  const char* y = static_cast<const DocumentMeta*>(b)->name;
  for (; *x && lower(*x) == lower(*y); ++x, ++y) {
  }
  return static_cast<uint8_t>(lower(*x)) - static_cast<uint8_t>(lower(*y));
}

int compareRecent(const void* a, const void* b) {
  uint32_t x = static_cast<const DocumentMeta*>(a)->openedSeq;
  uint32_t y = static_cast<const DocumentMeta*>(b)->openedSeq;
  return x < y ? 1 : (x > y ? -1 : compareName(a, b));
}

int compareSize(const void* a, const void* b) {
  uint32_t x = static_cast<const DocumentMeta*>(a)->sizeBytes;
  uint32_t y = static_cast<const DocumentMeta*>(b)->sizeBytes;
  return x < y ? -1 : (x > y ? 1 : compareName(a, b));
}

}  // namespace

Result Library::load(FileSystem& fs) {
  Result r = loadList(fs, LIBRARY_PATH, docs_, MAX_DOCS, count_);
  nextSeq_ = 1;
  for (size_t i = 0; i < count_; ++i) {
    docs_[i].name[NAME_LEN - 1] = '\0';
    if (docs_[i].openedSeq >= nextSeq_) nextSeq_ = docs_[i].openedSeq + 1;
  }
  return r;
}

Result Library::scan(FileSystem& fs) {
  ScanContext c{new (std::nothrow) DocumentMeta[MAX_DOCS], 0, false};
  if (!c.found) return Result::Full;
  Result r = fs.list("/books", collectBook, &c);
  if (r == Result::Ok) {
    for (size_t i = 0; i < c.count; ++i) {
      for (size_t j = 0; j < count_; ++j) {
        if (strcmp(c.found[i].name, docs_[j].name) != 0) continue;
        c.found[i].openedSeq = docs_[j].openedSeq;
        // A different size means a different file: start from the beginning.
        if (c.found[i].sizeBytes == docs_[j].sizeBytes) {
          c.found[i].position = docs_[j].position;
        }
        break;
      }
    }
    memcpy(docs_, c.found, c.count * sizeof(DocumentMeta));
    count_ = c.count;
    sort(SortBy::Name);
    if (c.overflow) r = Result::Full;  // first MAX_DOCS are listed
  }
  delete[] c.found;
  return r;
}

Result Library::save(FileSystem& fs) const {
  return saveList(fs, LIBRARY_PATH, docs_, count_);
}

const DocumentMeta* Library::at(size_t i) const {
  return i < count_ ? &docs_[i] : nullptr;
}

void Library::sort(SortBy by) {
  qsort(docs_, count_, sizeof(DocumentMeta),
        by == SortBy::Recent ? compareRecent
        : by == SortBy::Size ? compareSize
                             : compareName);
}

size_t Library::search(const char* query, size_t* out, size_t max) const {
  size_t n = 0;
  for (size_t i = 0; i < count_ && n < max; ++i) {
    if (containsNoCase(docs_[i].name, query ? query : "")) out[n++] = i;
  }
  return n;
}

size_t Library::recent(size_t* out, size_t max) const {
  size_t n = 0;
  uint32_t below = UINT32_MAX;
  while (n < max) {
    size_t best = count_;
    for (size_t i = 0; i < count_; ++i) {
      uint32_t s = docs_[i].openedSeq;
      if (s && s < below && (best == count_ || s > docs_[best].openedSeq)) {
        best = i;
      }
    }
    if (best == count_) break;
    out[n++] = best;
    below = docs_[best].openedSeq;
  }
  return n;
}

Result Library::markOpened(size_t i) {
  if (i >= count_) return Result::Invalid;
  docs_[i].openedSeq = nextSeq_++;
  return Result::Ok;
}

Result Library::setPosition(size_t i, uint32_t position) {
  if (i >= count_) return Result::Invalid;
  docs_[i].position = position;
  return Result::Ok;
}

// ===== EPUB READER: ZIP AND INFLATE =====
namespace {

constexpr size_t MAX_OPF = 256 * 1024;
constexpr uint32_t MAX_CHAPTER = 2 * 1024 * 1024;
constexpr size_t WINDOW = 32768;

uint16_t le16(const uint8_t* p) { return p[0] | (p[1] << 8); }
uint32_t le32(const uint8_t* p) {
  return le16(p) | (static_cast<uint32_t>(le16(p + 2)) << 16);
}

bool readExact(FileSystem& fs, const char* path, uint32_t off, void* buf,
               size_t len) {
  size_t got = 0;
  return fs.read(path, off, buf, len, got) == Result::Ok && got == len;
}

struct ZipEntry {
  uint16_t method;
  uint32_t data, packed, size;  // data = offset of the first packed byte
};

Result zipFind(FileSystem& fs, const char* zip, const char* name, ZipEntry& e) {
  uint32_t fileSize = 0;
  if (fs.size(zip, fileSize) != Result::Ok) return Result::NotFound;
  if (fileSize < 22) return Result::Corrupt;
  uint8_t tail[1046];
  size_t n = fileSize < sizeof(tail) ? fileSize : sizeof(tail);
  if (!readExact(fs, zip, fileSize - n, tail, n)) return Result::IoError;
  size_t i = n - 22;
  while (le32(tail + i) != 0x06054b50) {
    if (i-- == 0) return Result::Corrupt;
  }
  uint16_t total = le16(tail + i + 10);
  uint32_t off = le32(tail + i + 16);
  const size_t wanted = strlen(name);
  for (uint16_t k = 0; k < total; ++k) {
    uint8_t h[46];
    if (!readExact(fs, zip, off, h, sizeof(h)) || le32(h) != 0x02014b50) {
      return Result::Corrupt;
    }
    uint16_t nameLen = le16(h + 28);
    char entry[PATH_LEN];
    if (nameLen == wanted && nameLen < sizeof(entry)) {
      if (!readExact(fs, zip, off + 46, entry, nameLen)) return Result::IoError;
      if (memcmp(entry, name, nameLen) == 0) {
        if (le16(h + 8) & 1) return Result::Unsupported;  // encrypted
        uint8_t local[30];
        uint32_t at = le32(h + 42);
        if (!readExact(fs, zip, at, local, sizeof(local)) ||
            le32(local) != 0x04034b50) {
          return Result::Corrupt;
        }
        e.method = le16(h + 10);
        e.packed = le32(h + 20);
        e.size = le32(h + 24);
        e.data = at + 30 + le16(local + 26) + le16(local + 28);
        if (e.method != 0 && e.method != 8) return Result::Unsupported;
        if (static_cast<uint64_t>(e.data) + e.packed > fileSize) {
          return Result::Corrupt;
        }
        return Result::Ok;
      }
    }
    off += 46 + nameLen + le16(h + 30) + le16(h + 32);
  }
  return Result::NotFound;
}

using Sink = bool (*)(const uint8_t* data, size_t len, void* context);

// Streaming DEFLATE decoder (RFC 1951). Uses a 32 KB heap window.
class Inflater {
 public:
  Inflater(FileSystem& fs, const char* path, uint32_t off, uint32_t len,
           uint8_t* window, Sink sink, void* context)
      : fs_(fs), path_(path), off_(off), left_(len), window_(window),
        sink_(sink), context_(context) {}

  bool run() {
    int last = 0;
    do {
      last = bits(1);
      int type = bits(2);
      if (type == 0) stored();
      else if (type == 1) fixed();
      else if (type == 2) dynamic();
      else ok_ = false;
    } while (ok_ && !last);
    return ok_ && flush();
  }

 private:
  struct Huffman {
    uint16_t count[16];
    uint16_t symbol[288];
  };

  int nextByte() {
    if (inPos_ == inLen_) {
      size_t want = left_ < sizeof(in_) ? left_ : sizeof(in_);
      if (!want || !readExact(fs_, path_, off_, in_, want)) {
        ok_ = false;
        return 0;
      }
      off_ += want;
      left_ -= want;
      inPos_ = 0;
      inLen_ = want;
    }
    return in_[inPos_++];
  }

  uint32_t bits(int need) {
    while (bitCount_ < need) {
      bitBuf_ |= static_cast<uint32_t>(nextByte()) << bitCount_;
      bitCount_ += 8;
    }
    uint32_t v = bitBuf_ & ((1u << need) - 1);
    bitBuf_ >>= need;
    bitCount_ -= need;
    return v;
  }

  bool flush() {
    if (pos_ && !sink_(window_, pos_, context_)) ok_ = false;
    pos_ = 0;
    return ok_;
  }

  void emit(uint8_t c) {
    if (++total_ > MAX_CHAPTER) {
      ok_ = false;
      return;
    }
    window_[pos_++] = c;
    if (pos_ == WINDOW) flush();
  }

  static bool build(Huffman& h, const uint8_t* lengths, int n) {
    memset(h.count, 0, sizeof(h.count));
    for (int i = 0; i < n; ++i) h.count[lengths[i]]++;
    int left = 1;
    for (int len = 1; len < 16; ++len) {
      left = (left << 1) - h.count[len];
      if (left < 0) return false;  // over-subscribed
    }
    uint16_t offs[16];
    offs[1] = 0;
    for (int len = 1; len < 15; ++len) offs[len + 1] = offs[len] + h.count[len];
    for (int i = 0; i < n; ++i) {
      if (lengths[i]) h.symbol[offs[lengths[i]]++] = i;
    }
    return true;
  }

  int decode(const Huffman& h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16 && ok_; ++len) {
      code |= bits(1);
      int count = h.count[len];
      if (code - first < count) return h.symbol[index + code - first];
      index += count;
      first = (first + count) << 1;
      code <<= 1;
    }
    ok_ = false;
    return 0;
  }

  void stored() {
    bitBuf_ = 0;
    bitCount_ = 0;
    uint16_t len = nextByte();
    len |= nextByte() << 8;
    uint16_t inv = nextByte();
    inv |= nextByte() << 8;
    if (len != static_cast<uint16_t>(~inv)) ok_ = false;
    while (ok_ && len--) emit(nextByte());
  }

  void codes(const Huffman& lit, const Huffman& dist) {
    static const uint16_t LBASE[29] = {
        3,  4,  5,  6,  7,  8,  9,  10,  11,  13,  15,  17,  19,  23, 27,
        31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t LEXT[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1,
                                     1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
                                     4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t DBASE[30] = {
        1,    2,    3,    4,    5,    7,     9,     13,    17,   25,
        33,   49,   65,   97,   129,  193,   257,   385,   513,  769,
        1025, 1537, 2049, 3073, 4097, 6145,  8193,  12289, 16385, 24577};
    static const uint8_t DEXT[30] = {0, 0, 0,  0,  1,  1,  2,  2,  3,  3,
                                     4, 4, 5,  5,  6,  6,  7,  7,  8,  8,
                                     9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    while (ok_) {
      int s = decode(lit);
      if (s < 256) {
        emit(s);
      } else if (s == 256) {
        return;
      } else {
        s -= 257;
        if (s >= 29) break;
        int len = LBASE[s] + bits(LEXT[s]);
        int d = decode(dist);
        if (d >= 30) break;
        uint32_t back = DBASE[d] + bits(DEXT[d]);
        if (back > total_) break;
        while (ok_ && len--) emit(window_[(pos_ + WINDOW - back) % WINDOW]);
      }
    }
    ok_ = false;
  }

  void fixed() {
    uint8_t len[288];
    Huffman lit, dist;
    for (int i = 0; i < 288; ++i) {
      len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
    }
    build(lit, len, 288);
    memset(len, 5, 30);
    build(dist, len, 30);
    codes(lit, dist);
  }

  void dynamic() {
    static const uint8_t ORDER[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                      11, 4,  12, 3, 13, 2, 14, 1, 15};
    int nlit = bits(5) + 257, ndist = bits(5) + 1, ncode = bits(4) + 4;
    if (nlit > 286 || ndist > 30) {
      ok_ = false;
      return;
    }
    uint8_t len[316] = {};
    for (int i = 0; i < ncode; ++i) len[ORDER[i]] = bits(3);
    Huffman lit, dist;
    if (!build(lit, len, 19)) {
      ok_ = false;
      return;
    }
    int i = 0;
    while (ok_ && i < nlit + ndist) {
      int s = decode(lit);
      if (s < 16) {
        len[i++] = s;
        continue;
      }
      uint8_t value = 0;
      int repeat;
      if (s == 16) {
        if (i == 0) break;
        value = len[i - 1];
        repeat = 3 + bits(2);
      } else {
        repeat = s == 17 ? 3 + bits(3) : 11 + bits(7);
      }
      if (i + repeat > nlit + ndist) break;
      while (repeat--) len[i++] = value;
    }
    if (i != nlit + ndist || !build(lit, len, nlit) ||
        !build(dist, len + nlit, ndist)) {
      ok_ = false;
      return;
    }
    codes(lit, dist);
  }

  FileSystem& fs_;
  const char* path_;
  uint32_t off_, left_;
  uint8_t* window_;
  Sink sink_;
  void* context_;
  uint8_t in_[512];
  size_t inPos_ = 0, inLen_ = 0, pos_ = 0;
  uint32_t bitBuf_ = 0, total_ = 0;
  int bitCount_ = 0;
  bool ok_ = true;
};

Result zipExtract(FileSystem& fs, const char* zip, const ZipEntry& e,
                  Sink sink, void* context) {
  if (e.method == 0) {
    uint8_t buf[512];
    for (uint32_t done = 0; done < e.packed;) {
      size_t n = e.packed - done;
      if (n > sizeof(buf)) n = sizeof(buf);
      if (!readExact(fs, zip, e.data + done, buf, n) || !sink(buf, n, context)) {
        return Result::IoError;
      }
      done += n;
    }
    return Result::Ok;
  }
  uint8_t* window = static_cast<uint8_t*>(malloc(WINDOW));
  if (!window) return Result::Full;
  Inflater inflater(fs, zip, e.data, e.packed, window, sink, context);
  bool ok = inflater.run();
  free(window);
  return ok ? Result::Ok : Result::Corrupt;
}

// ===== EPUB READER: MARKUP TO TEXT =====
struct TextFilter {
  FileSystem* fs;
  const char* out;
  char buf[1024];
  size_t len = 0;
  char tag[16], entity[12];
  size_t tagLen = 0, entLen = 0;
  uint8_t newlines = 2;
  char quote = 0;
  bool inTag = false, tagNameDone = false, inEntity = false, space = false;
  bool comment = false, failed = false;
  uint8_t dashes = 0, skip = 0;

  void flush() {
    if (len && fs->append(out, buf, len) != Result::Ok) failed = true;
    len = 0;
  }
  void raw(char c) {
    buf[len++] = c;
    if (len == sizeof(buf)) flush();
  }
  void newline() {
    space = false;
    if (newlines < 2) {
      raw('\n');
      ++newlines;
    }
  }
  void text(char c) {
    if (skip) return;
    if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
      space = true;
      return;
    }
    if (space && !newlines) raw(' ');
    space = false;
    newlines = 0;
    raw(c);
  }

  void codepoint(uint32_t c) {
    if (c == 0 || c > 0x10FFFF) return;
    if (c == 160 || c < 128) {
      text(c == 160 ? ' ' : static_cast<char>(c));
    } else if (c < 0x800) {
      text(0xC0 | (c >> 6));
      text(0x80 | (c & 63));
    } else if (c < 0x10000) {
      text(0xE0 | (c >> 12));
      text(0x80 | ((c >> 6) & 63));
      text(0x80 | (c & 63));
    } else {
      text(0xF0 | (c >> 18));
      text(0x80 | ((c >> 12) & 63));
      text(0x80 | ((c >> 6) & 63));
      text(0x80 | (c & 63));
    }
  }

  void endEntity() {
    entity[entLen] = '\0';
    static const struct { const char* name; uint16_t code; } NAMES[] = {
        {"amp", '&'},      {"lt", '<'},       {"gt", '>'},
        {"quot", '"'},     {"apos", '\''},    {"nbsp", 160},
        {"mdash", 0x2014}, {"ndash", 0x2013}, {"hellip", 0x2026},
        {"lsquo", 0x2018}, {"rsquo", 0x2019}, {"ldquo", 0x201C},
        {"rdquo", 0x201D}};
    if (entity[0] == '#') {
      bool hex = entity[1] == 'x' || entity[1] == 'X';
      codepoint(strtoul(entity + (hex ? 2 : 1), nullptr, hex ? 16 : 10));
      return;
    }
    for (const auto& n : NAMES) {
      if (strcmp(n.name, entity) == 0) {
        codepoint(n.code);
        return;
      }
    }
    text(' ');
  }

  void endTag(bool selfClosing) {
    tag[tagLen] = '\0';
    bool closing = tag[0] == '/';
    const char* name = tag + (closing ? 1 : 0);
    if (!strcmp(name, "head") || !strcmp(name, "script") ||
        !strcmp(name, "style")) {
      if (closing) {
        if (skip) --skip;
      } else if (!selfClosing) {
        ++skip;
      }
      return;
    }
    static const char* const BLOCKS[] = {"p",  "div", "br", "li", "tr",
                                         "h1", "h2",  "h3", "h4", "h5",
                                         "h6", "blockquote", "section"};
    for (const char* b : BLOCKS) {
      if (!skip && strcmp(name, b) == 0) newline();
    }
  }

  void feed(char c) {
    if (comment) {
      if (c == '>' && dashes >= 2) comment = false;
      dashes = c == '-' ? dashes + 1 : 0;
    } else if (inTag) {
      if (quote) {
        if (c == quote) quote = 0;
      } else if (c == '>') {
        inTag = false;
        endTag(last_ == '/');
      } else if (c == '"' || c == '\'') {
        quote = c;
      } else if (c == ' ' || c == '\n' || c == '\r' || c == '\t' ||
                 (c == '/' && tagLen)) {
        tagNameDone = true;
      } else if (!tagNameDone && tagLen < sizeof(tag) - 1) {
        tag[tagLen++] = lower(c);
        if (tagLen == 3 && memcmp(tag, "!--", 3) == 0) {
          inTag = false;
          comment = true;
          dashes = 0;
        }
      }
      last_ = c;
    } else if (inEntity) {
      if (c == ';') {
        inEntity = false;
        endEntity();
      } else if (entLen < sizeof(entity) - 1) {
        entity[entLen++] = c;
      } else {
        inEntity = false;
      }
    } else if (c == '<') {
      inTag = true;
      tagNameDone = false;
      tagLen = 0;
      last_ = 0;
    } else if (c == '&') {
      inEntity = true;
      entLen = 0;
    } else {
      text(c);
    }
  }

  static bool sink(const uint8_t* d, size_t n, void* context) {
    TextFilter& f = *static_cast<TextFilter*>(context);
    for (size_t i = 0; i < n; ++i) f.feed(static_cast<char>(d[i]));
    return !f.failed;
  }

 private:
  char last_ = 0;
};

// ===== EPUB READER: PACKAGE PARSING =====
struct Conversion {
  FileSystem* fs = nullptr;
  char epub[PATH_LEN] = {}, part[PATH_LEN] = {}, dir[PATH_LEN] = {};
  char* opf = nullptr;
  const char* spine = nullptr;  // next <itemref
  size_t total = 0, done = 0;
  bool active = false;

  void reset() {
    free(opf);
    opf = nullptr;
    spine = nullptr;
    total = done = 0;
    active = false;
  }
} conv;  // one Reader exists in this firmware

struct MemorySink {
  char* data;
  size_t len, cap;
  static bool sink(const uint8_t* d, size_t n, void* context) {
    MemorySink& m = *static_cast<MemorySink*>(context);
    if (n > m.cap - m.len) return false;
    memcpy(m.data + m.len, d, n);
    m.len += n;
    return true;
  }
};

// Returns a terminated heap copy of a small zip entry, or nullptr.
char* zipText(FileSystem& fs, const char* zip, const char* name, size_t max) {
  ZipEntry e;
  if (zipFind(fs, zip, name, e) != Result::Ok || e.size > max) return nullptr;
  MemorySink m{static_cast<char*>(malloc(e.size + 1)), 0, e.size};
  if (!m.data) return nullptr;
  if (zipExtract(fs, zip, e, MemorySink::sink, &m) != Result::Ok) {
    free(m.data);
    return nullptr;
  }
  m.data[m.len] = '\0';
  return m.data;
}

// Finds name="value" inside one tag [tag, end).
bool attribute(const char* tag, const char* end, const char* name, char* out,
               size_t size) {
  size_t n = strlen(name);
  for (const char* p = tag + 1; p + n + 2 < end; ++p) {
    if (strncmp(p, name, n) || p[n] != '=' ||
        !strchr(" \t\r\n", p[-1])) {
      continue;
    }
    char q = p[n + 1];
    if (q != '"' && q != '\'') continue;
    const char* v = p + n + 2;
    const char* stop = static_cast<const char*>(memchr(v, q, end - v));
    if (!stop || static_cast<size_t>(stop - v) >= size) return false;
    memcpy(out, v, stop - v);
    out[stop - v] = '\0';
    return true;
  }
  return false;
}

// Next <name ...> or <ns:name ...> tag.
const char* findTag(const char* from, const char* name, const char** end) {
  size_t n = strlen(name);
  for (const char* p = strchr(from, '<'); p; p = strchr(p + 1, '<')) {
    const char* q = p + 1;
    const char* colon = q + strcspn(q, ": \t\r\n/>");
    if (*colon == ':') q = colon + 1;
    if (strncmp(q, name, n) || !strchr(" \t\r\n/>", q[n])) continue;
    *end = strchr(p, '>');
    return *end ? p : nullptr;
  }
  return nullptr;
}

int hexValue(char c) {
  c = lower(c);
  if (c >= '0' && c <= '9') return c - '0';
  return (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
}

// Joins the OPF folder with a manifest href and removes %xx, "." and "..".
void resolvePath(char (&out)[PATH_LEN], const char* dir, const char* href) {
  char joined[PATH_LEN * 2];
  size_t n = snprintf(joined, sizeof(joined), "%s", dir);
  for (const char* p = href; *p && *p != '#' && n < sizeof(joined) - 1; ++p) {
    if (*p == '%' && hexValue(p[1]) >= 0 && hexValue(p[2]) >= 0) {
      joined[n++] = hexValue(p[1]) * 16 + hexValue(p[2]);
      p += 2;
    } else {
      joined[n++] = *p;
    }
  }
  joined[n] = '\0';
  size_t len = 0;
  out[0] = '\0';
  for (char* part = strtok(joined, "/"); part; part = strtok(nullptr, "/")) {
    if (!strcmp(part, ".")) continue;
    if (!strcmp(part, "..")) {
      char* slash = strrchr(out, '/');
      len = slash ? slash - out : 0;
    } else {
      int w = snprintf(out + len, PATH_LEN - len, "%s%s", len ? "/" : "", part);
      if (w < 0 || len + w >= PATH_LEN) return;
      len += w;
    }
    out[len] = '\0';
  }
}

Result startConversion(FileSystem& fs, const char* epub, const char* part) {
  conv.reset();
  conv.fs = &fs;
  copyText(conv.epub, sizeof(conv.epub), epub);
  copyText(conv.part, sizeof(conv.part), part);

  ZipEntry drm;
  if (zipFind(fs, epub, "META-INF/rights.xml", drm) == Result::Ok) {
    return Result::Unsupported;
  }
  char* container = zipText(fs, epub, "META-INF/container.xml", 8192);
  if (!container) return Result::Corrupt;
  char opfPath[PATH_LEN] = {};
  const char* end = nullptr;
  const char* tag = findTag(container, "rootfile", &end);
  bool found = tag && attribute(tag, end, "full-path", opfPath, sizeof(opfPath));
  free(container);
  if (!found) return Result::Corrupt;

  conv.opf = zipText(fs, epub, opfPath, MAX_OPF);
  if (!conv.opf) return Result::Unsupported;  // missing or too large
  copyText(conv.dir, sizeof(conv.dir), opfPath);
  char* slash = strrchr(conv.dir, '/');
  if (slash) slash[1] = '\0';
  else conv.dir[0] = '\0';

  conv.spine = findTag(conv.opf, "itemref", &end);
  for (const char* p = conv.spine; p; p = findTag(end, "itemref", &end)) {
    ++conv.total;
  }
  if (!conv.total) return Result::Corrupt;
  Result r = fs.write(part, "", 0);
  conv.active = r == Result::Ok;
  return r;
}

// Converts one spine item. Sets conv.done == conv.total when finished.
Result convertStep() {
  const char* end = strchr(conv.spine, '>');
  char id[96] = {}, value[96], href[PATH_LEN] = {};
  if (!end || !attribute(conv.spine, end, "idref", id, sizeof(id))) {
    return Result::Corrupt;
  }
  const char* itemEnd = nullptr;
  for (const char* item = findTag(conv.opf, "item", &itemEnd); item;
       item = findTag(itemEnd, "item", &itemEnd)) {
    if (attribute(item, itemEnd, "id", value, sizeof(value)) &&
        !strcmp(value, id)) {
      attribute(item, itemEnd, "href", href, sizeof(href));
      break;
    }
  }
  char path[PATH_LEN];
  resolvePath(path, conv.dir, href);
  ZipEntry e;
  Result r = zipFind(*conv.fs, conv.epub, path, e);
  if (r != Result::Ok) return r;

  TextFilter* filter = new (std::nothrow) TextFilter();
  if (!filter) return Result::Full;
  filter->fs = conv.fs;
  filter->out = conv.part;
  r = zipExtract(*conv.fs, conv.epub, e, TextFilter::sink, filter);
  filter->newline();
  filter->newline();
  filter->flush();
  if (filter->failed) r = Result::IoError;
  delete filter;
  if (r != Result::Ok) return r;

  ++conv.done;
  const char* nextEnd = nullptr;
  conv.spine = findTag(end, "itemref", &nextEnd);
  return Result::Ok;
}

const char* describe(Result r) {
  switch (r) {
    case Result::NoCard: return "No SD card.";
    case Result::Full: return "Not enough space or memory.";
    case Result::Unsupported: return "This EPUB is protected or unsupported.";
    case Result::NotFound: return "A file inside the EPUB is missing.";
    case Result::Corrupt: return "This EPUB appears to be damaged.";
    default: return "Could not read the file.";
  }
}

// ===== TXT READER: PAGINATION =====
constexpr int PAGE_LINES = 12;
constexpr int LINE_CHARS = 64;  // provisional; tune on real screen

// Number of bytes from buf that make one page.
size_t pageLength(const char* buf, size_t n, bool atEnd) {
  int lines = 0, column = 0;
  size_t i = 0, lastBreak = 0;
  for (; i < n; ++i) {
    uint8_t c = buf[i];
    if (c == '\n' || c == ' ') lastBreak = i + 1;
    if (c == '\n') {
      column = 0;
      ++lines;
    } else if ((c & 0xC0) != 0x80 && ++column > LINE_CHARS) {
      column = 1;
      ++lines;
    }
    if (lines >= PAGE_LINES) break;
  }
  if (i == n && atEnd) return n;
  if (i < n && buf[i] == '\n') return i + 1;
  if (lastBreak > i / 2) return lastBreak;
  while (i > 1 && (static_cast<uint8_t>(buf[i]) & 0xC0) == 0x80) --i;
  return i;
}

uint32_t hashName(const char* s, uint32_t h) {
  for (; *s; ++s) h = (h ^ static_cast<uint8_t>(*s)) * 16777619u;
  return h;
}

// Starts of pages turned past, so "Previous" returns to exactly the same page.
uint32_t turned[64];
size_t turnedCount = 0;

}  // namespace

// ===== TXT AND EPUB READER =====
Result Reader::open(FileSystem& fs, const DocumentMeta& doc) {
  close();
  if (!storage::isSafeFileName(doc.name)) return Result::Invalid;
  if (!fs.mounted()) return Result::NoCard;
  offset_ = doc.position;

  char book[PATH_LEN];
  snprintf(book, sizeof(book), "/books/%s", doc.name);
  if (doc.type == DocType::Txt) {
    copyText(textPath_, sizeof(textPath_), book);
  } else {
    snprintf(textPath_, sizeof(textPath_), "/cache/%08lx-%lu.txt",
             static_cast<unsigned long>(hashName(doc.name, 2166136261u)),
             static_cast<unsigned long>(doc.sizeBytes));
    if (!fs.exists(textPath_)) {
      char part[PATH_LEN + 8];
      snprintf(part, sizeof(part), "%s.part", textPath_);
      Result r = startConversion(fs, book, part);
      if (r != Result::Ok) {
        conv.reset();
        copyText(page_, sizeof(page_), describe(r));
      }
      return r;
    }
  }
  Result r = fs.size(textPath_, length_);
  if (r != Result::Ok) return r;
  if (offset_ >= length_) offset_ = 0;
  return loadPage(fs);
}

void Reader::close() {
  if (conv.active) conv.fs->remove(conv.part);
  conv.reset();
  textPath_[0] = page_[0] = '\0';
  offset_ = nextOffset_ = length_ = 0;
  ready_ = false;
  turnedCount = 0;
}

// While not ready, a non-empty page() holds an error message.
void Reader::tick() {
  if (!conv.active) return;
  FileSystem& fs = *conv.fs;
  Result r = convertStep();
  if (r == Result::Ok && conv.done < conv.total && conv.spine) return;
  if (r == Result::Ok) r = fs.rename(conv.part, textPath_);
  if (r != Result::Ok) fs.remove(conv.part);
  conv.reset();
  if (r == Result::Ok) r = fs.size(textPath_, length_);
  if (r == Result::Ok) {
    if (offset_ >= length_) offset_ = 0;
    r = loadPage(fs);
  }
  if (r != Result::Ok) copyText(page_, sizeof(page_), describe(r));
}

bool Reader::ready() const { return ready_; }

uint8_t Reader::progressPercent() const {
  if (!ready_) {
    return conv.total ? static_cast<uint8_t>(conv.done * 100 / conv.total) : 0;
  }
  return length_ ? static_cast<uint8_t>(uint64_t(nextOffset_) * 100 / length_)
                 : 100;
}

Result Reader::loadPage(FileSystem& fs) {
  size_t got = 0;
  Result r = fs.read(textPath_, offset_, page_, PAGE_BYTES, got);
  if (r != Result::Ok) {
    ready_ = false;
    page_[0] = '\0';
    return r;
  }
  size_t used = pageLength(page_, got, offset_ + got >= length_);
  page_[used] = '\0';
  nextOffset_ = offset_ + used;
  ready_ = true;
  return Result::Ok;
}

Result Reader::nextPage(FileSystem& fs) {
  if (!ready_) return Result::Busy;
  if (nextOffset_ >= length_ || nextOffset_ == offset_) return Result::NotFound;
  if (turnedCount == 64) {
    memmove(turned, turned + 1, 63 * sizeof(turned[0]));
    --turnedCount;
  }
  turned[turnedCount++] = offset_;
  offset_ = nextOffset_;
  return loadPage(fs);
}

// Without history (e.g. after reopening) it re-paginates from an earlier point and keeps the last page before this one.
Result Reader::previousPage(FileSystem& fs) {
  if (!ready_) return Result::Busy;
  if (offset_ == 0) return Result::NotFound;
  if (turnedCount) {
    offset_ = turned[--turnedCount];
    return loadPage(fs);
  }
  const uint32_t target = offset_;
  uint32_t start = target > 3 * PAGE_BYTES ? target - 3 * PAGE_BYTES : 0;
  if (start) {
    size_t got = 0;
    Result r = fs.read(textPath_, start, page_, PAGE_BYTES, got);
    if (r != Result::Ok) return r;
    size_t i = 0;
    while (i < got && page_[i] != '\n') ++i;
    if (i == got) {
      for (i = 0; i < got && page_[i] != ' '; ++i) {
      }
    }
    start += i < got ? i + 1 : 0;
  }
  uint32_t previous = start;
  for (offset_ = start; offset_ < target;) {
    previous = offset_;
    Result r = loadPage(fs);
    if (r != Result::Ok) return r;
    if (nextOffset_ == offset_) break;
    offset_ = nextOffset_;
  }
  offset_ = previous;
  return loadPage(fs);
}

// ===== WIFI UPLOAD =====
#ifdef ARDUINO
namespace {

constexpr uint32_t CONNECT_MS = 20000, IDLE_MS = 600000;
constexpr uint32_t MAX_UPLOAD = 20UL * 1024 * 1024;
constexpr uint8_t MAX_BAD_PINS = 5;

struct Upload {
  WebServer* server = nullptr;
  FileSystem* fs = nullptr;
  char part[PATH_LEN], target[PATH_LEN];
  uint8_t buf[4096];
  size_t len = 0;
  uint32_t size = 0;
  Result result = Result::Invalid;
  bool open = false;
  uint8_t badPins = 0;
} up;

const char UPLOAD_PAGE[] =
    "<!doctype html><meta name=viewport content='width=device-width'>"
    "<title>PageMate</title><h2>Send a .txt or .epub</h2>"
    "<p>PIN <input id=p inputmode=numeric maxlength=6></p>"
    "<p><input id=f type=file accept='.txt,.epub'></p>"
    "<button onclick=go()>Upload</button><p><progress id=b value=0 max=1>"
    "</progress> <span id=s></span><script>function go(){var x=new "
    "XMLHttpRequest(),d=new FormData();if(!f.files[0])return;"
    "d.append('file',f.files[0]);x.upload.onprogress=function(e){"
    "b.value=e.loaded/e.total};x.onload=function(){s.textContent="
    "x.responseText};x.onerror=function(){s.textContent='Connection lost'};"
    "x.open('POST','/upload?pin='+encodeURIComponent(p.value));x.send(d)}"
    "</script>";

void abortUpload() {
  if (up.open) up.fs->remove(up.part);
  up.open = false;
}

bool flushUpload() {
  if (up.len && up.fs->append(up.part, up.buf, up.len) != Result::Ok) {
    return false;
  }
  up.len = 0;
  return true;
}

}  // namespace
#endif

Result Uploader::start(const Settings& settings, FileSystem& fs,
                       uint32_t nowMs) {
  stop();
  error_ = Result::Ok;
#ifdef ARDUINO
  if (!fs.mounted()) return error_ = Result::NoCard;
  if (!settings.wifiSsid[0]) return error_ = Result::Invalid;
  up.fs = &fs;
  up.badPins = 0;
  received_ = 0;
  WiFi.mode(WIFI_STA);
  if (WiFi.status() != WL_CONNECTED) {
    WiFi.begin(settings.wifiSsid, settings.wifiPass);
  }
  // Read after the radio is on so esp_random() has a hardware noise source.
  snprintf(pin_, sizeof(pin_), "%06lu",
           static_cast<unsigned long>(esp_random() % 1000000));
  state_ = UploadState::Connecting;
  lastActivityMs_ = nowMs;
  return Result::Ok;
#else
  (void)settings;
  (void)fs;
  (void)nowMs;
  return error_ = Result::Unsupported;
#endif
}

void Uploader::stop() {
#ifdef ARDUINO
  abortUpload();
  if (up.server) {
    up.server->stop();
    delete up.server;
    up.server = nullptr;
  }
#endif
  state_ = UploadState::Off;
  pin_[0] = address_[0] = '\0';
}

// Note: WebServer receives a whole file inside handleClient(), so the screen
// does not update during a transfer. The browser shows the progress bar.
void Uploader::tick(uint32_t nowMs) {
#ifdef ARDUINO
  if (state_ == UploadState::Off || state_ == UploadState::Failed) return;
  if (state_ == UploadState::Connecting) {
    if (WiFi.status() != WL_CONNECTED) {
      if (nowMs - lastActivityMs_ > CONNECT_MS) {
        state_ = UploadState::Failed;
        error_ = Result::NotFound;
      }
      return;
    }
    up.server = new (std::nothrow) WebServer(80);
    if (!up.server) {
      state_ = UploadState::Failed;
      error_ = Result::Full;
      return;
    }
    up.server->on("/", HTTP_GET, [] {
      up.server->send(200, "text/html", UPLOAD_PAGE);
    });
    up.server->on(
        "/upload", HTTP_POST,
        [this] {
          const char* message =
              up.result == Result::Ok ? "Saved."
              : up.result == Result::Busy ? "A file with that name exists."
              : up.result == Result::Full ? "Too large or card full."
                                          : "Rejected. Check PIN and file name.";
          up.server->send(up.result == Result::Ok ? 200 : 400, "text/plain",
                          message);
          up.result = Result::Invalid;
          if (up.badPins >= MAX_BAD_PINS) {
            error_ = Result::Invalid;
            state_ = UploadState::Failed;
          }
        },
        [this] {
          HTTPUpload& u = up.server->upload();
          lastActivityMs_ = millis();
          if (u.status == UPLOAD_FILE_START) {
            abortUpload();
            up.len = up.size = 0;
            up.result = Result::Invalid;
            if (up.badPins >= MAX_BAD_PINS) return;
            if (up.server->arg("pin") != pin_) {
              ++up.badPins;
              return;
            }
            const char* name = u.filename.c_str();
            if (!storage::isSafeFileName(name) ||
                !(endsWithNoCase(name, ".txt") ||
                  endsWithNoCase(name, ".epub"))) {
              return;
            }
            snprintf(up.target, sizeof(up.target), "/books/%s", name);
            snprintf(up.part, sizeof(up.part), "/books/upload.part");
            if (up.fs->exists(up.target)) {
              up.result = Result::Busy;
              return;
            }
            up.result = up.fs->write(up.part, "", 0);
            up.open = up.result == Result::Ok;
            state_ = UploadState::Receiving;
          } else if (u.status == UPLOAD_FILE_WRITE && up.open) {
            up.size += u.currentSize;
            bool ok = up.size <= MAX_UPLOAD;
            for (size_t done = 0; ok && done < u.currentSize;) {
              size_t n = u.currentSize - done;
              if (n > sizeof(up.buf) - up.len) n = sizeof(up.buf) - up.len;
              memcpy(up.buf + up.len, u.buf + done, n);
              up.len += n;
              done += n;
              if (up.len == sizeof(up.buf)) ok = flushUpload();
            }
            if (!ok) {
              up.result = Result::Full;
              abortUpload();
            }
          } else if (u.status == UPLOAD_FILE_END && up.open) {
            up.result = flushUpload() ? up.fs->rename(up.part, up.target)
                                      : Result::Full;
            if (up.result == Result::Ok) {
              up.open = false;
              received_ += up.size;
            } else {
              abortUpload();
            }
            state_ = UploadState::Listening;
          } else if (u.status == UPLOAD_FILE_ABORTED) {
            abortUpload();
            state_ = UploadState::Listening;
          }
        });
    up.server->begin();
    snprintf(address_, sizeof(address_), "http://%s",
             WiFi.localIP().toString().c_str());
    state_ = UploadState::Listening;
    lastActivityMs_ = nowMs;
    return;
  }
  if (WiFi.status() != WL_CONNECTED) {
    stop();
    state_ = UploadState::Failed;
    error_ = Result::IoError;
    return;
  }
  up.server->handleClient();
  if (state_ == UploadState::Failed) return;
  if (state_ == UploadState::Receiving && !up.open) state_ = UploadState::Listening;
  // millis() may be newer than nowMs after a transfer, so compare signed.
  if (static_cast<int32_t>(nowMs - lastActivityMs_) >
      static_cast<int32_t>(IDLE_MS)) {
    stop();
  }
#else
  (void)nowMs;
#endif
}

// ===== CALENDAR =====
int daysInMonth(int year, int month) {
  static const uint8_t DAYS[12] = {31, 28, 31, 30, 31, 30,
                                   31, 31, 30, 31, 30, 31};
  if (month < 1 || month > 12) return 0;
  bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
  return DAYS[month - 1] + (month == 2 && leap ? 1 : 0);
}

bool validDate(const Date& d) {
  return d.year >= 2000 && d.year <= 2099 && d.day >= 1 &&
         d.day <= daysInMonth(d.year, d.month);
}

int weekday(const Date& d) {
  static const int T[12] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
  int y = d.year - (d.month < 3 ? 1 : 0);
  return (y + y / 4 - y / 100 + y / 400 + T[(d.month + 11) % 12] + d.day) % 7;
}

namespace {

uint32_t dateKey(const Date& d) {
  return d.year * 10000u + d.month * 100u + d.day;
}

int compareEvents(const void* a, const void* b) {
  const Event* x = *static_cast<const Event* const*>(a);
  const Event* y = *static_cast<const Event* const*>(b);
  if (dateKey(x->date) != dateKey(y->date)) {
    return dateKey(x->date) < dateKey(y->date) ? -1 : 1;
  }
  return x->minuteOfDay - y->minuteOfDay;
}

bool validEvent(const Event& e) {
  return validDate(e.date) && e.minuteOfDay >= -1 && e.minuteOfDay < 1440 &&
         e.kind <= static_cast<uint8_t>(EventKind::Class) && e.title[0] &&
         memchr(e.title, '\0', sizeof(e.title));
}

size_t selectEvents(const Event* all, size_t count, const Date& d, bool later,
                    const Event** out, size_t max) {
  const Event* found[MAX_EVENTS];
  size_t n = 0;
  for (size_t i = 0; i < count; ++i) {
    uint32_t a = dateKey(all[i].date), b = dateKey(d);
    if (later ? a >= b : a == b) found[n++] = &all[i];
  }
  qsort(found, n, sizeof(found[0]), compareEvents);
  if (n > max) n = max;
  memcpy(out, found, n * sizeof(found[0]));
  return n;
}

}  // namespace

Result Calendar::load(FileSystem& fs) {
  Result r = loadList(fs, EVENTS_PATH, events_, MAX_EVENTS, count_);
  for (size_t i = 0; i < count_; ++i) events_[i].title[TITLE_LEN - 1] = '\0';
  nextId_ = nextIdFor(events_, count_);
  return r;
}

Result Calendar::save(FileSystem& fs) const {
  return saveList(fs, EVENTS_PATH, events_, count_);
}

Result Calendar::add(const Event& e) {
  if (!validEvent(e)) return Result::Invalid;
  if (count_ == MAX_EVENTS) return Result::Full;
  events_[count_] = e;
  events_[count_++].id = nextId_++;
  return Result::Ok;
}

Result Calendar::update(const Event& e) {
  if (!validEvent(e)) return Result::Invalid;
  for (size_t i = 0; i < count_; ++i) {
    if (events_[i].id == e.id) {
      events_[i] = e;
      return Result::Ok;
    }
  }
  return Result::NotFound;
}

Result Calendar::remove(uint32_t id) {
  for (size_t i = 0; i < count_; ++i) {
    if (events_[i].id == id) {
      removeAt(events_, count_, i);
      return Result::Ok;
    }
  }
  return Result::NotFound;
}

size_t Calendar::onDay(const Date& d, const Event** out, size_t max) const {
  return selectEvents(events_, count_, d, false, out, max);
}

size_t Calendar::upcoming(const Date& from, const Event** out,
                          size_t max) const {
  return selectEvents(events_, count_, from, true, out, max);
}

// ===== FLASHCARDS =====
namespace {
void deckPath(char (&out)[PATH_LEN], uint32_t id) {
  snprintf(out, sizeof(out), "/decks/%lu.bin", static_cast<unsigned long>(id));
}
bool validCardText(const char* s) { return s && s[0] && strlen(s) < CARD_LEN; }
bool validTitle(const char* s) { return s && s[0] && strlen(s) < TITLE_LEN; }
}  // namespace

Result Flashcards::load(FileSystem& fs) {
  openDeck_ = -1;
  cardCount_ = 0;
  Result r = loadList(fs, DECKS_PATH, decks_, MAX_DECKS, deckCount_);
  for (size_t i = 0; i < deckCount_; ++i) decks_[i].name[TITLE_LEN - 1] = '\0';
  return r;
}

const DeckInfo* Flashcards::deck(size_t i) const {
  return i < deckCount_ ? &decks_[i] : nullptr;
}

const Card* Flashcards::card(size_t i) const {
  return i < cardCount_ ? &cards_[i] : nullptr;
}

Result Flashcards::createDeck(FileSystem& fs, const char* name) {
  if (!validTitle(name)) return Result::Invalid;
  if (deckCount_ == MAX_DECKS) return Result::Full;
  DeckInfo& d = decks_[deckCount_];
  memset(&d, 0, sizeof(d));
  d.id = nextIdFor(decks_, deckCount_);
  copyText(d.name, sizeof(d.name), name);
  char path[PATH_LEN];
  deckPath(path, d.id);
  removeWithSides(fs, path);  // leftovers from a deleted deck
  Result r = saveList(fs, DECKS_PATH, decks_, deckCount_ + 1);
  if (r == Result::Ok) ++deckCount_;
  return r;
}

Result Flashcards::renameDeck(FileSystem& fs, size_t i, const char* name) {
  if (i >= deckCount_ || !validTitle(name)) return Result::Invalid;
  DeckInfo old = decks_[i];
  copyText(decks_[i].name, TITLE_LEN, name);
  Result r = saveList(fs, DECKS_PATH, decks_, deckCount_);
  if (r != Result::Ok) decks_[i] = old;
  return r;
}

Result Flashcards::deleteDeck(FileSystem& fs, size_t i) {
  if (i >= deckCount_) return Result::Invalid;
  char path[PATH_LEN];
  deckPath(path, decks_[i].id);
  Result r = removeSaved(fs, DECKS_PATH, decks_, deckCount_, i);
  if (r != Result::Ok) return r;
  removeWithSides(fs, path);
  openDeck_ = -1;
  cardCount_ = 0;
  return r;
}

Result Flashcards::openDeck(FileSystem& fs, size_t i) {
  openDeck_ = -1;
  cardCount_ = 0;
  if (i >= deckCount_) return Result::Invalid;
  char path[PATH_LEN];
  deckPath(path, decks_[i].id);
  Result r = loadList(fs, path, cards_, MAX_CARDS, cardCount_);
  if (r != Result::Ok) return r;
  for (size_t k = 0; k < cardCount_; ++k) {
    cards_[k].front[CARD_LEN - 1] = cards_[k].back[CARD_LEN - 1] = '\0';
  }
  openDeck_ = static_cast<int>(i);
  return r;
}

Result Flashcards::addCard(FileSystem& fs, const char* front,
                           const char* back) {
  if (openDeck_ < 0 || !validCardText(front) || !validCardText(back)) {
    return Result::Invalid;
  }
  if (cardCount_ == MAX_CARDS) return Result::Full;
  Card& c = cards_[cardCount_];
  memset(&c, 0, sizeof(c));
  copyText(c.front, CARD_LEN, front);
  copyText(c.back, CARD_LEN, back);
  char path[PATH_LEN];
  deckPath(path, decks_[openDeck_].id);
  Result r = saveList(fs, path, cards_, cardCount_ + 1);
  if (r == Result::Ok) ++cardCount_;
  return r;
}

Result Flashcards::editCard(FileSystem& fs, size_t i, const char* front,
                            const char* back) {
  if (openDeck_ < 0 || i >= cardCount_ || !validCardText(front) ||
      !validCardText(back)) {
    return Result::Invalid;
  }
  Card old = cards_[i];
  copyText(cards_[i].front, CARD_LEN, front);
  copyText(cards_[i].back, CARD_LEN, back);
  char path[PATH_LEN];
  deckPath(path, decks_[openDeck_].id);
  Result r = saveList(fs, path, cards_, cardCount_);
  if (r != Result::Ok) cards_[i] = old;
  return r;
}

Result Flashcards::deleteCard(FileSystem& fs, size_t i) {
  if (openDeck_ < 0) return Result::Invalid;
  char path[PATH_LEN];
  deckPath(path, decks_[openDeck_].id);
  return removeSaved(fs, path, cards_, cardCount_, i);
}

Result Flashcards::grade(FileSystem& fs, size_t i, bool correct) {
  if (openDeck_ < 0 || i >= cardCount_) return Result::Invalid;
  Card& c = cards_[i];
  if (c.seen < UINT16_MAX) {
    ++c.seen;
    if (correct) ++c.correct;
  }
  char path[PATH_LEN];
  deckPath(path, decks_[openDeck_].id);
  return saveList(fs, path, cards_, cardCount_);
}

// ===== NOTES AND TASKS =====
namespace {

void notePath(char (&out)[PATH_LEN], uint32_t id, const char* suffix) {
  snprintf(out, sizeof(out), "/notes/%lu.txt%s",
           static_cast<unsigned long>(id), suffix);
}

Result writeBody(FileSystem& fs, uint32_t id, const char* body) {
  char path[PATH_LEN], tmp[PATH_LEN];
  notePath(path, id, "");
  notePath(tmp, id, ".tmp");
  Result r = fs.write(tmp, body, strlen(body));
  if (r != Result::Ok) return r;
  if (fs.exists(path)) r = fs.remove(path);
  return r == Result::Ok ? fs.rename(tmp, path) : r;
}

}  // namespace

Result Notes::load(FileSystem& fs) {
  Result a = loadList(fs, NOTES_PATH, notes_, MAX_NOTES, noteCount_);
  Result b = loadList(fs, TASKS_PATH, tasks_, MAX_TASKS, taskCount_);
  for (size_t i = 0; i < noteCount_; ++i) notes_[i].title[TITLE_LEN - 1] = '\0';
  for (size_t i = 0; i < taskCount_; ++i) tasks_[i].text[TITLE_LEN - 1] = '\0';
  return a != Result::Ok ? a : b;
}

const NoteInfo* Notes::note(size_t i) const {
  return i < noteCount_ ? &notes_[i] : nullptr;
}

const Task* Notes::task(size_t i) const {
  return i < taskCount_ ? &tasks_[i] : nullptr;
}

Result Notes::readBody(FileSystem& fs, size_t i, char* out, size_t outSize) {
  if (i >= noteCount_ || !out || !outSize) return Result::Invalid;
  out[0] = '\0';
  char path[PATH_LEN];
  notePath(path, notes_[i].id, "");
  if (!fs.exists(path)) notePath(path, notes_[i].id, ".tmp");  // cut-off save
  size_t got = 0;
  Result r = fs.read(path, 0, out, outSize - 1, got);
  out[got] = '\0';
  return r;
}

Result Notes::create(FileSystem& fs, const char* title, const char* body) {
  if (!validTitle(title) || !body || strlen(body) >= NOTE_LEN) {
    return Result::Invalid;
  }
  if (noteCount_ == MAX_NOTES) return Result::Full;
  NoteInfo& n = notes_[noteCount_];
  memset(&n, 0, sizeof(n));
  n.id = nextIdFor(notes_, noteCount_);
  copyText(n.title, TITLE_LEN, title);
  Result r = writeBody(fs, n.id, body);
  if (r == Result::Ok) r = saveList(fs, NOTES_PATH, notes_, noteCount_ + 1);
  if (r == Result::Ok) ++noteCount_;
  return r;
}

Result Notes::edit(FileSystem& fs, size_t i, const char* title,
                   const char* body) {
  if (i >= noteCount_ || !validTitle(title) || !body ||
      strlen(body) >= NOTE_LEN) {
    return Result::Invalid;
  }
  Result r = writeBody(fs, notes_[i].id, body);
  if (r != Result::Ok) return r;
  NoteInfo old = notes_[i];
  copyText(notes_[i].title, TITLE_LEN, title);
  r = saveList(fs, NOTES_PATH, notes_, noteCount_);
  if (r != Result::Ok) notes_[i] = old;
  return r;
}

Result Notes::remove(FileSystem& fs, size_t i) {
  if (i >= noteCount_) return Result::Invalid;
  char path[PATH_LEN];
  notePath(path, notes_[i].id, "");
  Result r = removeSaved(fs, NOTES_PATH, notes_, noteCount_, i);
  if (r == Result::Ok) removeWithSides(fs, path);
  return r;
}

Result Notes::addTask(FileSystem& fs, const char* text) {
  if (!validTitle(text)) return Result::Invalid;
  if (taskCount_ == MAX_TASKS) return Result::Full;
  Task& t = tasks_[taskCount_];
  memset(&t, 0, sizeof(t));
  t.id = nextIdFor(tasks_, taskCount_);
  copyText(t.text, TITLE_LEN, text);
  Result r = saveList(fs, TASKS_PATH, tasks_, taskCount_ + 1);
  if (r == Result::Ok) ++taskCount_;
  return r;
}

Result Notes::editTask(FileSystem& fs, size_t i, const char* text) {
  if (i >= taskCount_ || !validTitle(text)) return Result::Invalid;
  Task old = tasks_[i];
  copyText(tasks_[i].text, TITLE_LEN, text);
  Result r = saveList(fs, TASKS_PATH, tasks_, taskCount_);
  if (r != Result::Ok) tasks_[i] = old;
  return r;
}

Result Notes::toggleTask(FileSystem& fs, size_t i) {
  if (i >= taskCount_) return Result::Invalid;
  tasks_[i].done = !tasks_[i].done;
  Result r = saveList(fs, TASKS_PATH, tasks_, taskCount_);
  if (r != Result::Ok) tasks_[i].done = !tasks_[i].done;
  return r;
}

Result Notes::removeTask(FileSystem& fs, size_t i) {
  return removeSaved(fs, TASKS_PATH, tasks_, taskCount_, i);
}

// ===== SETTINGS =====
bool validSettings(const Settings& s) {
  return (s.theme == Theme::Light || s.theme == Theme::Dark) &&
         s.utcOffsetMin >= -720 && s.utcOffsetMin <= 840 &&
         s.brightness <= 100 &&
         memchr(s.wifiSsid, '\0', sizeof(s.wifiSsid)) &&
         memchr(s.wifiPass, '\0', sizeof(s.wifiPass));
}

// Takes effect even without a card; the result says whether it was saved.
Result applySettings(FileSystem& fs, Settings& current,
                     const Settings& wanted) {
  if (!validSettings(wanted)) return Result::Invalid;
  current = wanted;
  return storage::saveSettings(fs, current);
}

}  // namespace features
}  // namespace pm
