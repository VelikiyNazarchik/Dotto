// Claude Gauge — round desk display for Claude Code / Codex usage limits.
// ESP32-C3 SuperMini + GC9A01 240x240 (LovyanGFX), WiFiManager, mDNS, HTTP + USB Serial input.
// App state, setup() and the main loop with provider rotation and arc animation.
// Other parts: ring.cpp (arc renderer), screens.cpp (display), net.cpp (Wi-Fi/HTTP/Serial).
#pragma GCC optimize("O2")
#include "gauge.h"

Provider prov[MAX_PROVIDERS];
int provCount = 0, curProv = 0;
uint32_t lastUpdateMs = 0, lastRotateMs = 0;
bool haveData = false;
float shownPct = 0;
uint32_t bootFreeHeap = 0, bootLargestBlock = 0;

void setup() {
  Serial.begin(115200);
  initDisplay();
  netSetup();
  Serial.printf("Claude Gauge v%s ready, heap %u, sprite %s\n", FW_VERSION, ESP.getFreeHeap(),
                spr16 ? "16bit" : "8bit");
}

void loop() {
  static uint32_t lastFrame = 0, lastSlow = 0;
  uint32_t now = millis();

  netLoop();

  if (!haveData) {
    if (now - lastSlow > (portalActive ? 5000 : 1000)) {
      lastSlow = now;
      if (portalActive) drawPortal(); else drawWaiting();
    }
    delay(5);
    return;
  }

  if (provCount > 1 && now - lastRotateMs > ROTATE_MS) {
    lastRotateMs = now;
    curProv = (curProv + 1) % provCount;
  }

  // Time-based ease-in-out animation of the arc: smooth regardless of the frame rate.
  static const uint32_t ANIM_MS = 900;
  static float animFrom = 0, animTo = -1, drawnPct = -1;
  static uint32_t animStart = 0;
  static int drawnProv = -1;
  float target = prov[curProv].sessionPct < 0 ? 0 : prov[curProv].sessionPct;
  if (target != animTo) { animFrom = shownPct; animTo = target; animStart = now; }

  if (shownPct != animTo) {
    if (now - lastFrame >= 12) {
      float t = (now - animStart) / (float)ANIM_MS;
      static int animFrames = 0;
      animFrames++;
      if (t >= 1) {
        shownPct = animTo;
        Serial.printf("anim: %d frames in %lums (last render %luus, push %luus)\n", animFrames,
                      now - animStart, statRenderUs, statPushUs);
        animFrames = 0;
      } else {
        float e = t < 0.5f ? 4 * t * t * t : 1 - powf(-2 * t + 2, 3) / 2;  // easeInOutCubic
        shownPct = animFrom + (animTo - animFrom) * e;
      }
      lastFrame = now;
      if (curProv == drawnProv) setDirtyForArc(drawnPct, shownPct);  // text unchanged: push arc + number only
      drawProvider();
      partialPush = false;
      drawnProv = curProv;
      drawnPct = shownPct;
    }
  } else if (now - lastSlow > 1000 || curProv != drawnProv) {
    lastSlow = now;
    drawProvider();  // full frame once per second: countdown / stale state
    drawnProv = curProv;
    drawnPct = shownPct;
  }
  delay(1);
}
