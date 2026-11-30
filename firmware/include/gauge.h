// Shared declarations for the Claude Gauge firmware.
//   ring.cpp     colors + anti-aliased ring renderer
//   screens.cpp  display objects, fonts, text, screens, frame push
//   net.cpp      Wi-Fi, portal, HTTP, mDNS, JSON input, USB Serial commands
//   main.cpp     app state, setup(), loop() + arc animation
#pragma once
#include <Arduino.h>

#include "display_config.h"

#define FW_VERSION "1.0.0"
constexpr const char* HOSTNAME = "claude-gauge";
constexpr const char* AP_NAME = "Claude-Gauge-Setup";
constexpr int BOOT_BTN = 9;                         // SuperMini BOOT button (active low)
constexpr uint32_t STALE_MS = 10UL * 60 * 1000;     // no data for 10 min -> stale
constexpr uint32_t ROTATE_MS = 8000;                // provider switch period
constexpr int MAX_PROVIDERS = 4;

// ---------------------------------------------------------------- display
// The ring spans screen rows 2..237, so the frame buffer skips 2 always-empty rows top and
// bottom: 240x236x2 = 113 KB fits the largest free heap block (~114.6 KB on this core).
constexpr int YO = 2, SPR_H = 236;

// Palette (RGB888)
constexpr uint32_t C_BG = 0x070A0E;
constexpr uint32_t C_TRACK = 0x1A222B;
constexpr uint32_t C_TITLE = 0xC5CFD9;
constexpr uint32_t C_SUB = 0x8A96A3;
constexpr uint32_t C_DIM = 0x5F6A75;

// Ring geometry
constexpr int CX = 120, CY = 120;
constexpr float R_OUT = 117.0f, R_IN = 101.0f;
constexpr float R_MID = (R_OUT + R_IN) / 2, CAP_R = (R_OUT - R_IN) / 2;
constexpr int ARC_START = 135;  // degrees, screen coords (0 = 3 o'clock, clockwise)
constexpr int ARC_SWEEP = 270;

extern LGFX tft;
extern LGFX_Sprite spr;
extern bool spr16;       // 16-bit sprite (direct buffer access) or 8-bit fallback
extern uint16_t* fb;     // sprite frame buffer (16-bit mode)
extern lgfx::VLWfont fSmall, fLabel, fBig;

// ---------------------------------------------------------------- data
struct Provider {
  char name[16];
  char window[16];
  float sessionPct;   // <0 = unknown
  long sessionReset;  // seconds at receive time, <0 = unknown
  float weekPct;
  long weekReset;
};
extern Provider prov[MAX_PROVIDERS];
extern int provCount, curProv;
extern uint32_t lastUpdateMs, lastRotateMs;
extern bool haveData;
extern float shownPct;  // animated arc value

// perf stats (PERF serial command)
extern uint32_t bootFreeHeap, bootLargestBlock;
extern uint32_t frameStartUs, statRenderUs, statPushUs, statGaugeUs, statRingUs;

// ---------------------------------------------------------------- colors (ring.cpp)
inline uint32_t rgb(uint8_t r, uint8_t g, uint8_t b) { return (r << 16) | (g << 8) | b; }
inline uint8_t R8(uint32_t c) { return c >> 16; }
inline uint8_t G8(uint32_t c) { return (c >> 8) & 0xFF; }
inline uint8_t B8(uint32_t c) { return c & 0xFF; }
inline uint32_t col(uint32_t c) { return lgfx::color888(R8(c), G8(c), B8(c)); }  // RGB888 -> LovyanGFX
uint32_t lerpc(uint32_t a, uint32_t b, int t /*0..255*/);
uint32_t mute(uint32_t c);      // gray + dimmed version for stale data
uint32_t pctColor(float p);     // usage color: cyan -> orange -> red

// ---------------------------------------------------------------- ring (ring.cpp)
void buildRing();
void arcPoint(float deg, int& x, int& y);
void drawGauge(float pct, bool muted);

// ---------------------------------------------------------------- screens (screens.cpp)
void initDisplay();
void drawStatus(const char* title, const char* l1, const char* l2 = nullptr, const char* l3 = nullptr,
                uint32_t accent = 0x2EE6F0);
void drawPortal();
void drawWaiting();
void drawProvider();
void setDirtyForArc(float p0, float p1);
extern bool partialPush;

// ---------------------------------------------------------------- network (net.cpp)
extern bool portalActive;  // WiFiManager setup portal is open
void netSetup();           // connect saved Wi-Fi or open the portal
void netLoop();            // serial, BOOT button, HTTP, portal, reconnect
void pollSerial();
