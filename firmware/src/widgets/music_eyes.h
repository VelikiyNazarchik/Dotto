// Music eyes: animated eyes that react to the mood of the track that is playing, the title
// (scrolls when it does not fit), the artist and a thin progress arc along the bottom edge.
// The companion sends what Windows media controls report plus the mood (Last.fm tags / title):
//   {"title":"...","artist":"...","dur":225,"pos":83,"playing":true,"mood":"love"}
//   missing keys keep their value; {"clear":true} drops everything.
// Moods: happy ^ ^ hopping, sad droopy lids + slow blink + looking down, love black heart pupils,
// neutral blinks and glances around; paused: sleepy half-closed eyes, gray progress.
// A mood change closes the eyes and opens them in the new mood.
// Only the eyes (and a scrolling title) are pushed between seconds; the full frame once a second.
#pragma once
#include "widget.h"

class MusicEyesWidget : public Widget {
 public:
  const char* id() const override { return "music_eyes"; }
  const char* name() const override { return "Музика"; }

  void describe(JsonArray params) override {
    JsonObject e = param(params, "eye_color", "color", "Колір очей");
    e["default"] = "#2ee6f0";
    e["hint"] = "Ключ Gemini, модель і свої пісні з настроями — на сторінці компаньйона: http://localhost:47864 "
                "(відкривається лише на ПК, де він запущений).";
    param(params, "show_artist", "bool", "Виконавець")["default"] = true;
    JsonObject b = param(params, "beat", "bool", "Реагувати на ритм");
    b["default"] = true;
    b["hint"] = "Компаньйон слухає звук на ПК; на Dotto йдуть лише гучність і удари.";
    JsonObject i = param(params, "interrupt", "bool", "Показати одразу, коли почався новий трек");
    i["default"] = true;
    i["hint"] = "Лише якщо віджет увімкнений і на екрані немає сповіщення.";
  }

  void configure(JsonObjectConst cfg) override {
    const char* c = cfg["eye_color"] | "#2ee6f0";
    eye_ = (c[0] == '#' && strlen(c) == 7) ? strtoul(c + 1, nullptr, 16) : C_ACCENT;
    showArtist_ = cfg["show_artist"] | true;
    beat_ = cfg["beat"] | true;
    interrupt_ = cfg["interrupt"] | true;
    full_ = true;
  }

  bool onData(JsonObjectConst d, String& err) override {
    if (d["clear"] | false) {
      has_ = everPlayed_ = false;
      title_[0] = artist_[0] = 0;
      return true;
    }
    bool newTrack = false;
    if (d["title"].is<const char*>() && strcmp(title_, d["title"].as<const char*>()) != 0) {
      strlcpy(title_, d["title"].as<const char*>(), sizeof title_);
      newTrack = true;
    }
    if (d["artist"].is<const char*>() && strcmp(artist_, d["artist"].as<const char*>()) != 0) {
      strlcpy(artist_, d["artist"].as<const char*>(), sizeof artist_);
      newTrack = true;
    }
    if (newTrack) {
      titleW_ = -1;  // measured on the next draw
      scrollStart_ = millis();
    }
    if (d["dur"].is<long>()) dur_ = max(0L, d["dur"].as<long>());
    if (d["pos"].is<long>()) {
      pos_ = max(0L, d["pos"].as<long>());
      posAt_ = millis();
    }
    if (d["playing"].is<bool>()) {
      bool p = d["playing"].as<bool>();
      if (p != playing_ && !p) {  // freeze the position where it paused; the 30 s start now
        pos_ = posNow();
        posAt_ = millis();
        lastPlayingMs_ = millis();
      }
      playing_ = p;
    }
    if (d["mood"].is<const char*>()) mood_ = parseMood(d["mood"].as<const char*>());
    updatedMs_ = millis();
    if (playing_) {
      lastPlayingMs_ = millis();
      everPlayed_ = true;
    }
    has_ = true;
    full_ = true;
    // new track: show it now (or, if already on screen, give it its full time again)
    if (newTrack && playing_ && interrupt_ && !schedulerEventOn() && schedulerEnabled(id())) schedulerShow(id());
    return true;
  }

  // Hidden when nothing has played for 30 s, or the companion stopped sending.
  bool visible() const override {
    uint32_t now = millis();
    return has_ && everPlayed_ && title_[0] && now - lastPlayingMs_ < HIDE_MS && now - updatedMs_ < HIDE_MS;
  }

  void onShow(uint32_t now) override {
    shown_ = want_ = target();
    trans_ = false;
    blinkStart_ = 0;
    nextBlink_ = now + 1500;
    nextLook_ = now + 2000;
    lookX_ = lookTo_ = 0;
    scrollStart_ = now;
    full_ = true;
  }

  bool tick(uint32_t now) override {
    Mood t = target();
    if (t != want_) {  // close the eyes, switch, open them again
      want_ = t;
      trans_ = true;
      transStart_ = now;
    }
    if (trans_) {
      uint32_t e = now - transStart_;
      if (e >= CLOSE_MS) shown_ = want_;
      if (e >= CLOSE_MS + OPEN_MS) trans_ = false;
    }
    if (now >= nextBlink_) {
      blinkStart_ = now;
      nextBlink_ = now + (shown_ == Mood::Sad ? random(4000, 7000) : random(2500, 5500));
    }
    if (now >= nextLook_) {  // neutral: glance left / right / back to the middle
      static const int8_t LOOK[] = {0, -10, 10, 0, -6, 6};
      lookTo_ = LOOK[random(0, sizeof LOOK)];
      nextLook_ = now + random(1600, 3800);
    }
    if (now - lastFrame_ < FRAME_MS) return false;
    lastFrame_ = now;
    lookX_ += (lookTo_ - lookX_) * 0.22f;
    return true;
  }

  void draw(LGFX_Sprite& s) override {
    uint32_t now = millis();
    long sec = posNow();
    if (titleW_ < 0) measure();
    bool scrolling = titleW_ > TITLE_W;
    bool partial = !full_ && sec == drawnSec_ && setDirtyRect(DX0, DY0, DX1, scrolling ? 164 : 134);
    if (!partial) {
      full_ = false;
      drawnSec_ = sec;
    }
    clearFrame();
    drawEyes(s, now);
    if (partial && !scrolling) return;

    drawTitle(s, now, partial);
    if (partial) return;
    int y = 175;
    if (showArtist_ && artist_[0]) {
      text(artistShown_, CX, y, &fSmall, C_SUB);
      y += 23;
    }
    char buf[24];
    if (dur_ > 0) {
      char a[10], b[10];
      fmtTime(min(sec, dur_), a, sizeof a);
      fmtTime(dur_, b, sizeof b);
      snprintf(buf, sizeof buf, "%s / %s", a, b);
      text(buf, CX, y, &fSmall, C_DIM);
    } else if (sec > 0) {  // the player gives no length: elapsed time only
      fmtTime(sec, buf, sizeof buf);
      text(buf, CX, y, &fSmall, C_DIM);
    }
    drawProgress(s, sec);
  }

 private:
  enum class Mood : uint8_t { Neutral, Happy, Sad, Love, Sleepy };

  static constexpr uint32_t HIDE_MS = 30000, FRAME_MS = 40, CLOSE_MS = 170, OPEN_MS = 230, KICK_MS = 220;
  static constexpr int EYE_Y = 88, EYE_DX = 38, EYE_W = 42, EYE_H = 54, EYE_R = 15;
  static constexpr int TITLE_X = 32, TITLE_W = 176, TITLE_Y = 152, GAP = 48;
  static constexpr int DX0 = 30, DY0 = 34, DX1 = 210;  // dirty rect of the eyes
  static constexpr uint32_t C_HEART = 0x07090C;  // black pupils

  static Mood parseMood(const char* m) {
    if (!strcmp(m, "happy")) return Mood::Happy;
    if (!strcmp(m, "sad")) return Mood::Sad;
    if (!strcmp(m, "love")) return Mood::Love;
    return Mood::Neutral;
  }
  Mood target() const { return playing_ ? mood_ : Mood::Sleepy; }

  long posNow() const {
    long p = pos_ + (playing_ ? (long)((millis() - posAt_) / 1000) : 0);
    return dur_ > 0 ? min(p, dur_) : p;
  }

  static void fmtTime(long s, char* out, size_t n) {
    if (s >= 3600) snprintf(out, n, "%ld:%02ld:%02ld", s / 3600, (s / 60) % 60, s % 60);
    else snprintf(out, n, "%ld:%02ld", s / 60, s % 60);
  }

  // Title width, and the artist cut to fit ("…") - once per track.
  void measure() {
    titleW_ = textWidth(title_, &fLabel);
    strlcpy(artistShown_, artist_, sizeof artistShown_);
    size_t n = strlen(artistShown_);
    if (textWidth(artistShown_, &fSmall) <= 170) return;
    while (n > 0) {
      do n--; while (n > 0 && (artistShown_[n] & 0xC0) == 0x80);  // back one UTF-8 character
      strcpy(artistShown_ + n, "…");
      if (textWidth(artistShown_, &fSmall) <= 170) return;
    }
  }

  // 0 = closed, 1 = open: mood transition and blinks
  float openness(uint32_t now) const {
    float o = 1;
    if (trans_) {
      uint32_t e = now - transStart_;
      o = e < CLOSE_MS ? 1 - (float)e / CLOSE_MS : (float)(e - CLOSE_MS) / OPEN_MS;
    }
    if (shown_ == Mood::Neutral || shown_ == Mood::Sad) {
      uint32_t dur = shown_ == Mood::Sad ? 520 : 180;
      if (now - blinkStart_ < dur) {
        float b = (float)(now - blinkStart_) / dur;
        o = min(o, b < 0.5f ? 1 - b * 2 : (b - 0.5f) * 2);
      }
    }
    o = constrain(o, 0.0f, 1.0f);
    return o * o * (3 - 2 * o);  // smoothstep
  }

  void drawEyes(LGFX_Sprite& s, uint32_t now) {
    float o = openness(now);
    float t = now / 1000.0f;
    uint32_t c = col(eye_);
    // Beat from the companion: kick jumps to 1 on a beat and falls to 0 in KICK_MS. Without beat
    // packets (old companion, paused, switched off) the eyes keep their own idle animation.
    const AudioBeat& ab = audioBeat();
    bool live = beat_ && playing_ && now - ab.updatedMs < 600;
    float kick = 0, lvl = 0;
    if (live) {
      uint32_t e = now - ab.beatMs;
      kick = e < KICK_MS ? 1 - (float)e / KICK_MS : 0;
      kick *= kick;  // sharp hit, soft fall
      lvl = ab.level / 255.0f;
    }
    for (int side = -1; side <= 1; side += 2) {
      int cx = CX + side * EYE_DX;
      switch (shown_) {
        case Mood::Neutral: {  // on a beat: a little hop and stretch
          int h = max(5, (int)(EYE_H * o * (1 + 0.12f * kick)));
          int x = cx + (int)lroundf(lookX_), y = EYE_Y - (int)lroundf(6 * kick);
          s.fillSmoothRoundRect(x - EYE_W / 2, y - h / 2 - YO, EYE_W, h, min(EYE_R, h / 2), c);
          break;
        }
        case Mood::Happy: {  // ^ ^ hopping: to the beat when there is one
          float hop = live ? 10 * kick + 2 * lvl : fabsf(sinf(t * (float)M_PI / 0.42f)) * 6;
          float cy = EYE_Y + 8 - hop, rx = 19, ry = 17 * o + 2;
          int px = 0, py = 0;
          for (int i = 0; i <= 10; i++) {
            float a = (200 + i * 14) * DEG_TO_RAD;
            int x = lroundf(cx + rx * cosf(a)), y = lroundf(cy + ry * sinf(a));
            if (i) s.drawWideLine(px, py - YO, x, y - YO, 4.5f, c);
            px = x, py = y;
          }
          break;
        }
        case Mood::Sad: {  // lower, smaller, outer corners drooping
          int w = EYE_W - 2, h = max(5, (int)(46 * o));
          int top = EYE_Y + 8 - h / 2 + (int)lroundf(4 * kick);  // a slow nod on the beat
          s.fillSmoothRoundRect(cx - w / 2, top - YO, w, h, min(EYE_R, h / 2), c);
          if (h > 12) lid(s, cx, side, w, top, h);
          break;
        }
        case Mood::Love: {  // normal eyes with black heart pupils; the eyes follow the hearts
          const float w = 2 * (float)M_PI / 2.2f;        // sway period 2.2 s
          float heartX = 9 * sinf(t * w);                // the hearts lead...
          int eyeX = lroundf(7 * sinf((t - 0.18f) * w));  // ...the eyes follow a bit later
          int h = max(5, (int)(EYE_H * o));
          s.fillSmoothRoundRect(cx + eyeX - EYE_W / 2, EYE_Y - h / 2 - YO, EYE_W, h, min(EYE_R, h / 2), c);
          float pulse = live ? 1 + 0.22f * kick : 1 + 0.1f * sinf(t * 2 * (float)M_PI / 0.8f);  // hearts beat
          if (o > 0.3f) heart(s, cx + heartX, EYE_Y - 2, 13 * pulse * o);
          break;
        }
        case Mood::Sleepy: {  // half closed, slowly breathing, eyelid on top
          int h = max(4, (int)((11 + 3 * sinf(t * 2 * (float)M_PI / 4.0f)) * o));
          int bottom = EYE_Y + EYE_H / 2 - 6;
          s.fillSmoothRoundRect(cx - EYE_W / 2, bottom - h - YO, EYE_W, h, h / 2, col(lerpc(C_BG, eye_, 150)));
          break;
        }
      }
    }
    if (shown_ == Mood::Sleepy) {  // z z drifting up
      for (int k = 0; k < 2; k++) {
        float p = fmodf(t / 2.6f + k * 0.5f, 1.0f);
        text("z", 186 + (int)(p * 10) + k * 4, 64 - (int)(p * 24), k ? &fLabel : &fSmall,
             lerpc(C_BG, C_SUB, (int)(255 * (1 - p))));
      }
    }
  }

  // Sad eyelid: a wide line in the page color whose lower edge runs from the inner top corner
  // down to the outer side, so the outer corner of the eye is cut off at a slant.
  static void lid(LGFX_Sprite& s, int cx, int side, int w, int top, int h) {
    const float r = 13;
    float xi = cx - side * w / 2.0f - side * 4, yi = top + h * 0.06f;   // inner end (towards the nose)
    float xo = cx + side * w / 2.0f + side * 4, yo = top + h * 0.42f;   // outer end
    float dx = xo - xi, dy = yo - yi, len = sqrtf(dx * dx + dy * dy);
    float nx = dy / len, ny = -dx / len;  // perpendicular...
    if (ny > 0) nx = -nx, ny = -ny;       // ...pointing up
    s.drawWideLine(lroundf(xi + nx * r), lroundf(yi + ny * r) - YO, lroundf(xo + nx * r), lroundf(yo + ny * r) - YO,
                   r, col(C_BG));
  }

  // Two round lobes + two tapered wedges down to the tip.
  static void heart(LGFX_Sprite& s, float x, float y, float size) {
    uint32_t c = col(C_HEART);
    float r = size * 0.52f;
    float lx = x - r * 0.92f, rx = x + r * 0.92f, ly = y - r * 0.45f, ty = y + size * 0.95f;
    s.drawWedgeLine(lroundf(lx), lroundf(ly) - YO, lroundf(x), lroundf(ty) - YO, r, 1.2f, c);
    s.drawWedgeLine(lroundf(rx), lroundf(ly) - YO, lroundf(x), lroundf(ty) - YO, r, 1.2f, c);
    s.fillSmoothCircle(lroundf(lx), lroundf(ly) - YO, lroundf(r), c);
    s.fillSmoothCircle(lroundf(rx), lroundf(ly) - YO, lroundf(r), c);
    s.fillSmoothCircle(lroundf(lx - r * 0.3f), lroundf(ly - r * 0.3f) - YO, max(1L, lroundf(r * 0.22f)),
                       col(lerpc(C_HEART, 0xFFFFFF, 70)));  // shine
  }

  void drawTitle(LGFX_Sprite& s, uint32_t now, bool partial) {
    if (titleW_ <= TITLE_W) {
      text(title_, CX, TITLE_Y, &fLabel, C_TITLE);
      return;
    }
    // marquee: wait 1.5 s, scroll one full length (+ gap) at 35 px/s, wait again
    const uint32_t PAUSE = 1500;
    uint32_t e = now - scrollStart_;
    int off = e < PAUSE ? 0 : (int)((e - PAUSE) * 35 / 1000);
    if (off >= titleW_ + GAP) {
      scrollStart_ = now;
      off = 0;
    }
    s.setClipRect(TITLE_X, TITLE_Y - 12 - YO, TITLE_W, 24);
    text(title_, TITLE_X - off, TITLE_Y, &fLabel, C_TITLE, middle_left);
    if (TITLE_X - off + titleW_ + GAP < TITLE_X + TITLE_W)
      text(title_, TITLE_X - off + titleW_ + GAP, TITLE_Y, &fLabel, C_TITLE, middle_left);
    if (partial) s.setClipRect(DX0, DY0 - YO, DX1 - DX0 + 1, 164 - DY0 + 1);
    else s.clearClipRect();
  }

  // Thin arc along the bottom edge, left to right (150° -> 30°, 0° = 3 o'clock, clockwise).
  // Drawn row by row with integer math: LovyanGFX's smooth lines cost ~60 ms here (no FPU on
  // the C3), this takes ~1-2 ms. Distance from the circle ~ (d² - R²) / 2R near the circle.
  void drawProgress(LGFX_Sprite& s, long sec) {
    const int R = 112, XCUT = 97;          // R·cos30°: the ends of the arc
    const int HALF256 = 563;                // (half width 1.7 px + 0.5 AA) in 1/256 px
    float p = dur_ > 0 ? constrain((float)sec / dur_, 0.0f, 1.0f) : 0;
    uint32_t fill = playing_ ? eye_ : 0x5A6570;
    int headX = dur_ > 0 ? lroundf(R * cosf((150 - 120 * p) * DEG_TO_RAD)) : -1000;  // filled: dx <= headX
    for (int dy = 52; dy <= 115; dy++) {
      int y = CY + dy;
      if (y - YO >= SPR_H) break;
      int xo2 = 115 * 115 - dy * dy, xi2 = 109 * 109 - dy * dy;
      if (xo2 < 0) continue;
      int xo = min((int)sqrtf(xo2) + 1, XCUT), xi = xi2 > 0 ? (int)sqrtf(xi2) : 0;
      for (int dx = -xo; dx <= xo; dx++) {
        if (dx > -xi && dx < xi) dx = xi;  // skip the inside of the circle
        int e = abs((dx * dx + dy * dy - R * R) * 256 / (2 * R));
        int cov = HALF256 - e;
        if (cov <= 0) continue;
        uint32_t c = dx <= headX ? fill : C_TRACK;
        s.drawPixel(CX + dx, y - YO, col(cov >= 256 ? c : lerpc(C_BG, c, cov)));
      }
    }
    int ey = lroundf(CY + R * 0.5f) - YO;  // round caps at both ends, and the playhead
    s.fillSmoothCircle(CX - XCUT, ey, 2, col(dur_ > 0 && p > 0 ? fill : C_TRACK));
    s.fillSmoothCircle(CX + XCUT, ey, 2, col(p >= 1 ? fill : C_TRACK));
    if (dur_ > 0) {
      float a = (150 - 120 * p) * DEG_TO_RAD;
      s.fillSmoothCircle(lroundf(CX + R * cosf(a)), lroundf(CY + R * sinf(a)) - YO, 3, col(fill));
    }
  }

  uint32_t eye_ = C_ACCENT;
  bool showArtist_ = true, interrupt_ = true, beat_ = true;

  bool has_ = false, everPlayed_ = false, playing_ = false;
  char title_[128] = "", artist_[64] = "", artistShown_[72] = "";
  int titleW_ = -1;
  long dur_ = 0, pos_ = 0, drawnSec_ = -1;
  uint32_t posAt_ = 0, updatedMs_ = 0, lastPlayingMs_ = 0;
  Mood mood_ = Mood::Neutral, shown_ = Mood::Neutral, want_ = Mood::Neutral;

  bool trans_ = false, full_ = true;
  uint32_t transStart_ = 0, blinkStart_ = 0, nextBlink_ = 0, nextLook_ = 0, lastFrame_ = 0, scrollStart_ = 0;
  float lookX_ = 0, lookTo_ = 0;
};
