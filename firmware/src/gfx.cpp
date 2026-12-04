// Display objects, fonts, drawing helpers, (partial) frame push and fade dimming.
#pragma GCC optimize("O2")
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

// ================================================================ drawing helpers
void clearFrame() { spr.fillScreen(col(C_BG)); }

void text(const char* s, int x, int y, lgfx::IFont* f, uint32_t c, textdatum_t d) {
  spr.setFont(f);
  spr.setTextDatum(d);
  // Opaque background (the solid page color) lets LovyanGFX blend glyph edges without
  // reading pixels back — several times faster than transparent text. Text never overlaps the ring.
  spr.setTextColor(col(c), col(C_BG));
  spr.drawString(s, x, y - YO);
}

int textWidth(const char* s, lgfx::IFont* f) {
  spr.setFont(f);
  return spr.textWidth(s);
}

void fmtDuration(long s, char* out, size_t n) {
  if (s <= 0) { snprintf(out, n, "зараз"); return; }
  long m = (s + 59) / 60;  // round up to whole minutes
  long d = m / 1440, h = (m % 1440) / 60, mm = m % 60;
  if (d > 0) snprintf(out, n, "%ldд %ldг", d, h);
  else if (h > 0) snprintf(out, n, "%ldг %02ldхв", h, mm);
  else snprintf(out, n, "%ldхв", mm);
}

void pageDots(int n, int active) {
  if (n < 2) return;
  int x0 = CX - (n - 1) * 6;
  for (int i = 0; i < n; i++)
    spr.fillSmoothCircle(x0 + i * 12, 222 - YO, i == active ? 3 : 2, col(i == active ? C_TITLE : 0x2A333C));
}

// ================================================================ frame push
bool allowPartial = false;
static bool partialPush = false;
static int dirtyX0, dirtyY0, dirtyX1, dirtyY1;

// Push only a rectangle of the frame buffer (used while the arc animates).
static void pushRect(int x0, int y0, int x1, int y1) {
  x0 = max(0, x0); y0 = max(YO, y0); x1 = min(239, x1); y1 = min(YO + SPR_H - 1, y1);
  if (x1 < x0 || y1 < y0) return;
  int w = x1 - x0 + 1;
  tft.startWrite();
  tft.setAddrWindow(x0, y0, w, y1 - y0 + 1);
  for (int y = y0; y <= y1; y++) tft.writePixels((const lgfx::swap565_t*)&fb[(y - YO) * 240 + x0], w);
  tft.endWrite();
}

void pushFrame() {
  uint32_t t1 = micros();
  if (partialPush) pushRect(dirtyX0, dirtyY0, dirtyX1, dirtyY1);
  else spr.pushSprite(0, YO);
  statRenderUs = t1 - frameStartUs;
  statPushUs = micros() - t1;
  partialPush = false;
  spr.clearClipRect();
}

// Bounding box of the arc between two percentages (+ glow/cap margin) and the big number.
bool setDirtyForArc(float p0, float p1) {
  if (!allowPartial || !spr16) return false;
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
  if ((x1 - x0) * (y1 - y0) >= 240 * 240 * 6 / 10) return false;  // big region: full push is as fast
  dirtyX0 = x0; dirtyY0 = y0; dirtyX1 = x1; dirtyY1 = y1;
  partialPush = true;
  // Only this rectangle reaches the screen, so let drawing outside it be clipped away.
  spr.setClipRect(x0, y0 - YO, x1 - x0 + 1, y1 - y0 + 1);
  return true;
}

// Blend every pixel toward the page color in place: no second frame buffer needed.
// Partial push of any screen rectangle (screen coordinates, inclusive), for widgets whose
// animation stays in one area. Drawing outside it is clipped. False = draw a full frame.
bool setDirtyRect(int x0, int y0, int x1, int y1) {
  if (!allowPartial || !spr16) return false;
  dirtyX0 = x0; dirtyY0 = y0; dirtyX1 = x1; dirtyY1 = y1;
  partialPush = true;
  spr.setClipRect(x0, y0 - YO, x1 - x0 + 1, y1 - y0 + 1);
  return true;
}

void dimFrame(uint8_t level) {
  if (level == 255 || !spr16) return;
  const int bgR = R8(C_BG) >> 3, bgG = G8(C_BG) >> 2, bgB = B8(C_BG) >> 3;
  const int k = level;
  for (int i = 0, n = 240 * SPR_H; i < n; i++) {
    uint16_t v = __builtin_bswap16(fb[i]);
    int r = (v >> 11), g = (v >> 5) & 0x3F, b = v & 0x1F;
    r = bgR + (((r - bgR) * k) >> 8);
    g = bgG + (((g - bgG) * k) >> 8);
    b = bgB + (((b - bgB) * k) >> 8);
    fb[i] = __builtin_bswap16((uint16_t)((r << 11) | (g << 5) | b));
  }
}

void showStatus(const char* title, const char* l1, const char* l2, const char* l3, uint32_t accent) {
  frameStartUs = micros();
  clearFrame();
  drawGauge(0, false);
  text("Dotto", CX, 62, &fLabel, accent);
  text(title, CX, 100, &fLabel, C_TITLE);
  if (l1) text(l1, CX, 130, &fSmall, C_SUB);
  if (l2) text(l2, CX, 152, &fSmall, C_SUB);
  if (l3) text(l3, CX, 174, &fSmall, C_DIM);
  pushFrame();
}
