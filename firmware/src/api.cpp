// REST API on ESPAsyncWebServer.
//
// Threading: request handlers run in the AsyncTCP task, not in loop(). They never touch
// widgets, the scheduler or the config. They only
//   - read data that is immutable after apiBegin() (widget list + schemas, registry ids),
//   - copy the status snapshot under a mutex (loop() refreshes it once per second),
//   - serve files from LittleFS (the config is replaced atomically by rename),
//   - push a Cmd into a FreeRTOS queue; loop() drains it at the start of each pass (apiLoop).
// So a 200 from a write endpoint means "accepted"; the effect shows up within one loop pass.
//
//   GET  /                 configurator (index.html[.gz] from LittleFS)
//   GET  /api/widgets      widget list with settings schemas + system settings schema
//   GET  /api/config       current config (/config.json)
//   PUT  /api/config       replace config (normalized, applied, saved)
//   POST /api/show/{id}    show a widget now
//   POST /api/data/{id}    data for a widget
//   GET  /api/status       device status
//   POST /update           legacy {"providers":[...]} format
#pragma GCC optimize("O2")
#include <ESPAsyncWebServer.h>
#include <LittleFS.h>
#include <WiFi.h>

#include "widget.h"

static AsyncWebServer server(80);
static bool started = false;

// ================================================================ command queue
enum CmdType : uint8_t { CMD_DATA, CMD_LEGACY, CMD_CONFIG, CMD_SHOW };
struct Cmd {
  CmdType type;
  char id[24];
  char* body;  // malloc'ed by the handler, freed by loop()
  size_t len;
};
static QueueHandle_t cmdQueue;

// ================================================================ status snapshot
static SemaphoreHandle_t statusLock;
static char statusJson[768] = "{}";
static String widgetsJson;  // built once in apiBegin(), read-only afterwards

static void refreshStatus() {
  JsonDocument d;
  d["device"] = deviceName();
  d["version"] = FW_VERSION;
  d["uptime_sec"] = millis() / 1000;
  d["ip"] = WiFi.localIP().toString();
  d["rssi"] = WiFi.RSSI();
  d["screen"] = schedulerCurrent();
  JsonObject w = d["widgets"].to<JsonObject>();
  for (int i = 0; i < WIDGET_COUNT; i++) w[WIDGETS[i]->id()]["has_data"] = WIDGETS[i]->visible();
  d["free_heap"] = ESP.getFreeHeap();
  d["max_block"] = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  d["min_free_heap"] = ESP.getMinFreeHeap();
  if (fsMounted()) {
    d["fs_used"] = LittleFS.usedBytes();
    d["fs_total"] = LittleFS.totalBytes();
  }
  char buf[sizeof statusJson];
  serializeJson(d, buf, sizeof buf);
  xSemaphoreTake(statusLock, portMAX_DELAY);
  memcpy(statusJson, buf, sizeof buf);
  xSemaphoreGive(statusLock);
}

static void buildWidgetsJson() {
  JsonDocument d;
  JsonArray arr = d["widgets"].to<JsonArray>();
  for (int i = 0; i < WIDGET_COUNT; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["id"] = WIDGETS[i]->id();
    o["name"] = WIDGETS[i]->name();
    WIDGETS[i]->describe(o["params"].to<JsonArray>());
  }
  JsonArray sys = d["system"].to<JsonArray>();
  param(sys, "name", "text", "Ім'я пристрою (адреса <ім'я>.local)")["default"] = "claude-gauge";
  serializeJson(d, widgetsJson);
}

// ================================================================ helpers
static void sendError(AsyncWebServerRequest* r, int code, const char* msg) {
  JsonDocument d;
  d["ok"] = false;
  d["error"] = msg;
  String out;
  serializeJson(d, out);
  r->send(code, "application/json", out);
}

static void sendOk(AsyncWebServerRequest* r) { r->send(200, "application/json", "{\"ok\":true}"); }

// Collect the request body into r->_tempObject (freed by the library, or stolen below).
static const size_t MAX_BODY = 8192;
static void onBody(AsyncWebServerRequest* r, uint8_t* data, size_t len, size_t index, size_t total) {
  if (index == 0) r->_tempObject = total <= MAX_BODY ? calloc(1, total + 1) : nullptr;
  if (r->_tempObject && index + len <= total) memcpy((char*)r->_tempObject + index, data, len);
}

// Take the body, check it is a JSON object (syntax only) and queue it for loop().
static void enqueueBody(AsyncWebServerRequest* r, CmdType type, const char* id) {
  if (!r->_tempObject) {
    // No body captured: too big, empty, or a form content type the library parsed as params.
    if (r->contentLength() > MAX_BODY) sendError(r, 413, "body too large");
    else if (!r->contentLength()) sendError(r, 400, "empty body");
    else sendError(r, 415, "send Content-Type: application/json");
    return;
  }
  char* body = (char*)r->_tempObject;
  size_t len = r->contentLength();
  {
    JsonDocument probe;
    DeserializationError e = deserializeJson(probe, body, len);
    if (e || !probe.is<JsonObject>()) {
      sendError(r, 400, e ? e.c_str() : "expected a JSON object");
      return;
    }
  }
  Cmd c{type, "", body, len};
  strlcpy(c.id, id, sizeof c.id);
  if (xQueueSend(cmdQueue, &c, 0) != pdTRUE) {
    sendError(r, 503, "busy, retry");
    return;
  }
  r->_tempObject = nullptr;  // ownership moved to the queue
  sendOk(r);
}

// "/api/data/claude" -> "claude"
static String tail(AsyncWebServerRequest* r, const char* prefix) {
  String u = r->url();
  return u.length() > strlen(prefix) ? u.substring(strlen(prefix)) : String();
}

// ================================================================ routes
void apiBegin() {
  if (started) return;
  started = true;
  cmdQueue = xQueueCreate(8, sizeof(Cmd));
  statusLock = xSemaphoreCreateMutex();
  buildWidgetsJson();
  refreshStatus();

  server.on("/api/status", HTTP_GET, [](AsyncWebServerRequest* r) {
    char buf[sizeof statusJson];
    xSemaphoreTake(statusLock, portMAX_DELAY);
    memcpy(buf, statusJson, sizeof buf);
    xSemaphoreGive(statusLock);
    r->send(200, "application/json", buf);
  });

  server.on("/api/widgets", HTTP_GET,
            [](AsyncWebServerRequest* r) { r->send(200, "application/json", widgetsJson); });

  server.on("/api/config", HTTP_GET, [](AsyncWebServerRequest* r) {
    if (!fsMounted() || !LittleFS.exists("/config.json")) return sendError(r, 503, "config not stored");
    r->send(LittleFS, "/config.json", "application/json");
  });

  server.on(
      "/api/config", HTTP_PUT, [](AsyncWebServerRequest* r) { enqueueBody(r, CMD_CONFIG, ""); }, nullptr, onBody);

  server.on(
      "/api/data", HTTP_POST,
      [](AsyncWebServerRequest* r) {
        String id = tail(r, "/api/data/");
        if (!findWidget(id.c_str())) return sendError(r, 404, "unknown widget");
        enqueueBody(r, CMD_DATA, id.c_str());
      },
      nullptr, onBody);

  server.on("/api/show", HTTP_POST, [](AsyncWebServerRequest* r) {
    String id = tail(r, "/api/show/");
    if (!findWidget(id.c_str())) return sendError(r, 404, "unknown widget");
    Cmd c{CMD_SHOW, "", nullptr, 0};
    strlcpy(c.id, id.c_str(), sizeof c.id);
    if (xQueueSend(cmdQueue, &c, 0) != pdTRUE) return sendError(r, 503, "busy, retry");
    sendOk(r);
  });

  server.on(
      "/update", HTTP_POST, [](AsyncWebServerRequest* r) { enqueueBody(r, CMD_LEGACY, ""); }, nullptr, onBody);

  // Configurator page (stage 3 uploads it with `pio run -t uploadfs`); .gz is served automatically.
  server.serveStatic("/", LittleFS, "/www/").setDefaultFile("index.html").setCacheControl("no-cache");

  server.onNotFound([](AsyncWebServerRequest* r) {
    if (r->url() == "/" || r->url() == "/index.html") {
      r->send(200, "text/html; charset=utf-8",
              "<meta charset=utf-8><body style='background:#070a0e;color:#c5cfd9;font-family:sans-serif'>"
              "<h2>Claude Gauge</h2><p>Сторінку конфігуратора ще не завантажено (pio run -t uploadfs).</p>"
              "<p><a style='color:#2ee6f0' href='/api/status'>/api/status</a> · "
              "<a style='color:#2ee6f0' href='/api/widgets'>/api/widgets</a> · "
              "<a style='color:#2ee6f0' href='/api/config'>/api/config</a></p>");
      return;
    }
    sendError(r, 404, "not found");
  });

  server.begin();
  Serial.println("api: HTTP server started");
}

// ================================================================ loop side
void apiLoop() {
  static uint32_t lastStatus = 0;
  if (!started) return;
  Cmd c;
  while (xQueueReceive(cmdQueue, &c, 0) == pdTRUE) {
    String err;
    bool ok = true;
    switch (c.type) {
      case CMD_DATA:
        ok = widgetData(c.id, c.body, c.len, err);
        break;
      case CMD_LEGACY:
        ok = legacyData(c.body, c.len, err) > 0;
        break;
      case CMD_CONFIG:
        ok = configSet(c.body, c.len, err);
        if (ok) Serial.println("api: config applied and saved");
        break;
      case CMD_SHOW:
        ok = schedulerShow(c.id);
        if (!ok) err = "no data to show";
        break;
    }
    if (!ok) Serial.printf("api: command %d (%s) failed: %s\n", c.type, c.id, err.c_str());
    free(c.body);
  }
  uint32_t now = millis();
  if (now - lastStatus >= 1000) {
    lastStatus = now;
    refreshStatus();
  }
}
