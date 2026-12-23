// PageMate screens (LVGL 8.3) and the pending board adapter.
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ARDUINO
#include <WiFi.h>
#endif
#if __has_include(<lvgl.h>)
#include <lvgl.h>
#define PM_HAS_LVGL 1
#endif

namespace pm {

// ===== BOARD ADAPTER (PENDING) =====
// The display and touch drivers depend on the exact board revision.
// begin() must initialise the panel, call lv_init() and register the LVGL
// display and touch drivers, then return true.
namespace board {
bool begin() { return false; }
bool setBacklight(uint8_t) { return false; }
}  // namespace board

namespace ui {

// ===== THEME =====
Palette paletteFor(Theme theme) {
  if (theme == Theme::Dark) {
    return {0x1C1E20, 0x282B2E, 0xE2DFD7, 0x9A9C9E,
            0x7BA08A, 0xC06C52, 0x4A6B82, 0xE5C97B};
  }
  return {0xF6F4EE, 0xEAE6DC, 0x26282A, 0x6E7378,
          0x5B7A67, 0xC06C52, 0x4A6B82, 0xE5C97B};
}

#ifndef PM_HAS_LVGL
bool begin(Model&) { return false; }
void tick(uint32_t) {}
void refresh() {}
#else

namespace {

using features::EventKind;
using features::SortBy;
using features::UploadState;

// ===== STATE =====
enum Action {
  BACK, GO, OPEN_DOC, PAGE_PREV, PAGE_NEXT, LIST_PREV, LIST_NEXT,
  LIB_SEARCH, LIB_SORT, LIB_SCAN, UP_START, UP_STOP,
  CAL_MONTH, CAL_DAY, CAL_VIEW, EV_ADD, EV_EDIT,
  DECK_ADD, DECK_OPEN, DECK_RENAME, DECK_DELETE, CARD_ADD, CARD_EDIT,
  REVIEW, FLIP, GRADE, DECK_CLOSE,
  NOTE_TAB, NOTE_ADD, NOTE_EDIT, TASK_ADD, TASK_TOGGLE, TASK_EDIT,
  SET_THEME, SET_ZONE, SET_BRIGHT, SET_WIFI,
  FORM_SAVE, FORM_CANCEL, FORM_DELETE
};

enum class Form { None, Search, Event, Deck, DeckName, Card, Note, Task, Wifi };

Model* m = nullptr;
Palette pal;
bool dirty = true;
bool started = false;
uint32_t lastTickMs = 0, seenRevision = 0, seenBytes = 0;
int seenMinute = -1, seenPercent = -1;
bool seenReady = false;
UploadState seenUpload = UploadState::Off;
lv_obj_t* clockLabel = nullptr;

char message[96] = "";
char openName[NAME_LEN] = "";
char query[NAME_LEN] = "";
SortBy sortBy = SortBy::Name;
int listPage = 0;
Date shown{2026, 1, 1}, picked{2026, 1, 1};
bool calendarSet = false, showUpcoming = false;
int openDeck = -1;
int reviewCard = -1;
bool flipped = false;
bool showTasks = false;

Form form = Form::None;
int formIndex = -1;  // item being edited, -1 = new
uint32_t formEventId = 0;
bool confirmDelete = false;
lv_obj_t* fields[2] = {};
lv_obj_t* kindList = nullptr;
lv_obj_t* keyboard = nullptr;
char noteBody[NOTE_LEN];
Form pending = Form::None;  // opened by tick(), outside the event callback
int pendingIndex = -1;

void requestForm(Form kind, int index) {
  pending = kind;
  pendingIndex = index;
  dirty = false;
}

// ===== SMALL HELPERS =====
const char* resultText(Result r) {
  switch (r) {
    case Result::Ok: return "";
    case Result::NotFound: return "Not found.";
    case Result::NoCard: return "No SD card: not saved.";
    case Result::Full: return "Full: no more space.";
    case Result::IoError: return "Card read/write error.";
    case Result::Corrupt: return "Saved data is damaged.";
    case Result::Invalid: return "Check what you entered.";
    case Result::Unsupported: return "Not supported.";
    case Result::Busy: return "Please wait.";
  }
  return "Error.";
}

void report(Result r) {
  snprintf(message, sizeof(message), "%s", resultText(r));
}

// The default LVGL fonts have no curly quotes or Indian scripts.
void clean(char* out, size_t size, const char* in) {
  size_t n = 0;
  const uint8_t* p = reinterpret_cast<const uint8_t*>(in);
  while (*p && n + 4 < size) {
    if (*p < 128) {
      if (*p != '\r') out[n++] = *p;
      ++p;
      continue;
    }
    uint32_t c = 0;
    int extra = *p >= 0xF0 ? 3 : *p >= 0xE0 ? 2 : *p >= 0xC0 ? 1 : 0;
    c = *p++ & (0x3F >> extra);
    for (int i = 0; i < extra && (*p & 0xC0) == 0x80; ++i) {
      c = (c << 6) | (*p++ & 0x3F);
    }
    const char* s = "?";
    if (c == 0x2018 || c == 0x2019) s = "'";
    else if (c == 0x201C || c == 0x201D) s = "\"";
    else if (c == 0x2013 || c == 0x2014) s = "-";
    else if (c == 0x2026) s = "...";
    else if (c == 0x00A0) s = " ";
    else if (c == 0xFEFF) s = "";
    while (*s) out[n++] = *s++;
  }
  out[n] = '\0';
}

lv_color_t colour(uint32_t hex) { return lv_color_hex(hex); }

const lv_font_t* bigFont() {
#if LV_FONT_MONTSERRAT_28
  return &lv_font_montserrat_28;
#else
  return LV_FONT_DEFAULT;
#endif
}

const lv_font_t* readingFont() {
#if LV_FONT_MONTSERRAT_20
  return &lv_font_montserrat_20;
#else
  return LV_FONT_DEFAULT;
#endif
}

lv_obj_t* label(lv_obj_t* parent, const char* text, int x, int y, int w = 0) {
  lv_obj_t* l = lv_label_create(parent);
  lv_label_set_text(l, text);
  lv_obj_set_pos(l, x, y);
  if (w) {
    lv_obj_set_width(l, w);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
  }
  return l;
}

void onClick(lv_event_t* e);

lv_obj_t* button(lv_obj_t* parent, const char* text, int x, int y, int w, int h,
                 Action action, int arg = 0, uint32_t fill = 0) {
  lv_obj_t* b = lv_btn_create(parent);
  lv_obj_set_pos(b, x, y);
  lv_obj_set_size(b, w, h);
  lv_obj_set_style_bg_color(b, colour(fill ? fill : pal.surface), 0);
  lv_obj_set_style_text_color(b, colour(fill ? 0xFFFFFF : pal.text), 0);
  lv_obj_set_style_shadow_width(b, 0, 0);
  lv_obj_set_style_pad_all(b, 4, 0);
  // Arguments may be negative (month and timezone steps).
  intptr_t data = static_cast<intptr_t>(arg) * 256 + action;
  lv_obj_add_event_cb(b, onClick, LV_EVENT_CLICKED,
                      reinterpret_cast<void*>(data));
  lv_obj_t* l = lv_label_create(b);
  lv_label_set_text(l, text);
  lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
  lv_obj_set_width(l, w - 12);
  lv_obj_set_height(l, lv_font_get_line_height(LV_FONT_DEFAULT));
  lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_center(l);
  return b;
}

// Six rows per page keeps LVGL memory use small.
constexpr int ROWS = 6;

template <typename F>
void pagedList(lv_obj_t* root, int count, int y, const char* empty, F row) {
  if (count == 0) label(root, empty, 24, y + 10, 740);
  int pages = count ? (count + ROWS - 1) / ROWS : 1;
  if (listPage >= pages) listPage = pages - 1;
  for (int i = 0; i < ROWS && listPage * ROWS + i < count; ++i) {
    row(listPage * ROWS + i, y + i * 48);
  }
  if (pages > 1) {
    char t[24];
    snprintf(t, sizeof(t), "%d / %d", listPage + 1, pages);
    button(root, LV_SYMBOL_LEFT, 260, 376, 80, 40, LIST_PREV);
    label(root, t, 376, 386);
    button(root, LV_SYMBOL_RIGHT, 460, 376, 80, 40, LIST_NEXT);
  }
}

bool today(DateTime& out) { return m->clock.now(out); }

int findDoc(const char* name) {
  for (size_t i = 0; i < m->library.count(); ++i) {
    if (strcmp(m->library.at(i)->name, name) == 0) return i;
  }
  return -1;
}

void savePosition() {
  if (!openName[0] || !m->reader.ready()) return;
  int i = findDoc(openName);
  if (i < 0) return;
  m->library.setPosition(i, m->reader.position());
  report(m->library.save(m->fs));
}

const char* kindName(uint8_t kind) {
  static const char* const NAMES[] = {"Event", "Exam", "Assignment", "Class"};
  return kind < 4 ? NAMES[kind] : "Event";
}

void eventLine(char* out, size_t size, const Event& e, bool withDate) {
  char when[24] = "", date[16] = "";
  if (e.minuteOfDay >= 0) {
    snprintf(when, sizeof(when), "%02d:%02d ", e.minuteOfDay / 60,
             e.minuteOfDay % 60);
  }
  if (withDate) {
    snprintf(date, sizeof(date), "%02u/%02u ", e.date.day, e.date.month);
  }
  char title[TITLE_LEN];
  clean(title, sizeof(title), e.title);
  snprintf(out, size, "%s%s%s: %s", date, when, kindName(e.kind), title);
}

// ===== HOME =====
void drawHome(lv_obj_t* root) {
  DateTime now{};
  bool known = today(now);
  lv_obj_t* hello = label(
      root, features::greetingForHour(known ? now.hour : -1), 24, 8);
  lv_obj_set_style_text_font(hello, bigFont(), 0);
  char t[64] = "Time not set: connect Wi-Fi in Settings.";
  if (known) {
    static const char* const DAYS[] = {"Sunday", "Monday", "Tuesday",
                                       "Wednesday", "Thursday", "Friday",
                                       "Saturday"};
    snprintf(t, sizeof(t), "%s, %02u/%02u/%u", DAYS[features::weekday(now.date)],
             now.date.day, now.date.month, now.date.year);
  }
  label(root, t, 24, 48);

  const struct { const char* text; ScreenId screen; } TILES[] = {
      {"Library", ScreenId::Library},   {"Calendar", ScreenId::Calendar},
      {"Flashcards", ScreenId::Flashcards}, {"Notes", ScreenId::Notes},
      {"Settings", ScreenId::Settings}};
  for (int i = 0; i < 5; ++i) {
    button(root, TILES[i].text, 24 + i * 152, 80, 144, 72, GO,
           static_cast<int>(TILES[i].screen), i == 0 ? pal.accent : 0);
  }

  label(root, "Recently opened", 24, 172);
  size_t recent[MAX_RECENT];
  size_t n = m->library.recent(recent, MAX_RECENT);
  if (!n) label(root, "Nothing opened yet.", 24, 204, 370);
  for (size_t i = 0; i < n; ++i) {
    char name[NAME_LEN];
    clean(name, sizeof(name), m->library.at(recent[i])->name);
    button(root, name, 24, 200 + i * 44, 370, 38, OPEN_DOC, recent[i]);
  }

  label(root, "Coming up", 420, 172);
  const Event* events[5];
  size_t found = known ? m->calendar.upcoming(now.date, events, 5) : 0;
  if (!found) label(root, known ? "No upcoming events." : "-", 420, 204);
  for (size_t i = 0; i < found; ++i) {
    char line[128];
    eventLine(line, sizeof(line), *events[i], true);
    lv_obj_t* l = label(root, line, 420, 204 + i * 36, 356);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_height(l, 20);
    if (events[i]->kind == static_cast<uint8_t>(EventKind::Exam) ||
        events[i]->kind == static_cast<uint8_t>(EventKind::Assignment)) {
      lv_obj_set_style_text_color(l, colour(pal.warning), 0);
    }
  }
}

// ===== LIBRARY AND READER =====
void drawLibrary(lv_obj_t* root) {
  static const char* const SORTS[] = {"Sort: Name", "Sort: Recent",
                                      "Sort: Size"};
  char search[NAME_LEN + 12] = "Search";
  if (query[0]) snprintf(search, sizeof(search), "Search: %s", query);
  button(root, search, 24, 4, 200, 40, LIB_SEARCH);
  button(root, SORTS[static_cast<int>(sortBy)], 236, 4, 160, 40, LIB_SORT);
  button(root, "Rescan card", 408, 4, 160, 40, LIB_SCAN);
  button(root, "Wi-Fi upload", 580, 4, 196, 40, GO,
         static_cast<int>(ScreenId::Upload), pal.info);

  static size_t found[MAX_DOCS];
  int n = m->library.search(query, found, MAX_DOCS);
  const char* empty = !m->fs.mounted() ? "No SD card."
                      : query[0] ? "No matches."
                                 : "No .txt or .epub files in /books.";
  pagedList(root, n, 56, empty, [&](int i, int y) {
    char name[NAME_LEN];
    clean(name, sizeof(name), m->library.at(found[i])->name);
    button(root, name, 24, y, 752, 42, OPEN_DOC, found[i]);
  });
}

void drawReader(lv_obj_t* root) {
  if (!m->reader.ready()) {
    char t[64];
    if (m->reader.page()[0]) {
      label(root, m->reader.page(), 24, 40, 740);
    } else {
      snprintf(t, sizeof(t), "Preparing book... %u%%",
               m->reader.progressPercent());
      label(root, openName[0] ? t : "No book open.", 24, 40);
    }
    return;
  }
  lv_obj_t* box = lv_obj_create(root);
  lv_obj_set_pos(box, 12, 0);
  lv_obj_set_size(box, 776, 368);
  lv_obj_set_style_bg_color(box, colour(pal.background), 0);
  lv_obj_set_style_border_width(box, 0, 0);
  lv_obj_set_style_pad_all(box, 12, 0);
  lv_obj_set_style_text_color(box, colour(pal.text), 0);
  static char text[features::PAGE_BYTES * 3 + 8];
  clean(text, sizeof(text), m->reader.page());
  lv_obj_t* l = label(box, text, 0, 0, 736);
  lv_obj_set_style_text_font(l, readingFont(), 0);
  lv_obj_set_style_text_line_space(l, 4, 0);

  char t[16];
  snprintf(t, sizeof(t), "%u%%", m->reader.progressPercent());
  button(root, LV_SYMBOL_LEFT " Previous", 24, 374, 200, 44, PAGE_PREV);
  label(root, t, 382, 388);
  button(root, "Next " LV_SYMBOL_RIGHT, 576, 374, 200, 44, PAGE_NEXT, 0,
         pal.accent);
}

void drawUpload(lv_obj_t* root) {
  UploadState s = m->uploader.state();
  char t[200];
  if (s == UploadState::Off) {
    snprintf(t, sizeof(t),
             "Send books from a phone or laptop on the same Wi-Fi.\n"
             "The connection is not encrypted: use only a network you trust.");
  } else if (s == UploadState::Connecting) {
    snprintf(t, sizeof(t), "Connecting to Wi-Fi...");
  } else if (s == UploadState::Failed) {
    Result e = m->uploader.lastError();
    snprintf(t, sizeof(t), "%s",
             e == Result::NotFound ? "Could not join Wi-Fi."
             : e == Result::Invalid ? "Stopped: too many wrong PINs."
             : e == Result::IoError ? "Wi-Fi connection lost."
                                    : resultText(e));
  } else {
    snprintf(t, sizeof(t),
             "Open %s\nPIN: %s\nReceived: %lu KB\n"
             "The screen may pause while a file arrives.",
             m->uploader.address(), m->uploader.pin(),
             static_cast<unsigned long>(m->uploader.bytesReceived() / 1024));
  }
  label(root, t, 24, 24, 740);
  bool idle = s == UploadState::Off || s == UploadState::Failed;
  button(root, idle ? "Start upload" : "Stop", 24, 220, 220, 56,
         idle ? UP_START : UP_STOP, 0, idle ? pal.accent : pal.warning);
}

// ===== CALENDAR =====
void drawCalendar(lv_obj_t* root) {
  if (!calendarSet) {
    DateTime now{};
    if (today(now)) {
      shown = picked = now.date;
      calendarSet = true;
    }
  }
  DateTime now{};
  bool known = today(now);
  static const char* const MONTHS[] = {
      "January", "February", "March",     "April",   "May",      "June",
      "July",    "August",   "September", "October", "November", "December"};
  char t[32];
  snprintf(t, sizeof(t), "%s %u", MONTHS[shown.month - 1], shown.year);
  button(root, LV_SYMBOL_LEFT, 12, 4, 60, 36, CAL_MONTH, -1);
  label(root, t, 150, 14);
  button(root, LV_SYMBOL_RIGHT, 340, 4, 60, 36, CAL_MONTH, 1);
  for (int i = 0; i < 7; ++i) {
    static const char* const D[] = {"Su", "Mo", "Tu", "We", "Th", "Fr", "Sa"};
    label(root, D[i], 28 + i * 56, 50);
  }
  Date d{shown.year, shown.month, 1};
  int first = features::weekday(d);
  int days = features::daysInMonth(shown.year, shown.month);
  for (int day = 1; day <= days; ++day) {
    d.day = day;
    int cell = first + day - 1;
    const Event* one[1];
    bool has = m->calendar.onDay(d, one, 1) > 0;
    bool isToday = known && now.date.year == d.year &&
                   now.date.month == d.month && now.date.day == day;
    bool isPicked = picked.year == d.year && picked.month == d.month &&
                    picked.day == day;
    snprintf(t, sizeof(t), "%d%s", day, has ? "*" : "");
    button(root, t, 12 + (cell % 7) * 56, 74 + (cell / 7) * 56, 52, 52, CAL_DAY,
           day, isPicked ? pal.accent : isToday ? pal.info : 0);
  }

  if (showUpcoming) snprintf(t, sizeof(t), "Upcoming");
  else snprintf(t, sizeof(t), "%02u/%02u/%u", picked.day, picked.month,
                picked.year);
  label(root, t, 420, 14);
  button(root, showUpcoming ? "Show day" : "Upcoming", 640, 4, 136, 36,
         CAL_VIEW);
  const Event* events[MAX_EVENTS];
  int n = showUpcoming
              ? m->calendar.upcoming(known ? now.date : picked, events,
                                     MAX_EVENTS)
              : m->calendar.onDay(picked, events, MAX_EVENTS);
  int pages = n ? (n + 5) / 6 : 1;
  if (listPage >= pages) listPage = pages - 1;
  if (!n) label(root, "No events.", 420, 60);
  for (int i = listPage * 6; i < n && i < listPage * 6 + 6; ++i) {
    char line[128];
    eventLine(line, sizeof(line), *events[i], showUpcoming);
    button(root, line, 420, 52 + (i % 6) * 48, 356, 42, EV_EDIT, events[i]->id);
  }
  if (pages > 1) {
    button(root, LV_SYMBOL_LEFT, 420, 374, 60, 40, LIST_PREV);
    button(root, LV_SYMBOL_RIGHT, 490, 374, 60, 40, LIST_NEXT);
  }
  button(root, LV_SYMBOL_PLUS " Add event", 576, 374, 200, 44, EV_ADD, 0,
         pal.accent);
}

// ===== FLASHCARDS =====
void drawFlashcards(lv_obj_t* root) {
  if (openDeck < 0) {
    button(root, LV_SYMBOL_PLUS " New deck", 576, 4, 200, 40, DECK_ADD, 0,
           pal.accent);
    pagedList(root, m->flashcards.deckCount(), 56, "No decks yet.",
              [&](int i, int y) {
                char name[TITLE_LEN];
                clean(name, sizeof(name), m->flashcards.deck(i)->name);
                button(root, name, 24, y, 752, 42, DECK_OPEN, i);
              });
    return;
  }
  if (reviewCard >= 0) {
    const Card* c = m->flashcards.card(reviewCard);
    if (c) {
      char t[CARD_LEN * 2];
      clean(t, sizeof(t), flipped ? c->back : c->front);
      label(root, flipped ? "Answer" : "Question", 24, 12);
      lv_obj_t* l = label(root, t, 24, 60, 752);
      lv_obj_set_style_text_font(l, readingFont(), 0);
      snprintf(t, sizeof(t), "Card %d of %u   Right %u of %u", reviewCard + 1,
               static_cast<unsigned>(m->flashcards.cardCount()), c->correct,
               c->seen);
      label(root, t, 24, 326);
      if (flipped) {
        button(root, "Missed it", 24, 368, 240, 48, GRADE, 0, pal.warning);
        button(root, "Got it", 536, 368, 240, 48, GRADE, 1, pal.accent);
      } else {
        button(root, "Show answer", 280, 368, 240, 48, FLIP, 0, pal.info);
      }
      button(root, "Stop", 660, 4, 116, 36, REVIEW, -1);
      return;
    }
    reviewCard = -1;
  }
  button(root, "Decks", 24, 4, 120, 40, DECK_CLOSE);
  button(root, "Review", 156, 4, 120, 40, REVIEW, 0, pal.info);
  button(root, "Rename", 288, 4, 120, 40, DECK_RENAME);
  button(root, confirmDelete ? "Confirm?" : "Delete deck", 420, 4, 140, 40,
         DECK_DELETE, 0, confirmDelete ? pal.warning : 0);
  button(root, LV_SYMBOL_PLUS " Add card", 576, 4, 200, 40, CARD_ADD, 0,
         pal.accent);
  pagedList(root, m->flashcards.cardCount(), 56, "No cards in this deck.",
            [&](int i, int y) {
              char t[CARD_LEN];
              clean(t, sizeof(t), m->flashcards.card(i)->front);
              button(root, t, 24, y, 752, 42, CARD_EDIT, i);
            });
}

// ===== NOTES AND TASKS =====
void drawNotes(lv_obj_t* root) {
  button(root, "Notes", 24, 4, 140, 40, NOTE_TAB, 0,
         showTasks ? 0 : pal.info);
  button(root, "Tasks", 176, 4, 140, 40, NOTE_TAB, 1,
         showTasks ? pal.info : 0);
  button(root, showTasks ? LV_SYMBOL_PLUS " New task"
                         : LV_SYMBOL_PLUS " New note",
         576, 4, 200, 40, showTasks ? TASK_ADD : NOTE_ADD, 0, pal.accent);
  if (!showTasks) {
    pagedList(root, m->notes.noteCount(), 56, "No notes yet.",
              [&](int i, int y) {
                char t[TITLE_LEN];
                clean(t, sizeof(t), m->notes.note(i)->title);
                button(root, t, 24, y, 752, 42, NOTE_EDIT, i);
              });
    return;
  }
  pagedList(root, m->notes.taskCount(), 56, "No tasks yet.", [&](int i, int y) {
    const Task* task = m->notes.task(i);
    char t[TITLE_LEN];
    clean(t, sizeof(t), task->text);
    button(root, task->done ? LV_SYMBOL_OK : "", 24, y, 60, 42, TASK_TOGGLE, i,
           task->done ? pal.accent : 0);
    button(root, t, 96, y, 680, 42, TASK_EDIT, i);
  });
}

// ===== SETTINGS =====
void drawSettings(lv_obj_t* root) {
  const Settings& s = m->settings;
  char t[96];
  button(root, s.theme == Theme::Dark ? "Theme: Dark" : "Theme: Light", 24, 8,
         240, 48, SET_THEME);
  int off = s.utcOffsetMin;
  snprintf(t, sizeof(t), "Timezone: UTC%c%02d:%02d", off < 0 ? '-' : '+',
           abs(off) / 60, abs(off) % 60);
  label(root, t, 24, 88);
  button(root, LV_SYMBOL_MINUS, 320, 72, 60, 48, SET_ZONE, -15);
  button(root, LV_SYMBOL_PLUS, 392, 72, 60, 48, SET_ZONE, 15);
  snprintf(t, sizeof(t), "Brightness: %u%% (needs board driver)", s.brightness);
  label(root, t, 24, 152);
  button(root, LV_SYMBOL_MINUS, 320, 136, 60, 48, SET_BRIGHT, -10);
  button(root, LV_SYMBOL_PLUS, 392, 136, 60, 48, SET_BRIGHT, 10);

  bool online = false;
#ifdef ARDUINO
  online = WiFi.status() == WL_CONNECTED;
#endif
  char ssid[40];
  clean(ssid, sizeof(ssid), s.wifiSsid[0] ? s.wifiSsid : "not set");
  snprintf(t, sizeof(t), "Wi-Fi: %s (%s)", ssid,
           online ? "connected" : "offline");
  label(root, t, 24, 216);
  button(root, "Edit Wi-Fi", 24, 244, 200, 48, SET_WIFI);
  if (m->fs.mounted()) {
    snprintf(t, sizeof(t), "SD card: %lu MB free",
             static_cast<unsigned long>(m->fs.freeBytes() / (1024 * 1024)));
  } else {
    snprintf(t, sizeof(t), "SD card: not found");
  }
  label(root, t, 24, 316);
  label(root, "The Wi-Fi password is stored unencrypted on the card.", 24, 348);
}

// ===== FORMS =====
void onFocus(lv_event_t* e) {
  lv_keyboard_set_textarea(keyboard, lv_event_get_target(e));
}

lv_obj_t* field(lv_obj_t* root, const char* hint, const char* value, int x,
                int y, int w, int h, size_t maxLength) {
  lv_obj_t* a = lv_textarea_create(root);
  lv_obj_set_pos(a, x, y);
  lv_obj_set_size(a, w, h);
  if (h <= 44) lv_textarea_set_one_line(a, true);
  lv_textarea_set_max_length(a, maxLength);
  lv_textarea_set_placeholder_text(a, hint);
  lv_textarea_set_text(a, value);
  lv_obj_add_event_cb(a, onFocus, LV_EVENT_CLICKED, nullptr);
  return a;
}

// Forms are built once, when opened, so typing is never lost to a redraw.
void openForm(Form kind, int index) {
  form = kind;
  formIndex = index;
  confirmDelete = false;
  message[0] = '\0';

  lv_obj_t* root = lv_scr_act();
  lv_obj_clean(root);
  clockLabel = nullptr;
  fields[0] = fields[1] = nullptr;
  kindList = nullptr;

  button(root, "Cancel", 12, 6, 120, 40, FORM_CANCEL);
  bool removable = index >= 0 && (kind == Form::Event || kind == Form::Card ||
                                  kind == Form::Note || kind == Form::Task);
  if (removable) {
    button(root, "Delete", 540, 6, 120, 40, FORM_DELETE, 0, pal.warning);
  }
  button(root, kind == Form::Search ? "Search" : "Save", 668, 6, 120, 40,
         FORM_SAVE, 0, pal.accent);
  keyboard = lv_keyboard_create(root);
  lv_obj_set_size(keyboard, SCREEN_W, 260);

  char t[96];
  switch (kind) {
    case Form::Search:
      fields[0] = field(root, "File name", query, 12, 60, 776, 44,
                        NAME_LEN - 1);
      break;
    case Form::Deck:
    case Form::DeckName: {
      const DeckInfo* d = index >= 0 ? m->flashcards.deck(index) : nullptr;
      fields[0] = field(root, "Deck name", d ? d->name : "", 12, 60, 776, 44,
                        TITLE_LEN - 1);
      break;
    }
    case Form::Card: {
      const Card* c = index >= 0 ? m->flashcards.card(index) : nullptr;
      fields[0] = field(root, "Front", c ? c->front : "", 12, 54, 384, 154,
                        CARD_LEN - 1);
      fields[1] = field(root, "Back", c ? c->back : "", 404, 54, 384, 154,
                        CARD_LEN - 1);
      break;
    }
    case Form::Task: {
      const Task* task = index >= 0 ? m->notes.task(index) : nullptr;
      fields[0] = field(root, "Task", task ? task->text : "", 12, 60, 776, 44,
                        TITLE_LEN - 1);
      break;
    }
    case Form::Note: {
      const NoteInfo* n = index >= 0 ? m->notes.note(index) : nullptr;
      noteBody[0] = '\0';
      if (n) {
        Result r = m->notes.readBody(m->fs, index, noteBody, sizeof(noteBody));
        if (r != Result::Ok) {  // do not let Save wipe an unread note
          form = Form::None;
          report(r);
          dirty = true;
          return;
        }
      }
      fields[0] = field(root, "Title", n ? n->title : "", 144, 6, 384, 40,
                        TITLE_LEN - 1);
      fields[1] = field(root, "Note", noteBody, 12, 54, 776, 160, NOTE_LEN - 1);
      break;
    }
    case Form::Event: {
      // index is the event id here, or -1 for a new event.
      const Event* all[MAX_EVENTS];
      size_t n = m->calendar.upcoming(Date{2000, 1, 1}, all, MAX_EVENTS);
      const Event* e = nullptr;
      for (size_t i = 0; i < n; ++i) {
        if (index >= 0 && all[i]->id == static_cast<uint32_t>(index)) e = all[i];
      }
      formEventId = e ? e->id : 0;
      if (e) picked = e->date;
      snprintf(t, sizeof(t), "Date: %02u/%02u/%u", picked.day, picked.month,
               picked.year);
      label(root, t, 150, 18);
      fields[0] = field(root, "Title", e ? e->title : "", 12, 60, 776, 44,
                        TITLE_LEN - 1);
      t[0] = '\0';
      if (e && e->minuteOfDay >= 0) {
        snprintf(t, sizeof(t), "%02d:%02d", e->minuteOfDay / 60,
                 e->minuteOfDay % 60);
      }
      fields[1] = field(root, "HH:MM (blank = all day)", t, 12, 116, 380, 44, 5);
      kindList = lv_dropdown_create(root);
      lv_obj_set_pos(kindList, 408, 116);
      lv_obj_set_width(kindList, 380);
      lv_dropdown_set_options(kindList, "Event\nExam\nAssignment\nClass");
      lv_dropdown_set_selected(kindList, e ? e->kind : 0);
      break;
    }
    case Form::Wifi:
      fields[0] = field(root, "Network name", m->settings.wifiSsid, 12, 60, 776,
                        44, 32);
      fields[1] = field(root, "Password", m->settings.wifiPass, 12, 116, 776,
                        44, 64);
      lv_textarea_set_password_mode(fields[1], true);
      break;
    case Form::None:
      break;
  }
  if (fields[0]) lv_keyboard_set_textarea(keyboard, fields[0]);
}

bool parseTime(const char* s, int16_t& out) {
  int h, min;
  char extra;
  if (!s[0]) {
    out = -1;
    return true;
  }
  if (sscanf(s, "%d:%d%c", &h, &min, &extra) != 2 || h < 0 || h > 23 ||
      min < 0 || min > 59) {
    return false;
  }
  out = h * 60 + min;
  return true;
}

Result saveForm() {
  const char* a = fields[0] ? lv_textarea_get_text(fields[0]) : "";
  const char* b = fields[1] ? lv_textarea_get_text(fields[1]) : "";
  switch (form) {
    case Form::Search:
      snprintf(query, sizeof(query), "%s", a);
      listPage = 0;
      return Result::Ok;
    case Form::Deck: return m->flashcards.createDeck(m->fs, a);
    case Form::DeckName: return m->flashcards.renameDeck(m->fs, formIndex, a);
    case Form::Card:
      return formIndex < 0 ? m->flashcards.addCard(m->fs, a, b)
                           : m->flashcards.editCard(m->fs, formIndex, a, b);
    case Form::Task:
      return formIndex < 0 ? m->notes.addTask(m->fs, a)
                           : m->notes.editTask(m->fs, formIndex, a);
    case Form::Note:
      return formIndex < 0 ? m->notes.create(m->fs, a, b)
                           : m->notes.edit(m->fs, formIndex, a, b);
    case Form::Event: {
      Event e{};
      e.id = formEventId;
      e.date = picked;
      e.kind = lv_dropdown_get_selected(kindList);
      if (!parseTime(b, e.minuteOfDay) || strlen(a) >= TITLE_LEN) {
        return Result::Invalid;
      }
      memcpy(e.title, a, strlen(a) + 1);
      if (!m->fs.mounted()) return Result::NoCard;
      Result r = formEventId ? m->calendar.update(e) : m->calendar.add(e);
      return r == Result::Ok ? m->calendar.save(m->fs) : r;
    }
    case Form::Wifi: {
      Settings s = m->settings;
      snprintf(s.wifiSsid, sizeof(s.wifiSsid), "%s", a);
      snprintf(s.wifiPass, sizeof(s.wifiPass), "%s", b);
      return features::applySettings(m->fs, m->settings, s);
    }
    case Form::None: break;
  }
  return Result::Ok;
}

Result deleteFromForm() {
  switch (form) {
    case Form::Card: return m->flashcards.deleteCard(m->fs, formIndex);
    case Form::Note: return m->notes.remove(m->fs, formIndex);
    case Form::Task: return m->notes.removeTask(m->fs, formIndex);
    case Form::Event: {
      if (!m->fs.mounted()) return Result::NoCard;
      Result r = m->calendar.remove(formEventId);
      return r == Result::Ok ? m->calendar.save(m->fs) : r;
    }
    default: return Result::Invalid;
  }
}

// ===== ACTIONS =====
void openDocument(int i) {
  const DocumentMeta* d = m->library.at(i);
  if (!d) return;
  DocumentMeta copy = *d;
  snprintf(openName, sizeof(openName), "%s", copy.name);
  m->library.markOpened(i);
  report(m->library.save(m->fs));
  Result r = m->reader.open(m->fs, copy);
  if (r != Result::Ok) report(r);
  m->nav.go(ScreenId::Reader);
}

void changeSettings(const Settings& s) {
  report(features::applySettings(m->fs, m->settings, s));
  m->clock.setOffset(m->settings.utcOffsetMin);
  board::setBacklight(m->settings.brightness);
}

void onClick(lv_event_t* e) {
  intptr_t data = reinterpret_cast<intptr_t>(lv_event_get_user_data(e));
  int action = static_cast<int>(((data % 256) + 256) % 256);
  int arg = static_cast<int>((data - action) / 256);

  // A second tap on the same button confirms; any other tap cancels.
  bool confirmed = confirmDelete;
  if (action != DECK_DELETE && action != FORM_DELETE) confirmDelete = false;
  message[0] = '\0';
  dirty = true;

  switch (action) {
    case BACK: m->nav.back(); break;
    case GO: m->nav.go(static_cast<ScreenId>(arg)); break;
    case OPEN_DOC: openDocument(arg); break;
    case PAGE_PREV:
    case PAGE_NEXT: {
      Result r = action == PAGE_NEXT ? m->reader.nextPage(m->fs)
                                     : m->reader.previousPage(m->fs);
      if (r == Result::Ok) savePosition();
      else if (r != Result::NotFound) report(r);
      break;
    }
    case LIST_PREV: if (listPage > 0) --listPage; break;
    case LIST_NEXT: ++listPage; break;
    case LIB_SEARCH: requestForm(Form::Search, -1); break;
    case LIB_SORT:
      sortBy = static_cast<SortBy>((static_cast<int>(sortBy) + 1) % 3);
      m->library.sort(sortBy);
      listPage = 0;
      break;
    case LIB_SCAN: {
      Result r = m->library.scan(m->fs);
      if (r == Result::Ok) r = m->library.save(m->fs);
      report(r);
      m->library.sort(sortBy);
      break;
    }
    case UP_START: report(m->uploader.start(m->settings, m->fs, lastTickMs)); break;
    case UP_STOP: m->uploader.stop(); break;
    case CAL_MONTH: {
      int month = shown.month + arg, year = shown.year;
      if (month < 1) { month = 12; --year; }
      if (month > 12) { month = 1; ++year; }
      if (year >= 2000 && year <= 2099) {
        shown = {static_cast<uint16_t>(year), static_cast<uint8_t>(month), 1};
      }
      calendarSet = true;
      break;
    }
    case CAL_DAY:
      picked = {shown.year, shown.month, static_cast<uint8_t>(arg)};
      calendarSet = true;
      showUpcoming = false;
      listPage = 0;
      break;
    case CAL_VIEW: showUpcoming = !showUpcoming; listPage = 0; break;
    case EV_ADD: requestForm(Form::Event, -1); break;
    case EV_EDIT: requestForm(Form::Event, arg); break;
    case DECK_ADD: requestForm(Form::Deck, -1); break;
    case DECK_OPEN: {
      Result r = m->flashcards.openDeck(m->fs, arg);
      if (r == Result::Ok) openDeck = arg;
      report(r);
      listPage = 0;
      break;
    }
    case DECK_CLOSE: openDeck = -1; listPage = 0; break;
    case DECK_RENAME: requestForm(Form::DeckName, openDeck); break;
    case DECK_DELETE:
      if (!confirmed) {
        confirmDelete = true;
      } else {
        confirmDelete = false;
        Result r = m->flashcards.deleteDeck(m->fs, openDeck);
        if (r == Result::Ok) openDeck = -1;
        report(r);
      }
      break;
    case CARD_ADD: requestForm(Form::Card, -1); break;
    case CARD_EDIT: requestForm(Form::Card, arg); break;
    case REVIEW:
      reviewCard = (arg >= 0 && m->flashcards.cardCount()) ? 0 : -1;
      flipped = false;
      break;
    case FLIP: flipped = true; break;
    case GRADE:
      report(m->flashcards.grade(m->fs, reviewCard, arg == 1));
      flipped = false;
      if (++reviewCard >= static_cast<int>(m->flashcards.cardCount())) {
        reviewCard = -1;
        if (!message[0]) snprintf(message, sizeof(message), "Review finished.");
      }
      break;
    case NOTE_TAB: showTasks = arg == 1; listPage = 0; break;
    case NOTE_ADD: requestForm(Form::Note, -1); break;
    case NOTE_EDIT: requestForm(Form::Note, arg); break;
    case TASK_ADD: requestForm(Form::Task, -1); break;
    case TASK_EDIT: requestForm(Form::Task, arg); break;
    case TASK_TOGGLE: report(m->notes.toggleTask(m->fs, arg)); break;
    case SET_THEME: {
      Settings s = m->settings;
      s.theme = s.theme == Theme::Light ? Theme::Dark : Theme::Light;
      changeSettings(s);
      break;
    }
    case SET_ZONE: {
      Settings s = m->settings;
      s.utcOffsetMin += arg;
      if (s.utcOffsetMin >= -720 && s.utcOffsetMin <= 840) changeSettings(s);
      break;
    }
    case SET_BRIGHT: {
      Settings s = m->settings;
      int v = s.brightness + arg;
      s.brightness = v < 10 ? 10 : v > 100 ? 100 : v;
      changeSettings(s);
      break;
    }
    case SET_WIFI: requestForm(Form::Wifi, -1); break;
    case FORM_SAVE: {
      Result r = saveForm();
      report(r);
      // Settings apply even without a card; other forms stay open on failure.
      if (r == Result::Ok || form == Form::Wifi) form = Form::None;
      else dirty = false;
      break;
    }
    case FORM_CANCEL: form = Form::None; break;
    case FORM_DELETE:
      if (!confirmed) {
        confirmDelete = true;
        lv_label_set_text(lv_obj_get_child(lv_event_get_target(e), 0),
                          "Confirm?");
        dirty = false;
      } else {
        confirmDelete = false;
        Result r = deleteFromForm();
        report(r);
        if (r == Result::Ok) form = Form::None;
        else dirty = false;
      }
      break;
  }
  if (form != Form::None && message[0]) {
    lv_obj_t* l = label(lv_scr_act(), message, 150, 40);
    lv_obj_set_style_text_color(l, colour(pal.warning), 0);
    lv_obj_move_foreground(l);
  }
}

// ===== SCREEN FRAME =====
void setClockText() {
  if (!clockLabel) return;
  DateTime now{};
  char t[8] = "--:--";
  if (today(now)) snprintf(t, sizeof(t), "%02u:%02u", now.hour, now.minute);
  lv_label_set_text(clockLabel, t);
}

void draw() {
  static const char* const TITLES[] = {"PageMate", "Library",    "Reader",
                                       "Upload",   "Calendar",   "Flashcards",
                                       "Notes",    "Settings"};
  pal = paletteFor(m->settings.theme);
  lv_obj_t* screen = lv_scr_act();
  lv_obj_clean(screen);
  lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_bg_color(screen, colour(pal.background), 0);
  lv_obj_set_style_text_color(screen, colour(pal.text), 0);

  ScreenId id = m->nav.current();
  if (id != ScreenId::Home) {
    button(screen, LV_SYMBOL_LEFT " Back", 12, 8, 110, 40, BACK);
  }
  label(screen, TITLES[static_cast<int>(id)], 140, 20);
  if (message[0]) {
    lv_obj_t* l = label(screen, message, 300, 20);
    lv_obj_set_style_text_color(l, colour(pal.warning), 0);
  }
  clockLabel = label(screen, "", 724, 20);
  setClockText();

  lv_obj_t* root = lv_obj_create(screen);
  lv_obj_remove_style_all(root);
  lv_obj_set_pos(root, 0, 56);
  lv_obj_set_size(root, SCREEN_W, SCREEN_H - 56);
  lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);

  switch (id) {
    case ScreenId::Home: drawHome(root); break;
    case ScreenId::Library: drawLibrary(root); break;
    case ScreenId::Reader: drawReader(root); break;
    case ScreenId::Upload: drawUpload(root); break;
    case ScreenId::Calendar: drawCalendar(root); break;
    case ScreenId::Flashcards: drawFlashcards(root); break;
    case ScreenId::Notes: drawNotes(root); break;
    case ScreenId::Settings: drawSettings(root); break;
    case ScreenId::Count: break;
  }
}

}  // namespace

// ===== PUBLIC INTERFACE =====
bool begin(Model& model) {
  m = &model;
  if (!board::begin()) return false;
  board::setBacklight(model.settings.brightness);
  started = true;
  dirty = true;
  return true;
}

void refresh() { dirty = true; }

void tick(uint32_t nowMs) {
  if (!started) return;
#if !LV_TICK_CUSTOM
  lv_tick_inc(nowMs - lastTickMs);
#endif
  lastTickMs = nowMs;

  if (m->nav.revision() != seenRevision) {
    seenRevision = m->nav.revision();
    ScreenId id = m->nav.current();
    if (id != ScreenId::Upload) m->uploader.stop();
    if (id != ScreenId::Reader && openName[0]) {
      m->reader.close();
      openName[0] = '\0';
    }
    listPage = 0;
    reviewCard = -1;
    openDeck = -1;
    form = Form::None;
    dirty = true;
  }

  DateTime now{};
  int minute = today(now) ? now.hour * 60 + now.minute : -1;
  if (minute != seenMinute) {
    seenMinute = minute;
    setClockText();
    if (m->nav.current() == ScreenId::Home) dirty = true;
  }
  if (m->nav.current() == ScreenId::Reader) {
    bool ready = m->reader.ready();
    int percent = ready ? -1 : m->reader.progressPercent();
    if (ready != seenReady || percent != seenPercent) dirty = true;
    seenReady = ready;
    seenPercent = percent;
  }
  if (m->uploader.state() != seenUpload ||
      m->uploader.bytesReceived() != seenBytes) {
    seenUpload = m->uploader.state();
    seenBytes = m->uploader.bytesReceived();
    if (m->nav.current() == ScreenId::Upload) dirty = true;
  }

  if (pending != Form::None) {
    Form kind = pending;
    pending = Form::None;
    openForm(kind, pendingIndex);
  }
  if (dirty && form == Form::None) {
    dirty = false;
    draw();
  }
  lv_timer_handler();
}
#endif  // PM_HAS_LVGL

}  // namespace ui
}  // namespace pm
