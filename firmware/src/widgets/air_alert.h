// Air raid alert for one region of Ukraine: is there an alert, red or yellow level, the threat
// (missiles, drones...), alert only in some districts, how long it has been going / how long it
// has been quiet, how many oblasts are under alert.
// The companion fetches it (alerts.in.ua with a token from its settings page; without one
// ubilling.net.ua: alert / no alert only, no level) and reads the region from this widget's settings.
// Data: {"region":"31","state":"full"|"partial"|"none","level":"red"|"yellow"|"",
//        "since_sec":1234,"threat":"Дрони","areas":"Бучанський, Броварський","oblasts":12,"levels":true,
//        "raions":"YY..r"}
//   since_sec: alert: since it started; none: since the last all-clear (-1 = unknown)
//   raions: one mark per district, in the order of oblasts_gen.h: R / Y the whole district red /
//           yellow, r / y only a community or town in it, . quiet. The map lights them up.
#pragma once
#include "oblasts_gen.h"
#include "widget.h"

class AirAlertWidget : public Widget {
 public:
  const char* id() const override { return "air_alert"; }
  const char* name() const override { return "Повітряна тривога"; }

  void describe(JsonArray params) override {
    JsonObject r = param(params, "region", "select", "Область");
    r["default"] = REGIONS[0].uid;
    JsonArray opts = r["options"].to<JsonArray>();
    for (const Region& g : REGIONS) {
      JsonObject o = opts.add<JsonObject>();
      o["value"] = g.uid;
      o["label"] = g.label;
    }
    r["hint"] = "Червоний / жовтий рівень і тип загрози видно з токеном alerts.in.ua: він вводиться на "
                "сторінці компаньйона http://localhost:47864 . Без токена лише «тривога / немає».";
    param(params, "jump", "bool", "Показати одразу, коли почалась тривога")["default"] = true;
    JsonObject h = param(params, "hold", "bool", "Не перемикати екран, поки триває тривога");
    h["default"] = false;
    param(params, "only_alert", "bool", "Показувати лише під час тривоги")["default"] = false;
    JsonObject p = param(params, "partial", "bool", "Реагувати на тривогу лише в частині області");
    p["default"] = true;
    p["hint"] = "Коли тривога тільки в деяких районах чи громадах. Вимкнено — вона видна, але екран "
                "через неї не перемикається.";
    param(params, "show_country", "bool", "Скільки областей під тривогою")["default"] = true;
  }

  void configure(JsonObjectConst cfg) override {
    const char* uid = cfg["region"] | REGIONS[0].uid;
    const Region* g = &REGIONS[0];
    for (const Region& c : REGIONS)
      if (strcmp(c.uid, uid) == 0) g = &c;
    if (g != region_) {  // other region: old data is no use, the companion picks the new one up
      region_ = g;
      shape_ = nullptr;
      for (const OblastShape& o : OBLASTS)
        if (strcmp(o.uid, g->uid) == 0) shape_ = &o;
      has_ = false;
      score_ = -1;
    }
    jump_ = cfg["jump"] | true;
    hold_ = cfg["hold"] | false;
    onlyAlert_ = cfg["only_alert"] | false;
    partial_ = cfg["partial"] | true;
    country_ = cfg["show_country"] | true;
    full_ = true;
  }

  bool onData(JsonObjectConst d, String& err) override {
    if (d["clear"] | false) {
      has_ = false;
      return true;
    }
    if (strcmp(d["region"] | "", region_->uid) != 0) {  // sent for the region chosen before
      err = "region mismatch";
      return false;
    }
    const char* st = d["state"] | "none";
    state_ = strcmp(st, "full") == 0 ? FULL : strcmp(st, "partial") == 0 ? PARTIAL : NONE;
    const char* lv = d["level"] | "";
    level_ = strcmp(lv, "yellow") == 0 ? YELLOW : strcmp(lv, "red") == 0 ? RED : UNKNOWN;
    levels_ = d["levels"] | false;
    sinceSec_ = d["since_sec"] | -1L;
    sinceAt_ = millis();
    strlcpy(threat_, d["threat"] | "", sizeof threat_);
    strlcpy(areas_, d["areas"] | "", sizeof areas_);
    strlcpy(raions_, d["raions"] | "", sizeof raions_);
    oblasts_ = d["oblasts"] | -1;
    updatedMs_ = millis();
    has_ = true;
    full_ = true;

    // an alert started or got worse: jump to the screen (the all-clear just shows up in its turn)
    int s = score();
    bool worse = s > score_ && s >= threshold();
    if (worse && jump_ && visible() && schedulerEnabled(id())) schedulerShow(id());
    score_ = s;
    return true;
  }

  bool visible() const override {
    if (!has_ || millis() - updatedMs_ > HIDE_MS) return false;
    return !onlyAlert_ || score() >= threshold();
  }

  bool hold() const override { return hold_ && visible() && !stale() && score() >= threshold(); }

  void onShow(uint32_t now) override {
    t0_ = now;
    full_ = true;
  }

  bool tick(uint32_t now) override {
    bool st = stale();
    long m = elapsedSec() / 60;
    if (st != drawnStale_ || m != drawnMin_) full_ = true;
    if (pulsing()) {
      if (now - lastFrame_ < FRAME_MS) return false;
      lastFrame_ = now;
      return true;
    }
    return full_;
  }

  void draw(LGFX_Sprite& s) override {
    uint32_t now = millis();
    // between full frames only the pulsing region is pushed
    bool part = !full_ && setDirtyRect(CX - BOX_W / 2 - 1, IY - BOX_H / 2 - 1, CX + BOX_W / 2 + 1, IY + BOX_H / 2 + 1);
    if (!part) {
      full_ = false;
      drawnStale_ = stale();
      drawnMin_ = elapsedSec() / 60;
    }
    clearFrame();
    uint32_t c = color();
    if (!part) drawRingSolid(stale() ? C_TRACK : state_ == NONE ? lerpc(C_BG, c, 80) : state_ == PARTIAL ? lerpc(C_BG, c, 150) : c);
    drawIcon(s, c, now);
    if (part) return;
    text(region_->shortName, CX, 50, &fSmall, C_SUB);

    if (stale()) {
      text("Немає даних", CX, 146, &fLabel, C_DIM);
      text("компаньйон мовчить", CX, 168, &fSmall, C_DIM);
      return;
    }
    char line[96], t[24];
    long el = elapsedSec();
    if (state_ == NONE) {
      text("Тривоги немає", CX, 146, &fLabel, c);
      if (country_ && oblasts_ >= 0) {
        if (oblasts_ == 0) strlcpy(line, "тихо по всій країні", sizeof line);
        else snprintf(line, sizeof line, "тривога в %d обл.", oblasts_);
        text(line, CX, 168, &fSmall, C_SUB);
      }
      if (el >= 0) {
        duration(el, t, sizeof t);
        snprintf(line, sizeof line, "тихо вже %s", t);
        text(line, CX, 190, &fSmall, C_DIM);
      }
      return;
    }
    text(state_ == FULL ? "Повітряна тривога" : "Часткова тривога", CX, 146, &fLabel, c);
    const char* lvl = !levels_ ? "" : level_ == YELLOW ? "жовтий рівень" : "червоний рівень";
    if (state_ == PARTIAL && areas_[0]) {
      fit(areas_, LINE_W, line, sizeof line);
    } else if (threat_[0]) {
      snprintf(line, sizeof line, "%s · %s", threat_, lvl);
      if (!lvl[0] || textWidth(line, &fSmall) > LINE_W) fit(threat_, LINE_W, line, sizeof line);
    } else {
      strlcpy(line, lvl, sizeof line);
    }
    text(line, CX, 168, &fSmall, C_TITLE);
    if (el >= 0) {
      if (el < 60) strlcpy(line, "щойно почалась", sizeof line);
      else {
        duration(el, t, sizeof t);
        snprintf(line, sizeof line, "триває %s", t);
      }
      text(line, CX, 190, &fSmall, C_SUB);
    }
  }

 private:
  struct Region {
    const char* uid;        // alerts.in.ua location uid (the companion maps it to the source's name)
    const char* label;      // settings list
    const char* shortName;  // on the screen
  };
  static constexpr Region REGIONS[] = {
      {"31", "м. Київ", "Київ"},
      {"14", "Київська", "Київщина"},
      {"4", "Вінницька", "Вінниччина"},
      {"8", "Волинська", "Волинь"},
      {"9", "Дніпропетровська", "Дніпропетровщина"},
      {"28", "Донецька", "Донеччина"},
      {"10", "Житомирська", "Житомирщина"},
      {"11", "Закарпатська", "Закарпаття"},
      {"12", "Запорізька", "Запоріжжя"},
      {"13", "Івано-Франківська", "Прикарпаття"},
      {"15", "Кіровоградська", "Кіровоградщина"},
      {"16", "Луганська", "Луганщина"},
      {"27", "Львівська", "Львівщина"},
      {"17", "Миколаївська", "Миколаївщина"},
      {"18", "Одеська", "Одещина"},
      {"19", "Полтавська", "Полтавщина"},
      {"5", "Рівненська", "Рівненщина"},
      {"20", "Сумська", "Сумщина"},
      {"21", "Тернопільська", "Тернопільщина"},
      {"22", "Харківська", "Харківщина"},
      {"23", "Херсонська", "Херсонщина"},
      {"3", "Хмельницька", "Хмельниччина"},
      {"24", "Черкаська", "Черкащина"},
      {"26", "Чернівецька", "Буковина"},
      {"25", "Чернігівська", "Чернігівщина"},
      {"29", "АР Крим", "Крим"},
      {"30", "м. Севастополь", "Севастополь"},
  };
  enum State : uint8_t { NONE, PARTIAL, FULL };
  enum Level : uint8_t { UNKNOWN, RED, YELLOW };

  static constexpr uint32_t C_RED = 0xFF3B30, C_YELLOW = 0xFFC21A, C_GREEN = 0x34C759;
  static constexpr uint32_t STALE_MS = 3UL * 60 * 1000;   // the companion sends at least every minute
  static constexpr uint32_t HIDE_MS = 15UL * 60 * 1000;   // nothing for this long: hidden
  static constexpr uint32_t FRAME_MS = 50;
  static constexpr int IY = 97;      // region map center (screen y); it fits BOX_W x BOX_H
  static constexpr int BOX_W = 100, BOX_H = 70;  // = tools/make_oblasts.py
  static constexpr int LINE_W = 172; // text width that fits the circle at y=168

  bool stale() const { return millis() - updatedMs_ > STALE_MS; }
  // 0 none, 1 partial, 2 yellow, 3 red (unknown level = red: that is what the sirens mean)
  int score() const {
    if (!has_ || state_ == NONE) return 0;
    if (state_ == PARTIAL) return 1;
    return level_ == YELLOW ? 2 : 3;
  }
  int threshold() const { return partial_ ? 1 : 2; }
  bool pulsing() const { return has_ && !stale() && state_ != NONE; }
  long elapsedSec() const { return sinceSec_ < 0 ? -1 : sinceSec_ + (long)((millis() - sinceAt_) / 1000); }
  uint32_t color() const {
    if (stale()) return C_DIM;
    if (state_ == NONE) return C_GREEN;
    return level_ == YELLOW ? C_YELLOW : C_RED;
  }

  // The region's map, split into districts. Quiet: dim green. Whole region under alert: every
  // district filled and breathing in the alert color. Alert in some districts: those light up, each
  // in its own level's color (a district with only a community / town under alert: half as bright),
  // the rest stay dark gray. No data: gray.
  void drawIcon(LGFX_Sprite& s, uint32_t c, uint32_t now) {
    if (!shape_) {  // no map for this region: a plain disc
      s.fillSmoothCircle(CX, IY - YO, 26, col(c));
      return;
    }
    const float wRed = wave(now, 1300), wYel = wave(now, 2000);
    const int n = shape_->count, marked = strlen(raions_);
    for (int i = 0; i < n; i++) {
      uint32_t fill, edge;
      char m = state_ == FULL ? (level_ == YELLOW ? 'Y' : 'R')
               : state_ == PARTIAL ? (marked == n ? raions_[i] : '?') : '.';
      if (stale()) {
        fill = C_TRACK, edge = C_DIM;
      } else if (state_ == NONE) {
        fill = lerpc(C_BG, c, 55), edge = lerpc(C_BG, c, 170);
      } else if (m == '.') {
        fill = lerpc(C_BG, C_DIM, 60), edge = lerpc(C_BG, C_DIM, 140);
      } else if (m == '?') {  // districts unknown (no token / names not matched): the whole map, dim
        fill = lerpc(C_BG, c, 40 + (int)(50 * wRed)), edge = c;
      } else {
        bool red = m == 'R' || m == 'r';
        uint32_t mc = red ? C_RED : C_YELLOW;
        float w = red ? wRed : wYel;
        if (m == 'R' || m == 'Y') fill = lerpc(C_BG, mc, 130 + (int)(125 * w)), edge = lerpc(mc, 0xFFFFFF, (int)(60 * w));
        else fill = lerpc(C_BG, mc, 60 + (int)(60 * w)), edge = mc;
      }
      drawRaion(s, *shape_, shape_->raions[i], fill, edge);
    }
  }

  float wave(uint32_t now, uint32_t period) const {  // 0..1..0, slow breathing
    return 0.5f - 0.5f * cosf((now - t0_) % period * 2 * (float)M_PI / period);
  }

  // Anti-aliased even-odd fill, integers only (no FPU on the C3): per row 4 sub-scanlines with exact
  // horizontal coverage, x in 1/16 px. Pixels on the border (partly covered or next to an
  // uncovered one) get the edge color, so every district gets its outline for free.
  static void coverRow(const uint8_t* d, int y, int w, uint8_t* out) {
    uint16_t acc[BOX_W + 1] = {0};  // 4 sub-rows x 64 = 256 = fully covered
    const int rings = d[0], w16 = w * 16;
    for (int k = 0; k < 4; k++) {
      const int yc = y * 16 + k * 4 + 2;  // vertices sit at pixel centers (+8)
      int32_t xs[48];
      int n = 0;
      const uint8_t* r = d + 1;
      for (int g = 0; g < rings; g++) {
        const int cnt = r[0];
        const uint8_t* p = r + 1;
        for (int i = 0; i < cnt; i++) {
          const uint8_t* a = p + 2 * i;
          const uint8_t* b = p + 2 * (i + 1 == cnt ? 0 : i + 1);
          const int ay = a[1] * 16 + 8, by = b[1] * 16 + 8;
          if ((ay <= yc) != (by <= yc) && n < 48)
            xs[n++] = a[0] * 16 + 8 + (yc - ay) * (b[0] - a[0]) * 16 / (by - ay);
        }
        r += 1 + 2 * cnt;
      }
      for (int i = 1; i < n; i++)  // insertion sort, n is small
        for (int j = i; j > 0 && xs[j - 1] > xs[j]; j--) { int32_t t = xs[j]; xs[j] = xs[j - 1]; xs[j - 1] = t; }
      for (int i = 0; i + 1 < n; i += 2) {
        int xa = max<int32_t>(0, xs[i]), xb = min<int32_t>(w16, xs[i + 1]);
        if (xb <= xa) continue;
        int ia = xa >> 4, ib = xb >> 4;
        if (ia == ib) { acc[ia] += (xb - xa) * 4; continue; }
        acc[ia] += (16 - (xa & 15)) * 4;
        for (int x = ia + 1; x < ib; x++) acc[x] += 64;
        if (ib < w) acc[ib] += (xb & 15) * 4;
      }
    }
    for (int x = 0; x < w; x++) out[x] = acc[x] > 255 ? 255 : acc[x];
  }

  static uint16_t px565(uint32_t c) {  // RGB888 -> RGB565 byte-swapped, as the frame buffer holds it
    uint16_t v = ((R8(c) & 0xF8) << 8) | ((G8(c) & 0xFC) << 3) | (B8(c) >> 3);
    return __builtin_bswap16(v);
  }

  // One district, only within its bounding box (+1 row of context above / below for the outline).
  static void drawRaion(LGFX_Sprite& s, const OblastShape& o, const RaionShape& r, uint32_t fill, uint32_t edge) {
    const int ox = CX - o.w / 2, oy = IY - o.h / 2;  // screen coords of the region box
    uint8_t buf[3][BOX_W];
    uint8_t *prev = buf[0], *cur = buf[1], *next = buf[2];
    memset(prev, 0, BOX_W);
    coverRow(r.data, r.y0, o.w, cur);
    const uint16_t fill16 = px565(fill);
    for (int y = r.y0; y <= r.y1; y++) {
      if (y + 1 <= r.y1) coverRow(r.data, y + 1, o.w, next);
      else memset(next, 0, BOX_W);
      for (int x = r.x0; x <= r.x1; x++) {
        const uint8_t c = cur[x];
        if (!c) continue;
        bool border = c < 240 || prev[x] < 128 || next[x] < 128 || (x > 0 && cur[x - 1] < 128) ||
                      (x + 1 < o.w && cur[x + 1] < 128);
        const int sx = ox + x, sy = oy + y;
        if (spr16) {
          fb[(sy - YO) * 240 + sx] = border ? px565(lerpc(C_BG, edge, c)) : fill16;
        } else {
          s.drawPixel(sx, sy - YO, col(border ? lerpc(C_BG, edge, c) : fill));
        }
      }
      uint8_t* t = prev;
      prev = cur, cur = next, next = t;
    }
  }

  // fmtDuration without "зараз" (the callers handle < 1 min themselves)
  static void duration(long s, char* out, size_t n) {
    if (s < 60) snprintf(out, n, "<1хв");
    else fmtDuration(s, out, n);
  }

  // Copy `src`, cutting whole UTF-8 characters off the end (+ "…") until it fits maxW pixels.
  static void fit(const char* src, int maxW, char* out, size_t n) {
    strlcpy(out, src, n);
    if (textWidth(out, &fSmall) <= maxW) return;
    size_t len = strlen(out);
    while (len > 0) {
      do len--;
      while (len > 0 && ((uint8_t)out[len] & 0xC0) == 0x80);  // back to a character start
      while (len > 0 && (out[len - 1] == ' ' || out[len - 1] == ',')) len--;
      if (len + 4 > n) continue;
      memcpy(out + len, "…", 4);  // 3 bytes + NUL
      if (textWidth(out, &fSmall) <= maxW) return;
    }
    out[0] = 0;
  }

  const Region* region_ = &REGIONS[0];
  bool jump_ = true, hold_ = false, onlyAlert_ = false, partial_ = true, country_ = true;
  bool has_ = false, levels_ = false, full_ = true, drawnStale_ = false;
  State state_ = NONE;
  Level level_ = UNKNOWN;
  int score_ = -1, oblasts_ = -1;
  long sinceSec_ = -1, drawnMin_ = -2;
  uint32_t sinceAt_ = 0, updatedMs_ = 0, t0_ = 0, lastFrame_ = 0;
  const OblastShape* shape_ = nullptr;
  char threat_[64] = "", areas_[160] = "", raions_[16] = "";
};
