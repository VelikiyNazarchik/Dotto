// Network and input: Wi-Fi (WiFiManager portal + own credential storage), mDNS, HTTP API,
// JSON updates and USB Serial commands, BOOT button Wi-Fi reset.
#include <ArduinoJson.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiManager.h>

#include "widget.h"

static WebServer server(80);
static WiFiManager wm;
bool portalActive = false;
static bool mdnsStarted = false;
static String serialBuf;

// ================================================================ Wi-Fi credentials
// Wi-Fi credentials entered in the portal are kept in our own NVS namespace:
// WiFiManager on Arduino-ESP32 3.x does not reliably persist them across reboots.
static Preferences prefs;
static String savedSsid, savedPass;

static void loadCreds() {
  prefs.begin("gauge", true);
  savedSsid = prefs.getString("ssid", "");
  savedPass = prefs.getString("pass", "");
  prefs.end();
}
static void storeCreds() {
  String s = WiFi.SSID(), pw = WiFi.psk();
  if (s.isEmpty() || (s == savedSsid && pw == savedPass)) return;
  prefs.begin("gauge", false);
  prefs.putString("ssid", s);
  prefs.putString("pass", pw);
  prefs.end();
  savedSsid = s;
  savedPass = pw;
  Serial.printf("Saved Wi-Fi credentials for '%s'\n", s.c_str());
}
static bool haveCreds() { return !savedSsid.isEmpty(); }

// SuperMini boards often fail to associate at full TX power (antenna mismatch), and the
// TX power limit only sticks when it is set after WiFi.begin().
static void beginSaved() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(savedSsid.c_str(), savedPass.c_str());
  WiFi.setTxPower(WIFI_POWER_8_5dBm);
}

static bool connectSaved(uint32_t timeoutMs) {
  beginSaved();
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < timeoutMs) {
    pollSerial();
    delay(100);
  }
  Serial.printf("connectSaved: status=%d after %lums\n", WiFi.status(), millis() - t0);
  return WiFi.status() == WL_CONNECTED;
}

static void resetWifiAndRestart() {
  showStatus("Скидання Wi-Fi", "Налаштування стерто", "Перезапуск…", nullptr, 0xFF7A1E);
  wm.resetSettings();
  prefs.begin("gauge", false);
  prefs.clear();
  prefs.end();
  delay(1500);
  ESP.restart();
}

// ================================================================ JSON input
// Data for one widget: {"session_pct":41,...} -> widget `id`.
static bool applyWidgetData(const char* id, const char* json, size_t len, String& err) {
  Widget* w = findWidget(id);
  if (!w) { err = String("unknown widget '") + id + "'"; return false; }
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, json, len);
  if (e) { err = String("json: ") + e.c_str(); return false; }
  if (!doc.is<JsonObject>()) { err = "expected a JSON object"; return false; }
  return w->onData(doc.as<JsonObjectConst>(), err);
}

// Legacy format (POST /update, JSON line on Serial): {"providers":[{"name":"CLAUDE",...}]}
// Each provider goes to the widget whose id is its lowercased name.
static int applyLegacyJson(const char* json, size_t len, String& err) {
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

// ================================================================ HTTP
static void handleUpdate() {
  if (!server.hasArg("plain")) { server.send(400, "application/json", "{\"ok\":false,\"error\":\"empty body\"}"); return; }
  const String& body = server.arg("plain");
  String err;
  int n = applyLegacyJson(body.c_str(), body.length(), err);
  if (n > 0) {
    server.send(200, "application/json", String("{\"ok\":true,\"providers\":") + n + "}");
    Serial.printf("HTTP update: %d providers\n", n);
  } else {
    server.send(400, "application/json", String("{\"ok\":false,\"error\":\"") + err + "\"}");
  }
}

static void handleRoot() {
  JsonDocument d;
  d["device"] = "claude-gauge";
  d["version"] = FW_VERSION;
  d["uptime_sec"] = millis() / 1000;
  d["ip"] = WiFi.localIP().toString();
  d["rssi"] = WiFi.RSSI();
  d["has_data"] = anyWidgetHasData();
  d["screen"] = schedulerCurrent();
  d["free_heap"] = ESP.getFreeHeap();
  String out;
  serializeJson(d, out);
  server.send(200, "application/json", out);
}

// Started only once the station is connected: while the setup portal runs,
// WiFiManager owns port 80 and our server would shadow its pages.
static void startNetServices() {
  static bool httpStarted = false;
  if (!httpStarted) {
    server.on("/", HTTP_GET, handleRoot);
    server.on("/update", HTTP_POST, handleUpdate);
    server.onNotFound([] { server.send(404, "text/plain", "not found"); });
    server.begin();
    httpStarted = true;
  }
  if (!mdnsStarted && MDNS.begin(HOSTNAME)) {
    MDNS.addService("http", "tcp", 80);
    mdnsStarted = true;
  }
}

// ================================================================ USB Serial
static void handleSerialLine(String& line) {
  line.trim();
  if (line.isEmpty()) return;
  if (line.startsWith("{")) {
    String err;
    int n = applyLegacyJson(line.c_str(), line.length(), err);
    if (n > 0) Serial.printf("OK %d providers\n", n);
    else Serial.printf("ERR %s\n", err.c_str());
  } else if (line.startsWith("DATA ")) {  // DATA <id> <json>
    int sp = line.indexOf(' ', 5);
    String id = line.substring(5, sp < 0 ? line.length() : sp), err;
    const char* json = sp < 0 ? "" : line.c_str() + sp + 1;
    if (applyWidgetData(id.c_str(), json, strlen(json), err)) Serial.printf("OK %s\n", id.c_str());
    else Serial.printf("ERR %s\n", err.c_str());
  } else if (line.startsWith("SHOW ")) {
    String id = line.substring(5);
    if (schedulerShow(id.c_str())) Serial.printf("OK showing %s\n", id.c_str());
    else Serial.printf("ERR cannot show '%s' (unknown or no data)\n", id.c_str());
  } else if (line.equalsIgnoreCase("RESET_WIFI")) {
    Serial.println("OK resetting Wi-Fi settings");
    resetWifiAndRestart();
  } else if (line.equalsIgnoreCase("STATUS")) {
    Serial.printf("STATUS v%s wifi=%s(%d) ip=%s rssi=%d saved=%d ssid='%s' portal=%d data=%d screen=%s heap=%u "
                  "maxblock=%u\n",
                  FW_VERSION, WiFi.status() == WL_CONNECTED ? "up" : "down", WiFi.status(),
                  WiFi.localIP().toString().c_str(), WiFi.RSSI(), haveCreds(), savedSsid.c_str(), portalActive,
                  anyWidgetHasData(), schedulerCurrent(), (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  } else if (line.equalsIgnoreCase("PERF")) {
    Serial.printf("PERF render=%luus (gauge=%luus ring=%luus) push=%luus sprite=%s bootHeap=%lu bootLargest=%lu\n",
                  statRenderUs, statGaugeUs, statRingUs, statPushUs, spr16 ? "16bit" : "8bit", bootFreeHeap,
                  bootLargestBlock);
  } else if (line.equalsIgnoreCase("WIFI_RETRY")) {
    if (portalActive) { wm.stopConfigPortal(); portalActive = false; }
    bool ok = connectSaved(20000);
    Serial.printf("WIFI_RETRY %s ip=%s\n", ok ? "ok" : "fail", WiFi.localIP().toString().c_str());
    if (ok) startNetServices();
  } else if (line.equalsIgnoreCase("SCAN")) {
    int n = WiFi.scanNetworks();
    for (int i = 0; i < n; i++)
      Serial.printf("SCAN '%s' rssi=%d ch=%d\n", WiFi.SSID(i).c_str(), (int)WiFi.RSSI(i), (int)WiFi.channel(i));
    WiFi.scanDelete();
  } else {
    Serial.println("ERR unknown command (JSON, DATA <id> <json>, SHOW <id>, STATUS, PERF, SCAN, RESET_WIFI)");
  }
}

void pollSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      handleSerialLine(serialBuf);
      serialBuf = "";
    } else if (serialBuf.length() < 4096) {
      serialBuf += c;
    }
  }
}

static void pollBootButton() {
  static uint32_t pressedAt = 0;
  if (digitalRead(BOOT_BTN) == LOW) {
    if (!pressedAt) pressedAt = millis();
    if (millis() - pressedAt > 5000) resetWifiAndRestart();
  } else {
    pressedAt = 0;
  }
}

// ================================================================ setup / loop hooks
void netSetup() {
  pinMode(BOOT_BTN, INPUT_PULLUP);
  showStatus("Wi-Fi…", "Підключення до мережі");

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  wm.setConfigPortalBlocking(false);  // keep loop() (USB Serial, display) running during setup
  wm.setConfigPortalTimeout(600);     // close the portal after 10 min, then retry saved Wi-Fi
  wm.setCleanConnect(true);           // drop any pending STA attempt before trying new credentials
  wm.setConnectTimeout(25);
  wm.setConnectRetries(2);
  wm.setTitle("Claude Gauge");
  wm.setHostname(HOSTNAME);

  bool ok = false;
  loadCreds();
  if (haveCreds()) {
    ok = connectSaved(20000);
    if (!ok) { delay(500); ok = connectSaved(20000); }
  }
  if (ok) {
    startNetServices();
    String ip = WiFi.localIP().toString();
    String ssid = "Wi-Fi: " + WiFi.SSID();
    Serial.printf("Wi-Fi connected to %s, IP %s, RSSI %d\n", WiFi.SSID().c_str(), ip.c_str(), WiFi.RSSI());
    showStatus("Підключено", ssid.c_str(), ("IP " + ip).c_str(), "claude-gauge.local", 0x2EE6F0);
    delay(2500);
  } else {
    Serial.println("Wi-Fi not connected; starting setup portal " + String(AP_NAME));
    wm.startConfigPortal(AP_NAME);
    WiFi.setTxPower(WIFI_POWER_8_5dBm);  // the SuperMini AP is unreliable at full power too
    portalActive = true;
  }
}

void netLoop() {
  static uint32_t lastWifiTry = 0;
  static bool wasUp = false;
  uint32_t now = millis();

  pollSerial();
  pollBootButton();
  server.handleClient();

  if (portalActive) {
    if (wm.process()) {  // credentials entered and connected
      portalActive = false;
      WiFi.setTxPower(WIFI_POWER_8_5dBm);
      Serial.println("Portal: Wi-Fi configured");
    } else if (!wm.getConfigPortalActive()) {
      portalActive = false;  // portal timed out; fall back to retrying saved Wi-Fi
      Serial.println("Portal closed (timeout)");
      if (haveCreds()) beginSaved();
      lastWifiTry = now;
    }
  }

  bool up = WiFi.status() == WL_CONNECTED;
  if (up && !wasUp) {
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    startNetServices();
    storeCreds();
    Serial.printf("Wi-Fi up, IP %s\n", WiFi.localIP().toString().c_str());
  }
  if (!up && !portalActive && haveCreds() && now - lastWifiTry > 30000) {
    lastWifiTry = now;
    beginSaved();
  }
  wasUp = up;
}
