// Priority events: turn an incoming event into what the event screen shows, after applying
// the user's settings (which events are on, minimum task length for claude_done).
//
//   POST /api/event  {"type":"claude_done","elapsed_sec":312}
//                    {"type":"alert","kind":"permission"|"idle"}
//                    {"type":"limit90","title":"CLAUDE","window":"5 год","pct":91,"reset_sec":4800}
//   "test":true skips the filters (the configurator's test buttons).
// Only the event type and these numbers reach the device: no prompts, no paths, no tokens.
#pragma GCC optimize("O2")
#include <ArduinoJson.h>

#include "gauge.h"

static const uint32_t C_DONE = 0x3DDC84, C_ALERT = 0xFFA63A, C_LIMIT = 0xFF5A4F;

static const char* const TYPES[] = {"claude_done", "alert", "limit90"};

bool eventTypeKnown(const char* type) {
  for (const char* t : TYPES)
    if (strcmp(t, type) == 0) return true;
  return false;
}

// 312 -> "5 хв 12 с", 45 -> "45 с", 4000 -> "1 год 6 хв"
static void fmtElapsed(long s, char* out, size_t n) {
  if (s < 60) snprintf(out, n, "%ld с", s);
  else if (s < 3600) snprintf(out, n, "%ld хв %ld с", s / 60, s % 60);
  else snprintf(out, n, "%ld год %ld хв", s / 3600, (s % 3600) / 60);
}

static EventInfo base(const char* type, EvIcon icon, uint32_t color) {
  EventInfo e{};
  strlcpy(e.type, type, sizeof e.type);
  e.icon = icon;
  e.color = color;
  return e;
}

static void limitEvent(const char* title, const char* window, float pct, long resetSec) {
  EventInfo e = base("limit90", EvIcon::Number, C_LIMIT);
  strlcpy(e.kicker, "УВАГА, ЛІМІТ", sizeof e.kicker);
  snprintf(e.big, sizeof e.big, "%d", (int)lroundf(pct));
  snprintf(e.title, sizeof e.title, "%s · %s", title, window);
  if (resetSec >= 0) {
    char d[24];
    fmtDuration(resetSec, d, sizeof d);
    snprintf(e.sub, sizeof e.sub, "скид %s", d);
  }
  schedulerEvent(e);
}

void eventLimit(const char* title, const char* window, float pct, long resetSec) {
  Serial.printf("event: limit90 %s %s %.0f%%\n", title, window, pct);
  limitEvent(title, window, pct, resetSec);
}

bool eventPost(const char* json, size_t len, String& err) {
  JsonDocument d;
  DeserializationError de = deserializeJson(d, json, len);
  if (de) { err = String("json: ") + de.c_str(); return false; }
  const char* type = d["type"] | "";
  bool test = d["test"] | false;
  const EventSettings& S = eventSettings();

  if (strcmp(type, "claude_done") == 0) {
    long el = d["elapsed_sec"] | -1L;
    if (!test && !S.done) { err = "claude_done is off in settings"; return false; }
    if (!test && el >= 0 && el < S.doneMinSec) {
      err = String("claude_done skipped: task took ") + el + " s < " + S.doneMinSec + " s";
      return false;
    }
    EventInfo e = base(type, EvIcon::Check, C_DONE);
    strlcpy(e.kicker, "CLAUDE CODE", sizeof e.kicker);
    strlcpy(e.title, "Готово", sizeof e.title);
    if (el >= 0) {
      char t[24];
      fmtElapsed(el, t, sizeof t);
      snprintf(e.sub, sizeof e.sub, "задача йшла %s", t);
    } else {
      strlcpy(e.sub, "задачу завершено", sizeof e.sub);
    }
    schedulerEvent(e);
  } else if (strcmp(type, "alert") == 0) {
    if (!test && !S.alert) { err = "alert is off in settings"; return false; }
    const char* kind = d["kind"] | "";
    EventInfo e = base(type, EvIcon::Bang, C_ALERT);
    strlcpy(e.kicker, "CLAUDE CODE", sizeof e.kicker);
    strlcpy(e.title, "Claude чекає", sizeof e.title);
    strlcpy(e.sub,
            strcmp(kind, "permission") == 0 ? "потрібен дозвіл"
            : strcmp(kind, "idle") == 0     ? "чекає на відповідь"
                                            : "потребує уваги",
            sizeof e.sub);
    schedulerEvent(e);
  } else if (strcmp(type, "limit90") == 0) {  // normally raised by a limits widget (it checks its own switch)
    limitEvent(d["title"] | "CLAUDE", d["window"] | "5 год", d["pct"] | 90.0f, d["reset_sec"] | -1L);
  } else {
    err = String("unknown event type '") + type + "'";
    return false;
  }
  Serial.printf("event: %s%s\n", type, test ? " (test)" : "");
  return true;
}
