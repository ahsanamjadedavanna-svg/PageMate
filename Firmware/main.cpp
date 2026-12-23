// PageMate entry point. All real work happens in app.cpp.
#include <Arduino.h>
#include "app.h"

void setup() {
  Serial.begin(115200);
  pm::app::begin();
}

void loop() {
  pm::app::tick(millis());
  delay(1);  // yield to the idle task
}
