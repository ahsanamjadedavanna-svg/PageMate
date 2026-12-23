// PageMate storage: SD card adapter, safe table files, settings.
#include "storage.h"

#include <stdio.h>
#include <string.h>

#ifdef ARDUINO
#include <Arduino.h>
#include <SD.h>
#include <SPI.h>
#endif

namespace pm {

// ===== SD CARD ADAPTER =====
namespace {

#ifdef ARDUINO
// Pins from Elecrow's Advance 5" documentation. NOT hardware-tested.
// The board's function switch must select the TF card (S1=1, S0=1).
// Elecrow lists CS as not connected to a GPIO; 0 is their placeholder.
constexpr int SD_CLK = 5, SD_MISO_PIN = 4, SD_MOSI_PIN = 6, SD_CS = 0;
constexpr uint32_t SD_HZ = 10000000;
constexpr uint32_t RETRY_MS = 3000;

class SdFileSystem : public FileSystem {
 public:
  // A failed mount is retried at most every 3 s. A card pulled out after
  // mounting is not detected; operations return IoError until restart.
  bool mounted() const override {
    if (mounted_) return true;
    uint32_t now = millis();
    if (tried_ && now - lastTry_ < RETRY_MS) return false;
    tried_ = true;
    lastTry_ = now;
    SPI.begin(SD_CLK, SD_MISO_PIN, SD_MOSI_PIN, SD_CS);
    mounted_ = SD.begin(SD_CS, SPI, SD_HZ);
    if (!mounted_) SD.end();
    return mounted_;
  }

  uint64_t freeBytes() override {
    return mounted() ? SD.totalBytes() - SD.usedBytes() : 0;
  }

  bool exists(const char* path) override {
    return mounted() && SD.exists(path);
  }

  Result size(const char* path, uint32_t& out) override {
    out = 0;
    if (!mounted()) return Result::NoCard;
    File f = SD.open(path, FILE_READ);
    if (!f) return Result::NotFound;
    out = f.size();
    f.close();
    return Result::Ok;
  }

  Result read(const char* path, uint32_t offset, void* buf, size_t len,
              size_t& got) override {
    got = 0;
    if (!mounted()) return Result::NoCard;
    File f = SD.open(path, FILE_READ);
    if (!f) return Result::NotFound;
    if (offset > f.size() || !f.seek(offset)) {
      f.close();
      return Result::Invalid;
    }
    int n = f.read(static_cast<uint8_t*>(buf), len);
    f.close();
    if (n < 0) return Result::IoError;
    got = static_cast<size_t>(n);
    return Result::Ok;
  }

  Result write(const char* path, const void* data, size_t len) override {
    return put(path, FILE_WRITE, data, len);
  }

  Result append(const char* path, const void* data, size_t len) override {
    return put(path, FILE_APPEND, data, len);
  }

  Result remove(const char* path) override {
    if (!mounted()) return Result::NoCard;
    if (!SD.exists(path)) return Result::NotFound;
    return SD.remove(path) ? Result::Ok : Result::IoError;
  }

  Result rename(const char* from, const char* to) override {
    if (!mounted()) return Result::NoCard;
    return SD.rename(from, to) ? Result::Ok : Result::IoError;
  }

  Result makeDir(const char* path) override {
    if (!mounted()) return Result::NoCard;
    return (SD.exists(path) || SD.mkdir(path)) ? Result::Ok : Result::IoError;
  }

  Result list(const char* dir, DirVisitor visit, void* context) override {
    if (!mounted()) return Result::NoCard;
    File root = SD.open(dir);
    if (!root || !root.isDirectory()) return Result::NotFound;
    for (File f = root.openNextFile(); f; f = root.openNextFile()) {
      DirEntry e{f.name(), static_cast<uint32_t>(f.size()), f.isDirectory()};
      visit(e, context);
      f.close();
    }
    root.close();
    return Result::Ok;
  }

 private:
  Result put(const char* path, const char* mode, const void* data, size_t len) {
    if (!mounted()) return Result::NoCard;
    File f = SD.open(path, mode);
    if (!f) return Result::IoError;
    size_t n = len ? f.write(static_cast<const uint8_t*>(data), len) : 0;
    f.close();
    if (n == len) return Result::Ok;
    return freeBytes() < len ? Result::Full : Result::IoError;
  }

  mutable bool mounted_ = false;
  mutable bool tried_ = false;
  mutable uint32_t lastTry_ = 0;
};
using CardImpl = SdFileSystem;

#else
// PC builds have no card: every operation reports NoCard.
class NoFileSystem : public FileSystem {
 public:
  bool mounted() const override { return false; }
  uint64_t freeBytes() override { return 0; }
  bool exists(const char*) override { return false; }
  Result size(const char*, uint32_t& out) override { out = 0; return Result::NoCard; }
  Result read(const char*, uint32_t, void*, size_t, size_t& got) override {
    got = 0;
    return Result::NoCard;
  }
  Result write(const char*, const void*, size_t) override { return Result::NoCard; }
  Result append(const char*, const void*, size_t) override { return Result::NoCard; }
  Result remove(const char*) override { return Result::NoCard; }
  Result rename(const char*, const char*) override { return Result::NoCard; }
  Result makeDir(const char*) override { return Result::NoCard; }
  Result list(const char*, DirVisitor, void*) override { return Result::NoCard; }
};
using CardImpl = NoFileSystem;
#endif

// ===== CHECKSUMMED TABLE FILES =====
constexpr uint32_t TABLE_MAGIC = 0x31544D50;  // "PMT1"
constexpr uint64_t FREE_MARGIN = 4096;
const char* const SETTINGS_PATH = "/data/settings.bin";

struct TableHeader {
  uint32_t magic;
  uint16_t schema;
  uint16_t reserved;
  uint32_t itemSize;
  uint32_t count;
  uint32_t crc;
};

uint32_t crc32Update(uint32_t crc, const void* data, size_t len) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < len; ++i) {
    crc ^= p[i];
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
  }
  return crc;
}

// Checks a whole file without touching the caller's buffer.
Result validate(FileSystem& fs, const char* path, size_t itemSize,
                size_t capacity, TableHeader& h) {
  uint32_t fileSize = 0;
  Result r = fs.size(path, fileSize);
  if (r != Result::Ok) return r;
  size_t got = 0;
  r = fs.read(path, 0, &h, sizeof(h), got);
  if (r != Result::Ok) return r;
  if (got != sizeof(h) || h.magic != TABLE_MAGIC || h.schema != SCHEMA ||
      h.itemSize != itemSize || h.count > capacity ||
      fileSize != sizeof(h) + static_cast<uint64_t>(h.count) * itemSize) {
    return Result::Corrupt;
  }
  uint8_t chunk[128];
  uint32_t crc = 0xFFFFFFFFu;
  uint32_t offset = sizeof(h);
  while (offset < fileSize) {
    size_t want = fileSize - offset;
    if (want > sizeof(chunk)) want = sizeof(chunk);
    r = fs.read(path, offset, chunk, want, got);
    if (r != Result::Ok) return r;
    if (got != want) return Result::IoError;
    crc = crc32Update(crc, chunk, got);
    offset += got;
  }
  return (~crc == h.crc) ? Result::Ok : Result::Corrupt;
}

bool sidePath(char (&out)[PATH_LEN], const char* path, const char* suffix) {
  int n = snprintf(out, PATH_LEN, "%s%s", path, suffix);
  return n > 0 && static_cast<size_t>(n) < PATH_LEN;
}

}  // namespace

namespace storage {

FileSystem& sdCard() {
  static CardImpl card;
  return card;
}

Result begin(FileSystem& fs) {
  if (!fs.mounted()) return Result::NoCard;
  const char* const dirs[] = {"/books", "/data", "/notes", "/decks", "/cache"};
  for (const char* dir : dirs) {
    Result r = fs.makeDir(dir);
    if (r != Result::Ok) return r;
  }
  return Result::Ok;
}

bool isSafeFileName(const char* name) {
  if (!name || !name[0] || name[0] == '.') return false;
  size_t len = 0;
  for (; name[len]; ++len) {
    unsigned char c = static_cast<unsigned char>(name[len]);
    if (len >= NAME_LEN - 1 || c < 32 || c == 127 || strchr("/\\:*?\"<>|", c)) {
      return false;
    }
  }
  return strstr(name, "..") == nullptr;
}

// ===== LOAD AND SAVE =====
Result loadTable(FileSystem& fs, const char* path, void* items,
                 size_t itemSize, size_t capacity, size_t& count) {
  count = 0;
  if (!path || !items || itemSize == 0) return Result::Invalid;
  if (!fs.mounted()) return Result::NoCard;

  char bak[PATH_LEN], tmp[PATH_LEN];
  if (!sidePath(bak, path, ".bak") || !sidePath(tmp, path, ".tmp")) {
    return Result::Invalid;
  }

  Result failure = Result::NotFound;
  const char* const candidates[] = {path, bak, tmp};
  for (const char* candidate : candidates) {
    TableHeader h{};
    Result r = validate(fs, candidate, itemSize, capacity, h);
    if (r == Result::Ok) {
      size_t bytes = h.count * itemSize, got = 0;
      if (bytes) r = fs.read(candidate, sizeof(h), items, bytes, got);
      if (r == Result::Ok && got == bytes) {
        count = h.count;
        return Result::Ok;
      }
      r = Result::IoError;
    }
    if (r != Result::NotFound) failure = r;
  }
  return failure;
}

Result saveTable(FileSystem& fs, const char* path, const void* items,
                 size_t itemSize, size_t count) {
  if (!path || itemSize == 0 || (count && !items)) return Result::Invalid;
  if (!fs.mounted()) return Result::NoCard;

  char bak[PATH_LEN], tmp[PATH_LEN], bad[PATH_LEN];
  if (!sidePath(bak, path, ".bak") || !sidePath(tmp, path, ".tmp") ||
      !sidePath(bad, path, ".bad")) {
    return Result::Invalid;
  }

  const size_t bytes = itemSize * count;
  if (fs.freeBytes() < sizeof(TableHeader) + bytes + FREE_MARGIN) {
    return Result::Full;
  }

  TableHeader h{TABLE_MAGIC, SCHEMA, 0, static_cast<uint32_t>(itemSize),
                static_cast<uint32_t>(count),
                ~crc32Update(0xFFFFFFFFu, items, bytes)};
  Result r = fs.write(tmp, &h, sizeof(h));
  if (r == Result::Ok && bytes) r = fs.append(tmp, items, bytes);

  // Read the new file back before touching the old one.
  TableHeader check{};
  if (r == Result::Ok) r = validate(fs, tmp, itemSize, count, check);
  if (r != Result::Ok) {
    fs.remove(tmp);
    return r;
  }

  if (fs.exists(path)) {
    TableHeader old{};
    if (validate(fs, path, itemSize, SIZE_MAX, old) == Result::Ok) {
      fs.remove(bak);
      r = fs.rename(path, bak);
    } else {
      // Keep the damaged file for recovery; never overwrite a good backup.
      fs.remove(bad);
      r = fs.rename(path, bad);
    }
    if (r != Result::Ok) return r;
  }
  return fs.rename(tmp, path);
}

// ===== SETTINGS =====
Settings defaultSettings() {
  Settings s{};
  s.theme = Theme::Light;
  s.utcOffsetMin = IST_OFFSET_MIN;
  s.brightness = 80;
  return s;
}

Result loadSettings(FileSystem& fs, Settings& out) {
  Settings s{};
  size_t count = 0;
  Result r = loadTable(fs, SETTINGS_PATH, &s, sizeof(s), 1, count);
  if (r == Result::Ok && count != 1) r = Result::Corrupt;
  if (r != Result::Ok) {
    out = defaultSettings();
    return r;
  }
  s.wifiSsid[sizeof(s.wifiSsid) - 1] = '\0';
  s.wifiPass[sizeof(s.wifiPass) - 1] = '\0';
  if (s.theme != Theme::Light && s.theme != Theme::Dark) s.theme = Theme::Light;
  if (s.utcOffsetMin < -720 || s.utcOffsetMin > 840) s.utcOffsetMin = IST_OFFSET_MIN;
  if (s.brightness > 100) s.brightness = 100;
  out = s;
  return Result::Ok;
}

Result saveSettings(FileSystem& fs, const Settings& in) {
  return saveTable(fs, SETTINGS_PATH, &in, sizeof(in), 1);
}

}  // namespace storage
}  // namespace pm
