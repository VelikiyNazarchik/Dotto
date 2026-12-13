// Widget registry. To add a widget: write src/widgets/<name>.h, include it here and add
// one line to WIDGETS. It then appears in the playlist, the API and the configurator.
#pragma GCC optimize("O2")
#include "widget.h"
#include "widgets/air_alert.h"
#include "widgets/clock.h"
#include "widgets/limits.h"
#include "widgets/music_eyes.h"

Widget* const WIDGETS[] = {
    new LimitsWidget("claude", "Ліміти Claude", "CLAUDE", /*claudeCode=*/true),
    new LimitsWidget("codex", "Ліміти Codex", "CODEX"),
    new ClockWidget(),
    new MusicEyesWidget(),
    new AirAlertWidget(),
};
const int WIDGET_COUNT = sizeof(WIDGETS) / sizeof(WIDGETS[0]);

Widget* findWidget(const char* id) {
  for (Widget* w : WIDGETS)
    if (strcmp(w->id(), id) == 0) return w;
  return nullptr;
}

bool anyWidgetHasData() {
  for (Widget* w : WIDGETS)
    if (w->visible()) return true;
  return false;
}

// Data for one widget: {"session_pct":41,...} -> widget `id`. Call from loop() only.
bool widgetData(const char* id, const char* json, size_t len, String& err) {
  Widget* w = findWidget(id);
  if (!w) { err = String("unknown widget '") + id + "'"; return false; }
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, json, len);
  if (e) { err = String("json: ") + e.c_str(); return false; }
  if (!doc.is<JsonObject>()) { err = "expected a JSON object"; return false; }
  return w->onData(doc.as<JsonObjectConst>(), err);
}

// Legacy format (POST /update, JSON line on Serial): {"providers":[{"name":"CLAUDE",...}]}
// Each provider goes to the widget whose id is its lowercased name. Returns providers applied.
int legacyData(const char* json, size_t len, String& err) {
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, json, len);
  if (e) { err = String("json: ") + e.c_str(); return -1; }
  JsonArrayConst arr = doc["providers"].as<JsonArrayConst>();
  if (arr.isNull()) { err = "missing 'providers' array"; return -1; }
  int n = 0;
  for (JsonObjectConst o : arr) {
    char id[16];
    strlcpy(id, o["name"] | "", sizeof id);
    for (char* c = id; *c; c++) *c = tolower(*c);
    Widget* w = findWidget(id);
    String werr;
    if (w && w->onData(o, werr)) n++;
    else Serial.printf("legacy: provider '%s' skipped %s\n", id, werr.c_str());
  }
  if (n == 0) { err = "no known providers"; return -1; }
  return n;
}
