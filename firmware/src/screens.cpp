// Display objects, fonts, text helpers, screens and the (partial) frame push.
#pragma GCC optimize("O2")
#include <WiFi.h>

#include "fonts_gen.h"
#include "gauge.h"

LGFX tft;
LGFX_Sprite spr(&tft);
bool spr16 = true;
uint16_t* fb = nullptr;
static lgfx::PointerWrapper wSmall, wLabel, wBig;
lgfx::VLWfont fSmall, fLabel, fBig;

uint32_t frameStartUs = 0, statRenderUs = 0, statPushUs = 0, statGaugeUs = 0;

void initDisplay() {
  tft.init();
  tft.setRotation(0);
  tft.fillScreen(col(C_BG));  // rows outside the frame buffer
  // Allocate the frame buffer before Wi-Fi takes its share of the heap.
  bootFreeHeap = ESP.getFreeHeap();
  bootLargestBlock = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  spr.setColorDepth(16);
  if (!spr.createSprite(240, SPR_H)) {
    spr16 = false;
    spr.setColorDepth(8);
    spr.createSprite(240, SPR_H);
  }
  fb = (uint16_t*)spr.getBuffer();
  wSmall.set(font_small); fSmall.loadFont(&wSmall);
  wLabel.set(font_label); fLabel.loadFont(&wLabel);
  wBig.set(font_big);     fBig.loadFont(&wBig);
  buildRing();
}

// ================================================================ text helpers
static void text(const char* s, int x, int y, lgfx::IFont* f, uint32_t c, textdatum_t d = middle_center) {
  spr.setFont(f);
  spr.setTextDatum(d);
  // Opaque background (the solid page color) lets LovyanGFX blend glyph edges without
  // reading pixels back — several times faster than transparent text. Text never overlaps the ring.
  spr.setTextColor(col(c), col(C_BG));
  spr.drawString(s, x, y - YO);
}

static void fmtDuration(long s, char* out, size_t n) {
  if (s <= 0) { snprintf(out, n, "зараз"); return; }
  long m = (s + 59) / 60;  // round up to whole minutes
  long d = m / 1440, h = (m % 1440) / 60, mm = m % 60;
  if (d > 0) snprintf(out, n, "%ldд %ldг", d, h);
  else if (h > 0) snprintf(out, n, "%ldг %02ldхв", h, mm);
  else snprintf(out, n, "%ldхв", mm);
}

static long remaining(long resetAtReceive) {
  if (resetAtReceive < 0) return -1;
  long r = resetAtReceive - (long)((millis() - lastUpdateMs) / 1000);
  return r < 0 ? 0 : r;
}

static void pageDots(int n, int active, bool muted) {
  if (n < 2) return;
  int x0 = CX - (n - 1) * 6;
  for (int i = 0; i < n; i++) {
    uint32_t c = i == active ? (muted ? C_SUB : C_TITLE) : 0x2A333C;
    spr.fillSmoothCircle(x0 + i * 12, 222 - YO, i == active ? 3 : 2, col(c));
  }
}

// ================================================================ frame push
// Push only a rectangle of the frame buffer (used while the arc animates).
static void pushRect(int x0, int y0, int x1, int y1) {
  x0 = max(0, x0); y0 = max(YO, y0); x1 = min(239, x1); y1 = min(YO + SPR_H - 1, y1);
  if (x1 < x0 || y1 < y0) return;
  if (!spr16) { spr.pushSprite(0, YO); return; }
  int w = x1 - x0 + 1;
  tft.startWrite();
  tft.setAddrWindow(x0, y0, w, y1 - y0 + 1);
  for (int y = y0; y <= y1; y++) tft.writePixels((const lgfx::swap565_t*)&fb[(y - YO) * 240 + x0], w);
  tft.endWrite();
}

// Dirty region for a partial push; full frame when unset.
bool partialPush = false;
static int dirtyX0, dirtyY0, dirtyX1, dirtyY1;

static void pushFrame() {
  uint32_t t1 = micros();
  if (partialPush) pushRect(dirtyX0, dirtyY0, dirtyX1, dirtyY1);
  else spr.pushSprite(0, YO);
  statRenderUs = t1 - frameStartUs;
  statPushUs = micros() - t1;
}

// Bounding box of the arc between two percentages (+ glow/cap margin) and the big number.
void setDirtyForArc(float p0, float p1) {
  if (p0 > p1) { float t = p0; p0 = p1; p1 = t; }
  int x0 = 48, y0 = 72, x1 = 192, y1 = 140;  // big number area
  float d0 = ARC_START + p0 * ARC_SWEEP / 100, d1 = ARC_START + p1 * ARC_SWEEP / 100;
  for (float d = d0;; d += 4) {
    if (d > d1) d = d1;
    int x, y;
    arcPoint(d, x, y);
    x0 = min(x0, x - 24); y0 = min(y0, y - 24); x1 = max(x1, x + 24); y1 = max(y1, y + 24);
    if (d >= d1) break;
  }
  dirtyX0 = x0; dirtyY0 = y0; dirtyX1 = x1; dirtyY1 = y1;
  // big regions: a full push is just as fast
  partialPush = (x1 - x0) * (y1 - y0) < 240 * 240 * 6 / 10;
}

// ================================================================ screens
void drawStatus(const char* title, const char* l1, const char* l2, const char* l3, uint32_t accent) {
  spr.fillScreen(col(C_BG));
  drawGauge(0, false);
  text("Claude Gauge", CX, 62, &fLabel, accent);
  text(title, CX, 100, &fLabel, C_TITLE);
  if (l1) text(l1, CX, 130, &fSmall, C_SUB);
  if (l2) text(l2, CX, 152, &fSmall, C_SUB);
  if (l3) text(l3, CX, 174, &fSmall, C_DIM);
  pushFrame();
}

void drawPortal() {
  drawStatus("Налаштуйте Wi-Fi", "Мережа: Claude-Gauge-Setup", "Відкрийте 192.168.4.1", "з телефона або ПК",
             0xFFA63A);
}

void drawWaiting() {
  char ip[32];
  bool up = WiFi.status() == WL_CONNECTED;
  snprintf(ip, sizeof ip, "%s", up ? WiFi.localIP().toString().c_str() : "Wi-Fi офлайн");
  spr.fillScreen(col(C_BG));
  drawGauge(0, false);
  text("Claude Gauge", CX, 66, &fLabel, 0x2EE6F0);
  text("Очікую дані…", CX, 104, &fLabel, C_TITLE);
  text(ip, CX, 136, &fSmall, C_SUB);
  text(up ? "claude-gauge.local" : "USB Serial активний", CX, 158, &fSmall, C_DIM);
  pushFrame();
}

void drawProvider() {
  const Provider& p = prov[curProv];
  bool stale = millis() - lastUpdateMs > STALE_MS;
  char buf[48], dur[24];
  frameStartUs = micros();
  // Animation frames: only the dirty rectangle is pushed, so skip drawing text elsewhere.
  if (partialPush) spr.setClipRect(dirtyX0, dirtyY0 - YO, dirtyX1 - dirtyX0 + 1, dirtyY1 - dirtyY0 + 1);

  spr.fillScreen(col(C_BG));
  uint32_t tg = micros();
  drawGauge(p.sessionPct < 0 ? 0 : shownPct, stale);
  statGaugeUs = micros() - tg;

  // title: "CLAUDE · 5 год"
  snprintf(buf, sizeof buf, "%s · %s", p.name, p.window);
  text(buf, CX, 64, &fLabel, stale ? C_DIM : C_TITLE);

  // big percent (number in the big font, "%" in the label font)
  uint32_t pc = p.sessionPct < 0 ? C_SUB : pctColor(shownPct);
  if (stale) pc = mute(pc);
  if (p.sessionPct < 0) snprintf(buf, sizeof buf, "—");
  else snprintf(buf, sizeof buf, "%d", (int)lroundf(shownPct));
  spr.setFont(&fBig);
  int wNum = spr.textWidth(buf);
  spr.setFont(&fLabel);
  int wPct = p.sessionPct < 0 ? 0 : spr.textWidth("%") + 2;
  int x0 = CX - (wNum + wPct) / 2;
  text(buf, x0, 108, &fBig, pc, middle_left);
  if (wPct) text("%", x0 + wNum + 2, 96, &fLabel, pc, middle_left);

  // session reset or stale notice
  if (stale) {
    long mins = (millis() - lastUpdateMs) / 60000;
    if (mins < 60) snprintf(buf, sizeof buf, "немає даних · %ldхв", mins);
    else snprintf(buf, sizeof buf, "немає даних · %ldг", mins / 60);
    text(buf, CX, 146, &fSmall, 0xB07A45);
  } else if (p.sessionReset >= 0) {
    fmtDuration(remaining(p.sessionReset), dur, sizeof dur);
    snprintf(buf, sizeof buf, "скид %s", dur);
    text(buf, CX, 146, &fSmall, C_SUB);
  }

  // separator
  spr.drawFastHLine(CX - 26, 163 - YO, 52, col(0x222B34));

  // weekly line: "тиждень 19%" + "скид 6д 14г"
  if (p.weekPct >= 0) {
    uint32_t wc = stale ? mute(pctColor(p.weekPct)) : pctColor(p.weekPct);
    const char* lbl = "тиждень ";
    snprintf(buf, sizeof buf, "%d%%", (int)lroundf(p.weekPct));
    spr.setFont(&fSmall);
    int wl = spr.textWidth(lbl);
    spr.setFont(&fLabel);
    int wv = spr.textWidth(buf);
    int xs = CX - (wl + wv) / 2;
    text(lbl, xs, 180, &fSmall, stale ? C_DIM : C_SUB, middle_left);
    text(buf, xs + wl, 180, &fLabel, wc, middle_left);
    if (p.weekReset >= 0) {
      fmtDuration(remaining(p.weekReset), dur, sizeof dur);
      snprintf(buf, sizeof buf, "скид %s", dur);
      text(buf, CX, 199, &fSmall, C_DIM);
    }
  }
  pageDots(provCount, curProv, stale);
  spr.clearClipRect();
  pushFrame();
}
