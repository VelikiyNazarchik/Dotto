// Network and input: Wi-Fi (WiFiManager portal + own credential storage), mDNS, HTTP API,
// JSON updates and USB Serial commands, BOOT button Wi-Fi reset.
#include <ArduinoJson.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiManager.h>

#include "gauge.h"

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
  drawStatus("Скидання Wi-Fi", "Налаштування стерто", "Перезапуск…", nullptr, 0xFF7A1E);
  wm.resetSettings();
  prefs.begin("gauge", false);
  prefs.clear();
  prefs.end();
  delay(1500);
  ESP.restart();
}

// ================================================================ JSON input
static bool applyJson(const char* json, size_t len, String& err) {
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, json, len);
  if (e) { err = String("json: ") + e.c_str(); return false; }
  JsonArray arr = doc["providers"].as<JsonArray>();
  if (arr.isNull()) { err = "missing 'providers' array"; return false; }

  Provider tmp[MAX_PROVIDERS];
  int n = 0;
  for (JsonObject o : arr) {
    if (n >= MAX_PROVIDERS) break;
    Provider& p = tmp[n];
    strlcpy(p.name, o["name"] | "?", sizeof p.name);
    strlcpy(p.window, o["session_label"] | "5 год", sizeof p.window);
    p.sessionPct = o["session_pct"].is<float>() ? o["session_pct"].as<float>() : -1;
    p.sessionReset = o["session_reset_sec"].is<long>() ? o["session_reset_sec"].as<long>() : -1;
    p.weekPct = o["week_pct"].is<float>() ? o["week_pct"].as<float>() : -1;
    p.weekReset = o["week_reset_sec"].is<long>() ? o["week_reset_sec"].as<long>() : -1;
    n++;
  }
  if (n == 0) { err = "no providers"; return false; }

  String curName = haveData ? String(prov[curProv].name) : String();
  memcpy(prov, tmp, sizeof(Provider) * n);
  provCount = n;
  lastUpdateMs = millis();
  curProv = 0;
  for (int i = 0; i < n; i++)
    if (curName == prov[i].name) curProv = i;  // keep showing the same provider
  if (!haveData) { shownPct = 0; lastRotateMs = millis(); }
  haveData = true;
  return true;
}

// ================================================================ HTTP
static void handleUpdate() {
  if (!server.hasArg("plain")) { server.send(400, "application/json", "{\"ok\":false,\"error\":\"empty body\"}"); return; }
  const String& body = server.arg("plain");
  String err;
  if (applyJson(body.c_str(), body.length(), err)) {
    server.send(200, "application/json", String("{\"ok\":true,\"providers\":") + provCount + "}");
    Serial.printf("HTTP update: %d providers\n", provCount);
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
  d["has_data"] = haveData;
  if (haveData) d["data_age_sec"] = (millis() - lastUpdateMs) / 1000;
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
    if (applyJson(line.c_str(), line.length(), err)) Serial.printf("OK %d providers\n", provCount);
    else Serial.printf("ERR %s\n", err.c_str());
  } else if (line.equalsIgnoreCase("RESET_WIFI")) {
    Serial.println("OK resetting Wi-Fi settings");
    resetWifiAndRestart();
  } else if (line.equalsIgnoreCase("STATUS")) {
    Serial.printf("STATUS v%s wifi=%s(%d) ip=%s rssi=%d saved=%d ssid='%s' portal=%d data=%d age=%lus heap=%u\n",
                  FW_VERSION, WiFi.status() == WL_CONNECTED ? "up" : "down", WiFi.status(),
                  WiFi.localIP().toString().c_str(), WiFi.RSSI(), haveCreds(), savedSsid.c_str(), portalActive,
                  haveData, haveData ? (millis() - lastUpdateMs) / 1000 : 0, ESP.getFreeHeap());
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
      Serial.printf("SCAN '%s' rssi=%d ch=%d\n", WiFi.SSID(i).c_str(), WiFi.RSSI(i), WiFi.channel(i));
    WiFi.scanDelete();
  } else {
    Serial.println("ERR unknown command (send JSON, STATUS or RESET_WIFI)");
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
  drawStatus("Wi-Fi…", "Підключення до мережі");

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  wm.setAPCallback([](WiFiManager*) { drawPortal(); });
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
    drawStatus("Підключено", ssid.c_str(), ("IP " + ip).c_str(), "claude-gauge.local", 0x2EE6F0);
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
