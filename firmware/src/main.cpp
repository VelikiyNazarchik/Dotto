// Claude Gauge — round desk display for Claude Code / Codex usage limits (and more widgets).
// ESP32-C3 SuperMini + GC9A01 240x240 (LovyanGFX), WiFiManager, mDNS, HTTP + USB Serial input.
// See gauge.h for the file map.
#pragma GCC optimize("O2")
#include "gauge.h"

uint32_t bootFreeHeap = 0, bootLargestBlock = 0;

void setup() {
  Serial.begin(115200);
  initDisplay();
  configBegin();
  netSetup();
  configApply();
  Serial.printf("Claude Gauge v%s ready, heap %u, sprite %s\n", FW_VERSION, (unsigned)ESP.getFreeHeap(),
                spr16 ? "16bit" : "8bit");
}

void loop() {
  netLoop();
  apiLoop();
  schedulerLoop();
  delay(1);
}
