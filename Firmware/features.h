// Feature logic. No LVGL here; hardware calls stay inside features.cpp.
#pragma once
#include "app.h"
#include "storage.h"

namespace pm {
namespace features {

// ===== CLOCK AND DATE =====
class Clock {
 public:
  void begin(int16_t utcOffsetMin);
  void setOffset(int16_t utcOffsetMin);
  void tick(uint32_t nowMs, bool online);  // starts NTP, never waits
  bool synced() const;
  bool now(DateTime& out) const;           // false until time is known
 private:
  int16_t offsetMin_ = IST_OFFSET_MIN;
  bool ntpStarted_ = false;
  bool synced_ = false;
};

// ===== NAVIGATION =====
class Navigator {
 public:
  bool go(ScreenId screen);   // false for an invalid ID
  bool back();                // false when already at Home
  ScreenId current() const { return current_; }
  uint32_t revision() const { return revision_; }  // changes on every move
 private:
  ScreenId current_ = ScreenId::Home;
  ScreenId history_[NAV_DEPTH] = {};
  size_t depth_ = 0;
  uint32_t revision_ = 0;
};

// ===== HOME DASHBOARD =====
const char* greetingForHour(int hour);  // hour < 0 means time unknown

// ===== LIBRARY LOGIC =====
enum class SortBy : uint8_t { Name, Recent, Size };

class Library {
 public:
  Result load(FileSystem& fs);
  Result scan(FileSystem& fs);   // merges /books with saved metadata
  Result save(FileSystem& fs) const;
  size_t count() const { return count_; }
  const DocumentMeta* at(size_t i) const;
  void sort(SortBy by);
  size_t search(const char* query, size_t* out, size_t max) const;
  size_t recent(size_t* out, size_t max) const;
  Result markOpened(size_t i);
  Result setPosition(size_t i, uint32_t position);
 private:
  DocumentMeta docs_[MAX_DOCS] = {};
  size_t count_ = 0;
  uint32_t nextSeq_ = 1;
};

// ===== TXT AND EPUB READER =====
constexpr size_t PAGE_BYTES = 900;  // provisional; tune on real screen

class Reader {
 public:
  Result open(FileSystem& fs, const DocumentMeta& doc);
  void close();
  void tick();                  // does one slice of EPUB conversion
  bool ready() const;
  uint8_t progressPercent() const;
  const char* page() const { return page_; }
  uint32_t position() const { return offset_; }
  Result nextPage(FileSystem& fs);
  Result previousPage(FileSystem& fs);
 private:
  Result loadPage(FileSystem& fs);
  char textPath_[PATH_LEN] = {};  // the .txt, or the EPUB text cache
  char page_[PAGE_BYTES + 1] = {};
  uint32_t offset_ = 0, nextOffset_ = 0, length_ = 0;
  bool ready_ = false;
};

// ===== WIFI UPLOAD =====
enum class UploadState : uint8_t { Off, Connecting, Listening, Receiving, Failed };

class Uploader {
 public:
  Result start(const Settings& settings, FileSystem& fs, uint32_t nowMs);
  void stop();
  void tick(uint32_t nowMs);
  UploadState state() const { return state_; }
  const char* pin() const { return pin_; }      // new random PIN per session
  const char* address() const { return address_; }
  uint32_t bytesReceived() const { return received_; }
  Result lastError() const { return error_; }
 private:
  UploadState state_ = UploadState::Off;
  Result error_ = Result::Ok;
  char pin_[7] = {};
  char address_[40] = {};
  uint32_t received_ = 0, lastActivityMs_ = 0;
};

// ===== CALENDAR =====
enum class EventKind : uint8_t { General, Exam, Assignment, Class };
bool validDate(const Date& d);
int daysInMonth(int year, int month);
int weekday(const Date& d);  // 0 = Sunday

class Calendar {
 public:
  Result load(FileSystem& fs);
  Result save(FileSystem& fs) const;
  Result add(const Event& e);      // assigns the id
  Result update(const Event& e);
  Result remove(uint32_t id);
  size_t onDay(const Date& d, const Event** out, size_t max) const;
  size_t upcoming(const Date& from, const Event** out, size_t max) const;
 private:
  Event events_[MAX_EVENTS] = {};
  size_t count_ = 0;
  uint32_t nextId_ = 1;
};

// ===== FLASHCARDS =====
class Flashcards {
 public:
  Result load(FileSystem& fs);
  size_t deckCount() const { return deckCount_; }
  const DeckInfo* deck(size_t i) const;
  Result createDeck(FileSystem& fs, const char* name);
  Result renameDeck(FileSystem& fs, size_t i, const char* name);
  Result deleteDeck(FileSystem& fs, size_t i);
  Result openDeck(FileSystem& fs, size_t i);
  size_t cardCount() const { return cardCount_; }
  const Card* card(size_t i) const;
  Result addCard(FileSystem& fs, const char* front, const char* back);
  Result editCard(FileSystem& fs, size_t i, const char* front, const char* back);
  Result deleteCard(FileSystem& fs, size_t i);
  Result grade(FileSystem& fs, size_t i, bool correct);
 private:
  DeckInfo decks_[MAX_DECKS] = {};
  Card cards_[MAX_CARDS] = {};
  size_t deckCount_ = 0, cardCount_ = 0;
  int openDeck_ = -1;
};

// ===== NOTES AND TASKS =====
class Notes {
 public:
  Result load(FileSystem& fs);
  size_t noteCount() const { return noteCount_; }
  const NoteInfo* note(size_t i) const;
  Result readBody(FileSystem& fs, size_t i, char* out, size_t outSize);
  Result create(FileSystem& fs, const char* title, const char* body);
  Result edit(FileSystem& fs, size_t i, const char* title, const char* body);
  Result remove(FileSystem& fs, size_t i);
  size_t taskCount() const { return taskCount_; }
  const Task* task(size_t i) const;
  Result addTask(FileSystem& fs, const char* text);
  Result editTask(FileSystem& fs, size_t i, const char* text);
  Result toggleTask(FileSystem& fs, size_t i);
  Result removeTask(FileSystem& fs, size_t i);
 private:
  NoteInfo notes_[MAX_NOTES] = {};
  Task tasks_[MAX_TASKS] = {};
  size_t noteCount_ = 0, taskCount_ = 0;
};

// ===== SETTINGS =====
bool validSettings(const Settings& s);
Result applySettings(FileSystem& fs, Settings& current, const Settings& wanted);

}  // namespace features
}  // namespace pm
