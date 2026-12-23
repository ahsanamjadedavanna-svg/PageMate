// PageMate shared types and limits. No Arduino or LVGL includes here.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace pm {

// ===== LIMITS =====
constexpr int SCREEN_W = 800;
constexpr int SCREEN_H = 480;
constexpr size_t NAME_LEN = 96;     // bytes, including terminator
constexpr size_t PATH_LEN = 160;
constexpr size_t TITLE_LEN = 64;
constexpr size_t CARD_LEN = 256;
constexpr size_t NOTE_LEN = 4096;   // one note body in RAM at a time
constexpr size_t MAX_DOCS = 128;
constexpr size_t MAX_RECENT = 5;
constexpr size_t MAX_EVENTS = 128;
constexpr size_t MAX_DECKS = 16;
constexpr size_t MAX_CARDS = 100;   // per deck
constexpr size_t MAX_NOTES = 32;
constexpr size_t MAX_TASKS = 64;
constexpr size_t NAV_DEPTH = 8;
constexpr int16_t IST_OFFSET_MIN = 330;  // UTC+5:30

// ===== COMMON TYPES =====
enum class Result : uint8_t {
  Ok, NotFound, NoCard, Full, IoError, Corrupt, Invalid, Unsupported, Busy
};

enum class ScreenId : uint8_t {
  Home, Library, Reader, Upload, Calendar, Flashcards, Notes, Settings, Count
};

enum class Theme : uint8_t { Light, Dark };

struct Date {
  uint16_t year;
  uint8_t month;  // 1-12
  uint8_t day;    // 1-31
};

struct DateTime {
  Date date;
  uint8_t hour, minute, second;
};

// ===== APPLICATION =====
namespace app {
void begin();
void tick(uint32_t nowMs);  // must never block
}
}  // namespace pm
