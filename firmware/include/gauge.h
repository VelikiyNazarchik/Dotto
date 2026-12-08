// Shared declarations for the Dotto firmware.
//   main.cpp       setup() / loop()
//   config.cpp     /config.json on LittleFS: load, normalize, apply, save
//   api.cpp        async HTTP server (REST API), command queue drained by loop()
//   scheduler.cpp  playlist, fade transitions, system screens (waiting / portal / event)
//   events.cpp     priority events (claude_done / alert / limit90): filtering + texts
//   widgets.cpp    widget registry; widgets live in src/widgets/*.h
//   gfx.cpp        display, fonts, text helpers, frame push, fade dimming
//   ring.cpp       colors + anti-aliased ring renderer
//   net.cpp        Wi-Fi, portal, HTTP, mDNS, JSON input, USB Serial commands
#pragma once
#include <Arduino.h>

#include "display_config.h"

#define FW_VERSION "1.2.0"
constexpr const char* AP_NAME = "Dotto-Setup";
constexpr int BOOT_BTN = 9;                      // SuperMini BOOT button (active low)
constexpr uint32_t STALE_MS = 10UL * 60 * 1000;  // no data for 10 min -> stale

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
constexpr uint32_t C_ACCENT = 0x2EE6F0;

// Ring geometry
constexpr int CX = 120, CY = 120;
constexpr float R_OUT = 117.0f, R_IN = 101.0f;
constexpr float R_MID = (R_OUT + R_IN) / 2, CAP_R = (R_OUT - R_IN) / 2;
constexpr int ARC_START = 135;  // degrees, screen coords (0 = 3 o'clock, clockwise)
constexpr int ARC_SWEEP = 270;

extern LGFX tft;
extern LGFX_Sprite spr;
extern bool spr16;    // 16-bit sprite (direct buffer access) or 8-bit fallback
extern uint16_t* fb;  // sprite frame buffer (16-bit mode)
extern lgfx::VLWfont fSmall, fLabel, fBig;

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
uint32_t mute(uint32_t c);   // gray + dimmed version for stale data
uint32_t pctColor(float p);  // usage color: cyan -> orange -> red

// ---------------------------------------------------------------- ring (ring.cpp)
void buildRing();
void arcPoint(float deg, int& x, int& y);
void drawGauge(float pct, bool muted);
void drawRingSolid(uint32_t c);  // full 360° ring in one color (event screens)

// ---------------------------------------------------------------- drawing helpers (gfx.cpp)
// All helpers draw into the global sprite `spr` (the one widgets get in draw()).
// y coordinates are screen coordinates (0..239); the YO offset is applied inside.
void initDisplay();
void clearFrame();  // fill with the page color (respects the clip rect)
void text(const char* s, int x, int y, lgfx::IFont* f, uint32_t c, textdatum_t d = middle_center);
int textWidth(const char* s, lgfx::IFont* f);
void fmtDuration(long s, char* out, size_t n);  // "2д 5г", "1г 05хв", "12хв", "зараз"
void pageDots(int n, int active);
// Partial push: while the scheduler allows it, a widget may limit this frame to the arc
// between two percentages + the big number. Returns true if the frame is partial.
bool setDirtyForArc(float p0, float p1);
bool setDirtyRect(int x0, int y0, int x1, int y1);  // same for any rectangle (screen coords, inclusive)
void pushFrame();               // push dirty rect (or full frame), then reset clip/partial state
void dimFrame(uint8_t level);   // blend the frame toward the page color (255 = unchanged)
void showStatus(const char* title, const char* l1, const char* l2 = nullptr, const char* l3 = nullptr,
                uint32_t accent = C_ACCENT);  // draw + push a status screen immediately
extern bool allowPartial;

// ---------------------------------------------------------------- config (config.cpp)
bool configBegin();   // mount LittleFS, load + normalize /config.json (defaults if missing/broken)
void configApply();   // configure widgets and set the scheduler playlist
bool configSet(const char* json, size_t len, String& err);  // validate, apply, save (loop() only)
const char* deviceName();  // mDNS / DHCP host name
bool fsMounted();

// ---------------------------------------------------------------- HTTP API (api.cpp)
void apiBegin();  // start the async server (once Wi-Fi is up)
void apiLoop();   // apply queued API commands, refresh the status snapshot (loop() only)

// ---------------------------------------------------------------- events (events.cpp)
// Priority events interrupt the playlist for a few seconds, then it resumes where it was.
//   claude_done  Claude Code finished a task that ran >= done_min_sec  (Stop hook)
//   alert        Claude Code is waiting for you: permission / input  (Notification hook)
//   limit90      a usage limit crossed 90% (raised by the limits widget, once per crossing)
// done / alert / doneMinSec are settings of the "claude" limits widget (its configure() sets them),
// showSec is a system setting; limit90 is switched per limits widget.
struct EventSettings {
  bool done = true, alert = true;  // which Claude Code events are shown
  uint16_t doneMinSec = 30;        // claude_done only for longer tasks
  uint16_t showSec = 8;            // how long an event stays on screen
};
const EventSettings& eventSettings();  // config.cpp
EventSettings& eventSettingsMut();     // for configure() of the widget that owns some of them
bool eventTypeKnown(const char* type);
bool eventPost(const char* json, size_t len, String& err);  // POST /api/event, EVENT on Serial (loop() only)
void eventLimit(const char* title, const char* window, float pct, long resetSec);  // limit crossed 90%

// What the event screen shows.
enum class EvIcon : uint8_t { Check, Bang, Number };
struct EventInfo {
  char type[16];
  EvIcon icon;
  uint32_t color;
  // UTF-8: a Cyrillic letter takes 2 bytes
  char kicker[40];  // small line on top
  char big[8];      // EvIcon::Number: the number
  char title[48];
  char sub[64];
};

// ---------------------------------------------------------------- scheduler (scheduler.cpp)
void schedulerLoop();
bool schedulerShow(const char* id);  // jump to a widget now (false if unknown / no data)
const char* schedulerCurrent();      // id of the widget on screen
void schedulerEvent(const EventInfo& e);  // show an event now (queued if another one is on screen)
bool schedulerDismissEvent();             // BOOT short press: drop the event on screen
bool schedulerEventOn();                  // an event is on screen or waiting
bool schedulerEnabled(const char* id);    // the widget is switched on in the playlist

// ---------------------------------------------------------------- network (net.cpp)
extern bool portalActive;  // WiFiManager setup portal is open
void netSetup();           // connect saved Wi-Fi or open the portal
void netLoop();            // serial, BOOT button, HTTP, portal, reconnect
void pollSerial();

// Beat from the companion (UDP port 4211, "DB" seq flags level bass): what the speakers play,
// ~12 times a second (at once on a beat) while a song is on. The music widget makes the eyes move with it.
struct AudioBeat {
  uint8_t level = 0, bass = 0;  // 0..255, relative to the recent loudest
  uint32_t beatMs = 0;          // millis() of the last beat
  uint32_t updatedMs = 0;       // millis() of the last packet (stale after ~0.5 s: no music)
};
const AudioBeat& audioBeat();
