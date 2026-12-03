// Usage limits of one provider (Claude / Codex): big arc for the 5-hour window,
// weekly limit below, countdowns ticking locally between updates.
// Data: {"session_pct":41,"session_reset_sec":6300,"week_pct":19,"week_reset_sec":540000,
//        "session_label":"5 год"}   or {"clear":true}
#pragma once
#include "widget.h"

class LimitsWidget : public Widget {
 public:
  // claudeCode: this widget also owns the Claude Code event settings (claude_done / alert).
  LimitsWidget(const char* id, const char* name, const char* title, bool claudeCode = false)
      : id_(id), name_(name), defTitle_(title), claudeCode_(claudeCode) {}

  const char* id() const override { return id_; }
  const char* name() const override { return name_; }

  void describe(JsonArray params) override {
    JsonObject t = param(params, "title", "text", "Заголовок");
    t["default"] = defTitle_;
    t["max_len"] = 12;  // wider than that does not fit the arc opening at y=64
    param(params, "show_week", "bool", "Показувати тижневий ліміт")["default"] = true;
    param(params, "limit_warn", "bool", "Попередження, коли ліміт перейшов 90%")["default"] = true;
    if (!claudeCode_) return;
    param(params, "ev_done", "bool", "«Готово», коли Claude Code закінчив задачу")["default"] = true;
    JsonObject m = param(params, "done_min_sec", "number", "…лише якщо задача йшла довше (секунд)");
    m["default"] = 30, m["min"] = 0, m["max"] = 3600, m["step"] = 1;
    m["hint"] = "Щоб дисплей не смикався від коротких відповідей.";
    param(params, "ev_alert", "bool", "«Claude чекає», коли потрібен дозвіл")["default"] = true;
  }

  void configure(JsonObjectConst cfg) override {
    strlcpy(title_, cfg["title"] | defTitle_, sizeof title_);
    showWeek_ = cfg["show_week"] | true;
    limitWarn_ = cfg["limit_warn"] | true;
    if (claudeCode_) {
      EventSettings& ev = eventSettingsMut();
      ev.done = cfg["ev_done"] | true;
      ev.alert = cfg["ev_alert"] | true;
      ev.doneMinSec = constrain(cfg["done_min_sec"] | 30, 0, 3600);
    }
    full_ = true;
  }

  bool onData(JsonObjectConst d, String& err) override {
    if (d["clear"] | false) {
      has_ = false;
      tripS_ = tripW_ = Trip{};
      return true;
    }
    if (!d["session_pct"].is<float>() && !d["week_pct"].is<float>()) {
      err = "need session_pct or week_pct";
      return false;
    }
    strlcpy(window_, d["session_label"] | "5 год", sizeof window_);
    sPct_ = d["session_pct"].is<float>() ? d["session_pct"].as<float>() : -1;
    sReset_ = d["session_reset_sec"].is<long>() ? d["session_reset_sec"].as<long>() : -1;
    wPct_ = d["week_pct"].is<float>() ? d["week_pct"].as<float>() : -1;
    wReset_ = d["week_reset_sec"].is<long>() ? d["week_reset_sec"].as<long>() : -1;
    updatedMs_ = millis();
    has_ = true;
    checkLimit(tripS_, sPct_, window_, sReset_);
    checkLimit(tripW_, wPct_, "тиждень", wReset_);
    return true;
  }

  bool visible() const override { return has_; }

  void onShow(uint32_t now) override {
    shown_ = 0;  // the arc grows in from zero
    animTo_ = -1;
    full_ = true;
  }

  bool tick(uint32_t now) override {
    float target = sPct_ < 0 ? 0 : sPct_;
    if (target != animTo_) {
      animFrom_ = shown_;
      animTo_ = target;
      animStart_ = now;
      frames_ = 0;
    }
    if (shown_ != animTo_) {  // time-based ease-in-out: smooth regardless of the frame rate
      if (now - lastFrame_ < 12) return false;
      float t = (now - animStart_) / (float)ANIM_MS;
      frames_++;
      if (t >= 1) {
        shown_ = animTo_;
        Serial.printf("anim %s: %d frames in %lums (render %luus, push %luus)\n", id_, frames_, now - animStart_,
                      statRenderUs, statPushUs);
      } else {
        float e = t < 0.5f ? 4 * t * t * t : 1 - powf(-2 * t + 2, 3) / 2;  // easeInOutCubic
        shown_ = animFrom_ + (animTo_ - animFrom_) * e;
      }
      lastFrame_ = now;
      animating_ = true;
      return true;
    }
    return now - lastFull_ >= 1000;  // countdown / stale state once per second
  }

  void draw(LGFX_Sprite& s) override {
    // While only the arc and the number move, push just that rectangle.
    bool partial = animating_ && !full_ && setDirtyForArc(drawnPct_, shown_);
    animating_ = false;
    full_ = false;
    drawnPct_ = shown_;
    if (!partial) lastFull_ = millis();

    bool stale = millis() - updatedMs_ > STALE_MS;
    char buf[48], dur[24];
    clearFrame();
    uint32_t tg = micros();
    drawGauge(sPct_ < 0 ? 0 : shown_, stale);
    statGaugeUs = micros() - tg;

    // title: "CLAUDE · 5 год"
    snprintf(buf, sizeof buf, "%s · %s", title_, window_);
    text(buf, CX, 64, &fLabel, stale ? C_DIM : C_TITLE);

    // big percent (number in the big font, "%" in the label font)
    uint32_t pc = sPct_ < 0 ? C_SUB : pctColor(shown_);
    if (stale) pc = mute(pc);
    if (sPct_ < 0) snprintf(buf, sizeof buf, "—");
    else snprintf(buf, sizeof buf, "%d", (int)lroundf(shown_));
    int wNum = textWidth(buf, &fBig);
    int wPct = sPct_ < 0 ? 0 : textWidth("%", &fLabel) + 2;
    int x0 = CX - (wNum + wPct) / 2;
    text(buf, x0, 108, &fBig, pc, middle_left);
    if (wPct) text("%", x0 + wNum + 2, 96, &fLabel, pc, middle_left);

    // session reset or stale notice
    if (stale) {
      long mins = (millis() - updatedMs_) / 60000;
      if (mins < 60) snprintf(buf, sizeof buf, "немає даних · %ldхв", mins);
      else snprintf(buf, sizeof buf, "немає даних · %ldг", mins / 60);
      text(buf, CX, 146, &fSmall, 0xB07A45);
    } else if (sReset_ >= 0) {
      fmtDuration(remaining(sReset_), dur, sizeof dur);
      snprintf(buf, sizeof buf, "скид %s", dur);
      text(buf, CX, 146, &fSmall, C_SUB);
    }

    if (!showWeek_ || wPct_ < 0) return;
    s.drawFastHLine(CX - 26, 163 - YO, 52, col(0x222B34));  // separator
    // weekly line: "тиждень 19%" + "скид 6д 14г"
    uint32_t wc = stale ? mute(pctColor(wPct_)) : pctColor(wPct_);
    const char* lbl = "тиждень ";
    snprintf(buf, sizeof buf, "%d%%", (int)lroundf(wPct_));
    int wl = textWidth(lbl, &fSmall), wv = textWidth(buf, &fLabel);
    int xs = CX - (wl + wv) / 2;
    text(lbl, xs, 180, &fSmall, stale ? C_DIM : C_SUB, middle_left);
    text(buf, xs + wl, 180, &fLabel, wc, middle_left);
    if (wReset_ >= 0) {
      fmtDuration(remaining(wReset_), dur, sizeof dur);
      snprintf(buf, sizeof buf, "скид %s", dur);
      text(buf, CX, 199, &fSmall, C_DIM);
    }
  }

 private:
  static constexpr uint32_t ANIM_MS = 900;

  // limit90: fires once when a limit crosses LIMIT_HI, re-arms only after it drops below
  // LIMIT_REARM (hysteresis: 89↔91 jitter does not repeat it; a window reset to ~0 re-arms it).
  // The first value after boot only sets the state: being at 95% already is not a "crossing".
  static constexpr float LIMIT_HI = 90, LIMIT_REARM = 85;
  struct Trip {
    bool seen = false, armed = false;
  };
  Trip tripS_, tripW_;
  void checkLimit(Trip& t, float pct, const char* window, long resetSec) {
    if (pct < 0) return;
    if (!t.seen) {
      t.seen = true;
      t.armed = pct < LIMIT_HI;
    } else if (t.armed && pct >= LIMIT_HI) {
      t.armed = false;
      if (limitWarn_) eventLimit(title_, window, pct, resetSec);
      else Serial.printf("event: limit90 %s %s %.0f%% (off in %s settings)\n", title_, window, pct, id_);
    } else if (!t.armed && pct < LIMIT_REARM) {
      t.armed = true;
    }
  }
  long remaining(long atReceive) const {
    long r = atReceive - (long)((millis() - updatedMs_) / 1000);
    return r < 0 ? 0 : r;
  }

  const char* id_;
  const char* name_;
  const char* defTitle_;
  char title_[40] = "";  // UTF-8: 12 Cyrillic letters = 24 bytes
  char window_[16] = "5 год";
  bool showWeek_ = true, limitWarn_ = true;
  const bool claudeCode_;

  bool has_ = false;
  float sPct_ = -1, wPct_ = -1;
  long sReset_ = -1, wReset_ = -1;  // seconds at receive time
  uint32_t updatedMs_ = 0;

  float shown_ = 0, animFrom_ = 0, animTo_ = -1, drawnPct_ = 0;
  uint32_t animStart_ = 0, lastFrame_ = 0, lastFull_ = 0;
  int frames_ = 0;
  bool animating_ = false, full_ = true;
};
