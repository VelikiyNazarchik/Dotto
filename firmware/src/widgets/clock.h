// Clock: time from NTP, weekday and date, 60 second dots around the edge.
// Takes no data. Hidden (skipped by the scheduler) until the first NTP sync.
// The big font has digits only, so the colon is two drawn dots.
#pragma once
#include <time.h>

#include "widget.h"

class ClockWidget : public Widget {
 public:
  const char* id() const override { return "clock"; }
  const char* name() const override { return "Годинник"; }

  void describe(JsonArray params) override {
    JsonObject tz = param(params, "tz", "select", "Часовий пояс");
    tz["default"] = ZONES[0].key;
    JsonArray opts = tz["options"].to<JsonArray>();
    for (const Zone& z : ZONES) {
      JsonObject o = opts.add<JsonObject>();
      o["value"] = z.key;
      o["label"] = z.label;
    }
    tz["hint"] = "Літній час перемикається сам.";
    param(params, "show_date", "bool", "Показувати день тижня й дату")["default"] = true;
    param(params, "seconds", "bool", "Секундні точки по колу")["default"] = true;
    param(params, "blink", "bool", "Блимати двокрапкою")["default"] = true;
  }

  void configure(JsonObjectConst cfg) override {
    const char* key = cfg["tz"] | ZONES[0].key;
    const Zone* z = &ZONES[0];
    for (const Zone& c : ZONES)
      if (strcmp(c.key, key) == 0) z = &c;
    if (z != zone_) {  // (re)starts SNTP; the time zone applies to localtime() right away
      zone_ = z;
      configTzTime(z->posix, "pool.ntp.org", "time.google.com");
      Serial.printf("clock: time zone %s (%s)\n", z->key, z->posix);
    }
    showDate_ = cfg["show_date"] | true;
    seconds_ = cfg["seconds"] | true;
    blink_ = cfg["blink"] | true;
    last_ = -1;
  }

  // Before the first sync the clock says 1970: nothing to show yet.
  bool visible() const override { return time(nullptr) > 1700000000; }

  void onShow(uint32_t now) override { last_ = -1; }

  bool tick(uint32_t now) override {
    time_t t = time(nullptr);
    long step = (seconds_ || blink_) ? (long)t : (long)(t / 60);  // redraw each second or each minute
    if (step == last_) return false;
    last_ = step;
    return true;
  }

  void draw(LGFX_Sprite& s) override {
    time_t t = time(nullptr);
    struct tm tm;
    localtime_r(&t, &tm);
    clearFrame();

    if (seconds_) {  // 60 dots on the ring line; passed seconds lit, every 5th a bit bigger
      for (int i = 0; i < 60; i++) {
        float a = (i * 6 - 90) * DEG_TO_RAD;
        float x = CX + R_MID * cosf(a), y = CY + R_MID * sinf(a);
        bool big = i % 5 == 0;
        uint32_t c = i == tm.tm_sec ? C_ACCENT
                     : i < tm.tm_sec ? lerpc(C_TRACK, C_ACCENT, 110)
                                     : (big ? 0x2A3440 : C_TRACK);
        float r = i == tm.tm_sec ? 3.6f : big ? 2.6f : 1.8f;
        s.fillSmoothCircle(lroundf(x), lroundf(y) - YO, r, col(c));
      }
    }

    // HH:MM, digits in the big font, colon drawn
    char hh[4], mm[4];
    snprintf(hh, sizeof hh, "%02d", tm.tm_hour);
    snprintf(mm, sizeof mm, "%02d", tm.tm_min);
    const int y = showDate_ ? 118 : 122, gap = 20;
    int wH = textWidth(hh, &fBig), wM = textWidth(mm, &fBig);
    int x0 = CX - (wH + gap + wM) / 2;
    text(hh, x0, y, &fBig, C_TIME, middle_left);
    text(mm, x0 + wH + gap, y, &fBig, C_TIME, middle_left);
    bool colon = !blink_ || tm.tm_sec % 2 == 0;
    uint32_t cc = colon ? C_ACCENT : lerpc(C_BG, C_ACCENT, 60);
    int cx = x0 + wH + gap / 2;
    s.fillSmoothCircle(cx, y - 10 - YO, 3.5f, col(cc));
    s.fillSmoothCircle(cx, y + 10 - YO, 3.5f, col(cc));

    if (!showDate_) return;
    text(DAYS[tm.tm_wday], CX, 72, &fSmall, C_SUB);
    char date[32];
    snprintf(date, sizeof date, "%d %s", tm.tm_mday, MONTHS[tm.tm_mon]);
    text(date, CX, 166, &fLabel, C_TITLE);
  }

 private:
  struct Zone {
    const char* key;
    const char* label;
    const char* posix;  // POSIX TZ: offset + DST rules, no tz database on the chip
  };
  static constexpr Zone ZONES[] = {
      {"kyiv", "Київ", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
      {"warsaw", "Варшава / Берлін / Прага", "CET-1CEST,M3.5.0,M10.5.0/3"},
      {"london", "Лондон / Лісабон", "GMT0BST,M3.5.0/1,M10.5.0"},
      {"utc", "UTC", "UTC0"},
      {"new_york", "Нью-Йорк", "EST5EDT,M3.2.0,M11.1.0"},
      {"los_angeles", "Лос-Анджелес", "PST8PDT,M3.2.0,M11.1.0"},
      {"tokyo", "Токіо", "JST-9"},
  };
  static constexpr const char* DAYS[] = {"неділя", "понеділок", "вівторок", "середа",
                                         "четвер", "п’ятниця", "субота"};
  static constexpr const char* MONTHS[] = {"січня",  "лютого",  "березня",  "квітня",
                                           "травня", "червня",  "липня",    "серпня",
                                           "вересня", "жовтня", "листопада", "грудня"};
  static constexpr uint32_t C_TIME = 0xE8EEF4;

  const Zone* zone_ = nullptr;
  bool showDate_ = true, seconds_ = true, blink_ = true;
  long last_ = -1;
};
