// Persistent records and storage interface.
#pragma once
#include "app.h"

namespace pm {

// ===== RECORDS (saved to the card; bump SCHEMA if a layout changes) =====
constexpr uint16_t SCHEMA = 1;

enum class DocType : uint8_t { Txt, Epub };

struct Settings {
  Theme theme;
  int16_t utcOffsetMin;
  uint8_t brightness;     // percent, 0-100
  char wifiSsid[33];
  char wifiPass[65];      // stored as plain text on the card
};

struct DocumentMeta {
  char name[NAME_LEN];    // file name inside /books
  DocType type;
  uint32_t sizeBytes;
  uint32_t position;      // byte offset in the readable text
  uint32_t openedSeq;     // higher = opened more recently, 0 = never
};

struct Event {
  uint32_t id;
  Date date;
  int16_t minuteOfDay;    // -1 = all day
  uint8_t kind;           // features::EventKind
  char title[TITLE_LEN];
};

struct DeckInfo { uint32_t id; char name[TITLE_LEN]; };

struct Card {
  char front[CARD_LEN];
  char back[CARD_LEN];
  uint16_t seen, correct;
};

struct NoteInfo { uint32_t id; char title[TITLE_LEN]; };  // body is a separate file

struct Task { uint32_t id; bool done; char text[TITLE_LEN]; };

// ===== FILESYSTEM INTERFACE =====
struct DirEntry { const char* name; uint32_t size; bool isDir; };
using DirVisitor = void (*)(const DirEntry&, void* context);

class FileSystem {
 public:
  virtual ~FileSystem() = default;
  virtual bool mounted() const = 0;
  virtual uint64_t freeBytes() = 0;
  virtual bool exists(const char* path) = 0;
  virtual Result size(const char* path, uint32_t& out) = 0;
  virtual Result read(const char* path, uint32_t offset, void* buf,
                      size_t len, size_t& got) = 0;
  virtual Result write(const char* path, const void* data, size_t len) = 0;
  virtual Result append(const char* path, const void* data, size_t len) = 0;
  virtual Result remove(const char* path) = 0;
  virtual Result rename(const char* from, const char* to) = 0;
  virtual Result makeDir(const char* path) = 0;
  virtual Result list(const char* dir, DirVisitor visit, void* context) = 0;
};

namespace storage {
FileSystem& sdCard();
Result begin(FileSystem& fs);  // mount check and create folders

// Rejects "..", slashes, control characters, empty and over-long names.
bool isSafeFileName(const char* name);

// Checksummed tables: write .tmp, keep old copy as .bak, then rename.
// load falls back to .bak when the main file is damaged or missing.
Result loadTable(FileSystem& fs, const char* path, void* items,
                 size_t itemSize, size_t capacity, size_t& count);
Result saveTable(FileSystem& fs, const char* path, const void* items,
                 size_t itemSize, size_t count);

Settings defaultSettings();
Result loadSettings(FileSystem& fs, Settings& out);
Result saveSettings(FileSystem& fs, const Settings& in);
}  // namespace storage
}  // namespace pm
