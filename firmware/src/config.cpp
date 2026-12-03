// Device configuration: /config.json on LittleFS.
//   {"version":1,
//    "system":{"name":"dotto","event_sec":8},
//    "playlist":[{"id":"claude","enabled":true,"duration":8,"cfg":{...}}, ...]}
// Playlist order = show order. Missing or broken file -> defaults. Every config that comes in
// (file or PUT /api/config) is normalized first: unknown widgets dropped, values clamped,
// registry widgets missing from the playlist appended (disabled), so the stored file is
// always complete and valid. Runs in loop() context only.
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <WiFi.h>

#include "widget.h"

static const char* CFG_PATH = "/config.json";
static const char* CFG_TMP = "/config.tmp";
static const char* DEFAULT_NAME = "dotto";
static JsonDocument cfg;  // normalized current config
static char devName[32] = "dotto";
static bool fsOk = false;

const char* deviceName() { return devName; }
bool fsMounted() { return fsOk; }

// Hostname rules for mDNS: 1..31 chars of [a-z0-9-], no leading/trailing '-'.
static bool validName(const char* s) {
  size_t n = strlen(s);
  if (n < 1 || n > 31 || s[0] == '-' || s[n - 1] == '-') return false;
  for (const char* c = s; *c; c++)
    if (!(isdigit(*c) || (*c >= 'a' && *c <= 'z') || *c == '-')) return false;
  return true;
}

static void normalize(JsonVariantConst in, JsonDocument& out) {
  out.clear();
  out["version"] = 1;
  JsonObject sys = out["system"].to<JsonObject>();
  JsonVariantConst s = in["system"];
  const char* name = s["name"] | DEFAULT_NAME;
  sys["name"] = validName(name) ? name : DEFAULT_NAME;
  // how long a priority event stays on screen (the per-event switches live in widget settings)
  sys["event_sec"] = constrain(s["event_sec"] | 8, 3, 60);

  JsonArray pl = out["playlist"].to<JsonArray>();
  JsonArrayConst src = in["playlist"].as<JsonArrayConst>();
  bool fresh = src.isNull();  // no playlist at all: first boot, everything enabled
  bool used[WIDGET_COUNT] = {};
  for (JsonObjectConst e : src) {
    const char* id = e["id"] | "";
    int idx = -1;
    for (int i = 0; i < WIDGET_COUNT; i++)
      if (strcmp(WIDGETS[i]->id(), id) == 0) idx = i;
    if (idx < 0 || used[idx]) continue;  // unknown or duplicate
    used[idx] = true;
    JsonObject o = pl.add<JsonObject>();
    o["id"] = WIDGETS[idx]->id();
    o["enabled"] = e["enabled"] | true;
    o["duration"] = constrain(e["duration"] | 8, 2, 600);
    JsonObject c = o["cfg"].to<JsonObject>();
    if (e["cfg"].is<JsonObjectConst>()) c.set(e["cfg"].as<JsonObjectConst>());
  }
  for (int i = 0; i < WIDGET_COUNT; i++) {
    if (used[i]) continue;
    JsonObject o = pl.add<JsonObject>();
    o["id"] = WIDGETS[i]->id();
    o["enabled"] = fresh;  // widgets added in a later firmware start disabled
    o["duration"] = 8;
    o["cfg"].to<JsonObject>();
  }
}

static bool save() {
  if (!fsOk) return false;
  File f = LittleFS.open(CFG_TMP, "w");
  if (!f) return false;
  serializeJson(cfg, f);
  f.close();
  return LittleFS.rename(CFG_TMP, CFG_PATH);  // replace in one step: readers never see half a file
}

bool configBegin() {
  fsOk = LittleFS.begin(true);  // formats an empty / foreign partition
  if (!fsOk) Serial.println("config: LittleFS mount failed, running on defaults");
  JsonDocument in;
  bool needSave = true;
  if (fsOk && LittleFS.exists(CFG_PATH)) {
    File f = LittleFS.open(CFG_PATH, "r");
    DeserializationError e = deserializeJson(in, f);
    f.close();
    if (e || !in.is<JsonObject>()) {
      Serial.printf("config: %s is broken (%s), using defaults; kept as /config.bad.json\n", CFG_PATH, e.c_str());
      LittleFS.remove("/config.bad.json");
      LittleFS.rename(CFG_PATH, "/config.bad.json");
      in.clear();
    } else {
      needSave = false;
    }
  }
  normalize(in.as<JsonVariantConst>(), cfg);
  strlcpy(devName, cfg["system"]["name"] | DEFAULT_NAME, sizeof devName);
  if (!needSave) {  // normalizing changed it (e.g. a widget added in this firmware): store that too,
    String a, b;    // GET /api/config serves the file
    serializeJson(in, a);
    serializeJson(cfg, b);
    needSave = a != b;
  }
  if (needSave) save();
  Serial.printf("config: %d playlist entries, name %s\n", (int)cfg["playlist"].size(), devName);
  return fsOk;
}

static EventSettings evs;
const EventSettings& eventSettings() { return evs; }
EventSettings& eventSettingsMut() { return evs; }

void configApply() {
  evs = EventSettings{};  // widget configure() below fills in what belongs to it
  evs.showSec = cfg["system"]["event_sec"] | 8;

  PlaylistEntry entries[16];
  int n = 0;
  for (JsonObjectConst e : cfg["playlist"].as<JsonArrayConst>()) {
    Widget* w = findWidget(e["id"] | "");
    if (!w || n >= 16) continue;
    w->configure(e["cfg"].as<JsonObjectConst>());
    entries[n++] = {w, e["enabled"] | true, (uint32_t)(e["duration"] | 8) * 1000};
  }
  schedulerSetPlaylist(entries, n);
}

// New config from the API. Returns false (config unchanged) on a parse error.
bool configSet(const char* json, size_t len, String& err) {
  JsonDocument in;
  DeserializationError e = deserializeJson(in, json, len);
  if (e) { err = String("json: ") + e.c_str(); return false; }
  if (!in.is<JsonObject>()) { err = "expected a JSON object"; return false; }
  normalize(in.as<JsonVariantConst>(), cfg);
  configApply();
  const char* name = cfg["system"]["name"] | DEFAULT_NAME;
  if (strcmp(name, devName) != 0) {  // rename: new mDNS name right away, DHCP hostname on next connect
    strlcpy(devName, name, sizeof devName);
    WiFi.setHostname(devName);
    MDNS.end();
    if (MDNS.begin(devName)) MDNS.addService("http", "tcp", 80);
    Serial.printf("config: device renamed to %s.local\n", devName);
  }
  if (!save()) { err = "saved in RAM only (LittleFS write failed)"; return false; }
  return true;
}
