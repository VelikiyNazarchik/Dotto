// Dotto — round desk display for Claude Code / Codex usage limits (and more widgets).
// ESP32-C3 SuperMini + GC9A01 240x240 (LovyanGFX), WiFiManager, mDNS, HTTP + USB Serial input.
// See gauge.h for the file map.
#pragma GCC optimize("O2")
#include "gauge.h"

uint32_t bootFreeHeap = 0, bootLargestBlock = 0;

void setup() {
  // USB RX buffer stays at the default 256 B: a bigger one (allocated before the frame buffer)
  // cost ~5 KB of usable heap and the web page went "busy". Lines over ~250 B may lose their tail
  // while a frame is drawn: send long serial commands in small chunks (the companion's are shorter).
  Serial.begin(115200);
  initDisplay();
  configBegin();
  netSetup();
  configApply();
  Serial.printf("Dotto v%s ready, heap %u, sprite %s\n", FW_VERSION, (unsigned)ESP.getFreeHeap(),
                spr16 ? "16bit" : "8bit");
}

void loop() {
  netLoop();
  apiLoop();
  schedulerLoop();
  delay(1);
}
