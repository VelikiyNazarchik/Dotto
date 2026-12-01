// Scheduler: a small state machine run from loop().
//   SHOW      current widget on screen; redraw when its tick() asks; when its time is up,
//             pick the next visible+enabled playlist entry
//   FADE_OUT  current frame redrawn at decreasing brightness (blended toward the page color)
//   FADE_IN   next widget redrawn at increasing brightness (its own animations keep running)
// With nothing to show it falls back to system screens: setup portal or "waiting for data".
#pragma GCC optimize("O2")
#include <WiFi.h>

#include "widget.h"

// ================================================================ system screens
class WaitingScreen : public Widget {
 public:
  const char* id() const override { return "_waiting"; }
  const char* name() const override { return "Очікування"; }
  void onShow(uint32_t now) override { last_ = 0; }
  bool tick(uint32_t now) override {
    if (last_ && now - last_ < 1000) return false;
    last_ = now;
    return true;
  }
  void draw(LGFX_Sprite&) override {
    bool up = WiFi.status() == WL_CONNECTED;
    char ip[32];
    snprintf(ip, sizeof ip, "%s", up ? WiFi.localIP().toString().c_str() : "Wi-Fi офлайн");
    clearFrame();
    drawGauge(0, false);
    text("Claude Gauge", CX, 66, &fLabel, C_ACCENT);
    text("Очікую дані…", CX, 104, &fLabel, C_TITLE);
    text(ip, CX, 136, &fSmall, C_SUB);
    char host[48];
    snprintf(host, sizeof host, "%s.local", deviceName());
    text(up ? host : "USB Serial активний", CX, 158, &fSmall, C_DIM);
  }

 private:
  uint32_t last_ = 0;
};

class PortalScreen : public Widget {
 public:
  const char* id() const override { return "_portal"; }
  const char* name() const override { return "Налаштування Wi-Fi"; }
  void onShow(uint32_t now) override { dirty_ = true; }
  bool tick(uint32_t now) override {
    bool d = dirty_;
    dirty_ = false;
    return d;
  }
  void draw(LGFX_Sprite&) override {
    clearFrame();
    drawGauge(0, false);
    text("Claude Gauge", CX, 62, &fLabel, 0xFFA63A);
    text("Налаштуйте Wi-Fi", CX, 100, &fLabel, C_TITLE);
    text("Мережа: Claude-Gauge-Setup", CX, 130, &fSmall, C_SUB);
    text("Відкрийте 192.168.4.1", CX, 152, &fSmall, C_SUB);
    text("з телефона або ПК", CX, 174, &fSmall, C_DIM);
  }

 private:
  bool dirty_ = true;
};

static WaitingScreen waitingScreen;
static PortalScreen portalScreen;

// ================================================================ playlist
static PlaylistEntry playlist[16];
static int slotCount = 0;

enum class St { Show, FadeOut, FadeIn };
static St st = St::Show;
static Widget* cur = nullptr;  // on screen
static int curSlot = -1;       // playlist index of cur (-1 = system screen)
static Widget* nxt = nullptr;  // fading in after the fade-out
static int nxtSlot = -1;
static Widget* forced = nullptr;  // schedulerShow() request
static int holdSlot = -1;         // a forced slot stays on screen for its time even if disabled
static uint32_t stAt = 0, shownAt = 0, lastFadeFrame = 0;

static const uint32_t FADE_OUT_MS = 220, FADE_IN_MS = 280;

static bool usable(int i) { return (playlist[i].enabled || i == holdSlot) && playlist[i].w->visible(); }

static int visibleCount(int* posOfCur) {
  int n = 0;
  for (int i = 0; i < slotCount; i++) {
    if (!usable(i)) continue;
    if (i == curSlot && posOfCur) *posOfCur = n;
    n++;
  }
  return n;
}

// Next usable slot after `from` (wrapping, `from` itself last); -1 if none.
static int nextUsable(int from) {
  for (int k = 1; k <= slotCount; k++) {
    int i = (from + k + slotCount) % slotCount;
    if (usable(i)) return i;
  }
  return -1;
}

static int slotOf(Widget* w) {
  for (int i = 0; i < slotCount; i++)
    if (playlist[i].w == w) return i;
  return -1;
}

static void render(Widget* w, uint8_t level) {
  frameStartUs = micros();
  allowPartial = level == 255 && st == St::Show;
  w->draw(spr);
  if (w == cur && curSlot >= 0) {
    int pos = 0, n = visibleCount(&pos);
    pageDots(n, pos);
  }
  allowPartial = false;
  dimFrame(level);
  pushFrame();
}

static void beginTransition(Widget* to, int slot, uint32_t now) {
  nxt = to;
  nxtSlot = slot;
  stAt = lastFadeFrame = now;
  if (cur) {
    st = St::FadeOut;
  } else {  // first screen after boot: nothing to fade out
    cur = to;
    curSlot = slot;
    cur->onShow(now);
    st = St::FadeIn;
  }
}

void schedulerSetPlaylist(const PlaylistEntry* entries, int n) {
  slotCount = 0;
  for (int i = 0; i < n && i < 16; i++) playlist[slotCount++] = entries[i];
  curSlot = slotOf(cur);  // -1 for system screens; a disabled widget is left on the next tick
  nxtSlot = slotOf(nxt);
  holdSlot = -1;
}

bool schedulerShow(const char* id) {
  Widget* w = findWidget(id);
  if (!w || !w->visible()) return false;
  forced = w;
  return true;
}

const char* schedulerCurrent() { return cur ? cur->id() : ""; }

void schedulerLoop() {
  uint32_t now = millis();

  if (st == St::Show) {
    Widget* target = cur;
    int slot = curSlot;
    if (portalActive) {
      target = &portalScreen;
      slot = -1;
    } else if (forced) {
      target = forced;
      slot = holdSlot = slotOf(forced);
      forced = nullptr;
      if (target == cur) shownAt = now;  // restart its time
    } else if (curSlot < 0 || !usable(curSlot)) {
      holdSlot = -1;
      slot = nextUsable(curSlot < 0 ? -1 : curSlot);
      target = slot >= 0 ? playlist[slot].w : &waitingScreen;
    } else if (now - shownAt >= playlist[curSlot].durMs) {
      holdSlot = -1;
      slot = nextUsable(curSlot);
      if (slot < 0) slot = curSlot;  // was only shown because it was forced
      target = playlist[slot].w;  // may be cur itself: then it just stays
      shownAt = now;
    }
    if (target != cur) {
      beginTransition(target, slot, now);
    } else if (cur->tick(now)) {
      render(cur, 255);
    }
    return;
  }

  if (now - lastFadeFrame < 15) return;
  lastFadeFrame = now;
  if (st == St::FadeOut) {
    uint32_t t = now - stAt;
    if (t < FADE_OUT_MS) {
      render(cur, 255 - t * 255 / FADE_OUT_MS);
      return;
    }
    cur = nxt;
    curSlot = nxtSlot;
    cur->onShow(now);
    st = St::FadeIn;
    stAt = now;
  }
  // FadeIn
  uint32_t t = now - stAt;
  cur->tick(now);
  if (t < FADE_IN_MS) {
    render(cur, t * 255 / FADE_IN_MS);
  } else {
    st = St::Show;
    shownAt = now;
    render(cur, 255);
  }
}
