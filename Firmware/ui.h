// Screen rendering and the board adapter boundary.
#pragma once
#include "app.h"
#include "features.h"

namespace pm {

// ===== THEME (0xRRGGBB) =====
struct Palette {
  uint32_t background, surface, text, mutedText;
  uint32_t accent, warning, info, highlight;
};

// ===== BOARD ADAPTER (implemented in ui.cpp; pending hardware) =====
namespace board {
bool begin();                        // false until a verified driver exists
bool setBacklight(uint8_t percent);  // command depends on board revision
}

namespace ui {
// Everything the screens may use. Owned by app.cpp.
struct Model {
  FileSystem& fs;
  Settings& settings;
  features::Clock& clock;
  features::Navigator& nav;
  features::Library& library;
  features::Reader& reader;
  features::Uploader& uploader;
  features::Calendar& calendar;
  features::Flashcards& flashcards;
  features::Notes& notes;
};

Palette paletteFor(Theme theme);
bool begin(Model& model);
void tick(uint32_t nowMs);  // redraws on navigation or minute changes
void refresh();             // redraw after data or theme changes
}  // namespace ui
}  // namespace pm
