// Colors and the anti-aliased 270° ring (gradient, round caps, tip glow).
// -O2 per file: a global -O2 grows IRAM code in the core and leaves no 115 KB
// contiguous block for the 16-bit frame buffer.
#pragma GCC optimize("O2")
#include <math.h>

#include "gauge.h"

uint32_t statRingUs = 0;

// ================================================================ colors
uint32_t lerpc(uint32_t a, uint32_t b, int t) {
  return rgb(R8(a) + ((R8(b) - R8(a)) * t) / 255, G8(a) + ((G8(b) - G8(a)) * t) / 255,
             B8(a) + ((B8(b) - B8(a)) * t) / 255);
}

uint32_t mute(uint32_t c) {
  int l = (R8(c) * 30 + G8(c) * 59 + B8(c) * 11) / 100;
  uint32_t g = rgb(l, l, l);
  uint32_t m = lerpc(g, c, 90);  // mostly gray
  return lerpc(C_BG, m, 140);    // and dimmed
}

// Usage color: 0-50% teal/cyan, 50-80% orange, 80%+ red, smooth in between.
uint32_t pctColor(float p) {
  static const struct { float p; uint32_t c; } stops[] = {
      {0, 0x0AA6B8}, {44, 0x2EE6F0}, {54, 0xFFA63A}, {76, 0xFF7A1E}, {84, 0xFF3D3D}, {100, 0xF0205C}};
  if (p <= 0) return stops[0].c;
  for (size_t i = 1; i < sizeof(stops) / sizeof(stops[0]); i++) {
    if (p <= stops[i].p) {
      int t = (int)((p - stops[i - 1].p) * 255 / (stops[i].p - stops[i - 1].p));
      return lerpc(stops[i - 1].c, stops[i].c, t);
    }
  }
  return stops[5].c;
}

static inline uint16_t to565(uint32_t c) {
  return ((R8(c) & 0xF8) << 8) | ((G8(c) & 0xFC) << 3) | (B8(c) >> 3);
}

// Pixel access on the sprite. 16-bit sprites store byte-swapped RGB565.
static inline void putPx(int x, int y, uint32_t c) {
  if (spr16) fb[(y - YO) * 240 + x] = __builtin_bswap16(to565(c));
  else spr.drawPixel(x, y - YO, col(c));
}
static inline uint32_t getPx(int x, int y) {
  uint16_t v = __builtin_bswap16(fb[(y - YO) * 240 + x]);
  uint8_t r = (v >> 11) & 0x1F, g = (v >> 5) & 0x3F, b = v & 0x1F;
  return rgb((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2));
}

// ================================================================ ring renderer
struct RingPx {
  uint8_t ix, iy;  // pixel offset inside the octant (0..119)
  uint16_t th16;   // angle * 16, 0..720
  uint8_t cov;     // anti-aliasing coverage 0..255
};
static RingPx* ring = nullptr;
static int ringCount = 0;
static uint32_t grad[ARC_SWEEP + 1];      // color along the arc (by degree)
static uint32_t gradMute[ARC_SWEEP + 1];  // muted version for stale data
static uint16_t grad565[ARC_SWEEP + 1], gradMute565[ARC_SWEEP + 1], track565;  // byte-swapped RGB565

// Precompute one octant of the ring (anti-aliased coverage + angle); the other 7 are mirrored.
void buildRing() {
  int n = 0;
  for (int pass = 0; pass < 2; pass++) {
    for (int ux = 1; ux <= 239; ux += 2) {
      for (int uy = 1; uy <= ux; uy += 2) {
        float r = sqrtf((float)(ux * ux + uy * uy)) * 0.5f;
        float cov = fminf(fminf(R_OUT - r + 0.5f, r - R_IN + 0.5f), 1.0f);
        if (cov * 255 < 8) continue;  // outside the ring (or invisible edge)
        if (pass == 1) {
          RingPx& p = ring[n];
          p.ix = (ux - 1) / 2;
          p.iy = (uy - 1) / 2;
          p.th16 = (uint16_t)lroundf(atan2f((float)uy, (float)ux) * 180.0f / (float)M_PI * 16);
          p.cov = (uint8_t)(cov * 255);
        }
        n++;
      }
    }
    if (pass == 0) {
      ring = (RingPx*)malloc(sizeof(RingPx) * n);
      ringCount = n;
      n = 0;
    }
  }
  for (int d = 0; d <= ARC_SWEEP; d++) {
    grad[d] = pctColor(d * 100.0f / ARC_SWEEP);
    gradMute[d] = mute(grad[d]);
    grad565[d] = __builtin_bswap16(to565(grad[d]));
    gradMute565[d] = __builtin_bswap16(to565(gradMute[d]));
  }
  track565 = __builtin_bswap16(to565(C_TRACK));
}

static inline __attribute__((always_inline)) void ringPixel(int x, int y, int th16, uint8_t cov, int fill16, bool muted) {
  int a = th16 - ARC_START * 16;
  if (a < 0) a += 360 * 16;
  if (a > ARC_SWEEP * 16) return;  // gap at the bottom
  bool filled = a <= fill16;
  if (cov == 255 && spr16) {  // fast path: precomputed, already byte-swapped
    fb[(y - YO) * 240 + x] = filled ? (muted ? gradMute565 : grad565)[a >> 4] : track565;
    return;
  }
  uint32_t c = filled ? (muted ? gradMute : grad)[a >> 4] : C_TRACK;
  putPx(x, y, cov == 255 ? c : lerpc(C_BG, c, cov));
}

void arcPoint(float deg, int& x, int& y) {
  float rad = deg * (float)M_PI / 180.0f;
  x = (int)lroundf(CX - 0.5f + R_MID * cosf(rad));
  y = (int)lroundf(CY - 0.5f + R_MID * sinf(rad));
}

static void smoothCap(float deg, uint32_t c) {
  int x, y;
  arcPoint(deg, x, y);
  spr.fillSmoothCircle(x, y - YO, CAP_R, col(c));
}

// Soft additive halo around the arc tip.
static void glow(int gx, int gy, uint32_t c, int radius, int strength /*0..255*/) {
  if (!spr16) return;
  int r2 = radius * radius;
  for (int y = gy - radius; y <= gy + radius; y++) {
    if (y < YO || y >= YO + SPR_H) continue;
    for (int x = gx - radius; x <= gx + radius; x++) {
      if (x < 0 || x >= 240) continue;
      int dd = (x - gx) * (x - gx) + (y - gy) * (y - gy);
      if (dd >= r2) continue;
      int k = (r2 - dd) * 255 / r2;
      int a = k * k / 255 * strength / 255;
      uint32_t o = getPx(x, y);
      putPx(x, y, rgb(min(255, R8(o) + R8(c) * a / 255), min(255, G8(o) + G8(c) * a / 255),
                      min(255, B8(o) + B8(c) * a / 255)));
    }
  }
}

// Full 360° ring in one color (event screens): the same anti-aliased table, no gap at the bottom.
void drawRingSolid(uint32_t c) {
  uint16_t c565 = __builtin_bswap16(to565(c));
  auto px = [&](int x, int y, uint8_t cov) {
    if (cov == 255 && spr16) fb[(y - YO) * 240 + x] = c565;
    else putPx(x, y, cov == 255 ? c : lerpc(C_BG, c, cov));
  };
  for (int i = 0; i < ringCount; i++) {
    const RingPx& p = ring[i];
    int L = 119 - p.ix, Rr = 120 + p.ix, T = 119 - p.iy, B = 120 + p.iy;
    px(Rr, B, p.cov), px(L, B, p.cov), px(L, T, p.cov), px(Rr, T, p.cov);
    if (p.ix != p.iy) {
      int L2 = 119 - p.iy, R2 = 120 + p.iy, T2 = 119 - p.ix, B2 = 120 + p.ix;
      px(R2, B2, p.cov), px(L2, B2, p.cov), px(L2, T2, p.cov), px(R2, T2, p.cov);
    }
  }
}

// Draws track + filled part (pct 0..100) with gradient, round caps and tip glow.
void drawGauge(float pct, bool muted) {
  pct = constrain(pct, 0.0f, 100.0f);
  int fill16 = pct <= 0 ? -1 : (int)(pct * ARC_SWEEP * 16 / 100);
  uint32_t tr = micros();
  for (int i = 0; i < ringCount; i++) {
    const RingPx& p = ring[i];
    int th = p.th16, L = 119 - p.ix, Rr = 120 + p.ix, T = 119 - p.iy, B = 120 + p.iy;
    // (x, y) mirrors; th = angle of (ux, uy) in octant 0
    ringPixel(Rr, B, th, p.cov, fill16, muted);
    ringPixel(L, B, 2880 - th, p.cov, fill16, muted);
    ringPixel(L, T, 2880 + th, p.cov, fill16, muted);
    ringPixel(Rr, T, 5760 - th, p.cov, fill16, muted);
    if (p.ix != p.iy) {  // swap x/y (skip on the diagonal to avoid duplicates)
      int L2 = 119 - p.iy, R2 = 120 + p.iy, T2 = 119 - p.ix, B2 = 120 + p.ix;
      ringPixel(R2, B2, 1440 - th, p.cov, fill16, muted);
      ringPixel(L2, B2, 1440 + th, p.cov, fill16, muted);
      ringPixel(L2, T2, 4320 - th, p.cov, fill16, muted);
      ringPixel(R2, T2, 4320 + th, p.cov, fill16, muted);
    }
  }
  statRingUs = micros() - tr;
  const uint32_t* g = muted ? gradMute : grad;
  // track end cap, then start cap
  smoothCap(ARC_START + ARC_SWEEP, pct >= 100 ? g[ARC_SWEEP] : C_TRACK);
  smoothCap(ARC_START, pct > 0 ? g[0] : C_TRACK);
  if (pct > 0) {
    float endDeg = ARC_START + pct * ARC_SWEEP / 100.0f;
    uint32_t tip = g[(int)(pct * ARC_SWEEP / 100)];
    int tx, ty;
    arcPoint(endDeg, tx, ty);
    if (!muted) glow(tx, ty, tip, 22, 150);
    smoothCap(endDeg, tip);
    if (!muted) spr.fillSmoothCircle(tx, ty - YO, 3, col(lerpc(tip, 0xFFFFFF, 110)));  // bright core on the tip
  }
}
