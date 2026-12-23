// PageMate application: owns the objects and connects the subsystems.
#include "app.h"

#include <new>

#include "features.h"
#include "storage.h"
#include "ui.h"

#ifdef ARDUINO
#include <Arduino.h>
#include <WiFi.h>
#endif

namespace pm {
namespace app {

// ===== STATE =====
namespace {

struct State {
  FileSystem& fs = storage::sdCard();
  Settings settings = storage::defaultSettings();
  features::Clock clock;
  features::Navigator nav;
  features::Library library;
  features::Reader reader;
  features::Uploader uploader;
  features::Calendar calendar;
  features::Flashcards flashcards;
  features::Notes notes;
  ui::Model model{fs,       settings, clock,      nav,  library, reader,
                  uploader, calendar, flashcards, notes};
  bool storageReady = false;
  uint32_t received = 0;
  uint32_t wifiTriedMs = 0;
  bool wifiTried = false;
};

State* state = nullptr;

void log(const char* what, Result r) {
#ifdef ARDUINO
  if (r != Result::Ok && r != Result::NotFound) {
    Serial.printf("PageMate: %s failed (%d)\n", what, static_cast<int>(r));
  }
#else
  (void)what;
  (void)r;
#endif
}

void loadAll(State& s) {
  Result r = storage::loadSettings(s.fs, s.settings);
  log("settings", r);
  s.clock.setOffset(s.settings.utcOffsetMin);
  log("library", s.library.load(s.fs));
  r = s.library.scan(s.fs);
  log("scan", r);
  if (r == Result::Ok || r == Result::Full) log("index", s.library.save(s.fs));
  log("calendar", s.calendar.load(s.fs));
  log("flashcards", s.flashcards.load(s.fs));
  log("notes", s.notes.load(s.fs));
}

// Starts Wi-Fi (for clock sync) without waiting for it.
bool connectWifi(State& s, uint32_t nowMs) {
#ifdef ARDUINO
  if (WiFi.status() == WL_CONNECTED) return true;
  if (s.settings.wifiSsid[0] &&
      (!s.wifiTried || nowMs - s.wifiTriedMs > 60000) &&
      s.uploader.state() != features::UploadState::Connecting) {
    s.wifiTried = true;
    s.wifiTriedMs = nowMs;
    WiFi.mode(WIFI_STA);
    WiFi.begin(s.settings.wifiSsid, s.settings.wifiPass);
  }
#else
  (void)s;
  (void)nowMs;
#endif
  return false;
}

}  // namespace

// ===== LIFECYCLE =====
void begin() {
  if (state) return;
  state = new (std::nothrow) State();
  if (!state) return;
  State& s = *state;
  s.clock.begin(s.settings.utcOffsetMin);
  if (storage::begin(s.fs) == Result::Ok) {
    s.storageReady = true;
    loadAll(s);
  }
  if (!ui::begin(s.model)) {
#ifdef ARDUINO
    Serial.println("PageMate: no display driver yet (see board:: in ui.cpp)");
#endif
  }
}

void tick(uint32_t nowMs) {
  if (!state) return;
  State& s = *state;
  // A card inserted after start-up: load before the user can save over it.
  if (!s.storageReady && storage::begin(s.fs) == Result::Ok) {
    s.storageReady = true;
    loadAll(s);
    ui::refresh();
  }
  s.clock.tick(nowMs, connectWifi(s, nowMs));
  s.uploader.tick(nowMs);
  if (s.uploader.bytesReceived() > s.received) {  // a new book arrived
    if (s.library.scan(s.fs) == Result::Ok) log("index", s.library.save(s.fs));
    ui::refresh();
  }
  s.received = s.uploader.bytesReceived();
  s.reader.tick();
  ui::tick(nowMs);
}

}  // namespace app
}  // namespace pm
