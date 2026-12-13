// REST API on ESPAsyncWebServer.
//
// Threading: request handlers run in the AsyncTCP task, not in loop(). They never touch
// widgets, the scheduler or the config. They only
//   - read data that is immutable after apiBegin() (widget list + schemas in /widgets.json, registry ids),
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
//   POST /api/event        priority event: {"type":"claude_done"|"alert"|"limit90", ...} (events.cpp)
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
enum CmdType : uint8_t { CMD_DATA, CMD_LEGACY, CMD_CONFIG, CMD_SHOW, CMD_EVENT };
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
// Widget schemas: built once in apiBegin() into /widgets.json on LittleFS (~5 KB that would
// otherwise sit in the heap for good). widgetsJson is only used if the file system is missing.
static const char* WIDGETS_PATH = "/widgets.json";
static bool widgetsInFs = false;
static String widgetsJson;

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
  static const char* const RESET[] = {"unknown", "power-on", "external", "restart", "panic", "interrupt wdt",
                                      "task wdt", "wdt", "deep sleep", "brownout", "sdio", "usb", "jtag",
                                      "efuse", "power glitch", "cpu lockup"};
  int rr = (int)esp_reset_reason();  // why the board last started: "restart" = our heap watchdog / OTA etc.
  d["reset_reason"] = rr >= 0 && rr < (int)(sizeof RESET / sizeof *RESET) ? RESET[rr] : "other";
  // stack headroom (bytes never used) of loop() and of the AsyncTCP task, for sizing them
  d["loop_stack_free"] = uxTaskGetStackHighWaterMark(nullptr);
  static TaskHandle_t tcpTask = xTaskGetHandle("async_tcp");
  if (!tcpTask) tcpTask = xTaskGetHandle("async_tcp");
  if (tcpTask) d["tcp_stack_free"] = uxTaskGetStackHighWaterMark(tcpTask);
  const AudioBeat& ab = audioBeat();  // beat packets from the companion: is music coming in?
  if (ab.updatedMs) {
    JsonObject bt = d["beat"].to<JsonObject>();
    bt["level"] = ab.level;
    bt["packet_ago_ms"] = millis() - ab.updatedMs;
    if (ab.beatMs) bt["beat_ago_ms"] = millis() - ab.beatMs;
  }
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

static bool sameFile(const char* a, const char* b) {
  File fa = LittleFS.open(a, "r"), fb2 = LittleFS.open(b, "r");
  if (!fa || !fb2 || fa.size() != fb2.size()) return false;
  uint8_t x[64], y[64];
  for (size_t n; (n = fa.read(x, sizeof x)) > 0;)
    if (fb2.read(y, n) != n || memcmp(x, y, n) != 0) return false;
  return true;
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
  JsonObject n = param(sys, "name", "text", "Ім'я пристрою");
  n["default"] = "dotto";
  n["max_len"] = 31;
  n["pattern"] = "^[a-z0-9]([a-z0-9-]*[a-z0-9])?$";  // same rule as validName() in config.cpp
  n["hint"] = "Адреса сторінки: <ім'я>.local. Латинські малі літери, цифри й дефіс.";
  n["group"] = "Пристрій";
  // priority events: which ones are shown is set per widget (limits widgets); here only how long
  // (config.cpp normalize() has the same default and limits)
  JsonObject t = param(sys, "event_sec", "number", "Скільки секунд показувати подію");
  t["default"] = 8, t["min"] = 3, t["max"] = 60, t["step"] = 1, t["group"] = "Події";
  t["hint"] = "Які події показувати — у налаштуваннях віджетів лімітів. "
              "Кнопка BOOT на платі (коротке натискання) прибирає подію раніше.";
  if (fsMounted()) {  // written only when it differs (new firmware), compared on the fly
    File f = LittleFS.open("/widgets.tmp", "w");
    if (f) {
      serializeJson(d, f);
      f.close();
      widgetsInFs = sameFile("/widgets.tmp", WIDGETS_PATH) ? LittleFS.remove("/widgets.tmp")
                                                           : LittleFS.rename("/widgets.tmp", WIDGETS_PATH);
      widgetsInFs = widgetsInFs && LittleFS.exists(WIDGETS_PATH);
    }
  }
  if (!widgetsInFs) serializeJson(d, widgetsJson);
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
    if (type == CMD_EVENT && !eventTypeKnown(probe["type"] | "")) {
      sendError(r, 400, "type must be claude_done, alert or limit90");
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

// ================================================================ load guard
// Only ~37 KB of heap is left next to the frame buffer, and every response being sent holds
// its own buffers (a file response several KB). A burst of parallel requests used to run the
// heap dry and abort() inside AsyncTCP (measured: 12 parallel requests -> reboot). So:
//  - files (the page, anything outside /api/) hold a TCP send window of data each: at most
//    FILE_SLOTS of them at once. A slot is released on disconnect, and also expires after
//    SLOT_TTL_MS in case a request ends without that callback, so it can never stay taken;
//  - every request is refused while the heap is already low.
// Refused requests get a small 503 (the page variant reloads itself after a second).
// Thresholds are deliberately high: TCP and Wi-Fi buffers of the requests already admitted are
// allocated later (asynchronously), and lower values (14 KB / 3 KB) crashed under a burst.
static const int FILE_SLOTS = 1;
static const uint32_t SLOT_TTL_MS = 15000;
static const uint32_t MIN_FREE_HEAP = 20 * 1024;
static const uint32_t MIN_BLOCK = 6 * 1024;
static bool slotBusy[FILE_SLOTS];
static uint32_t slotAt[FILE_SLOTS], slotGen[FILE_SLOTS];  // AsyncTCP task only

static void busy(AsyncWebServerRequest* r, bool page) {
  AsyncWebServerResponse* res =
      page ? r->beginResponse(503, "text/html; charset=utf-8",
                              "<meta http-equiv=refresh content=3><body style='background:#070a0e;color:#93a1ae;"
                              "font-family:sans-serif'>Пристрій зайнятий, оновлюю…")
           : r->beginResponse(503, "application/json", "{\"ok\":false,\"error\":\"busy, retry\"}");
  res->addHeader("Retry-After", "1");
  r->send(res);
}

static void loadGuard(AsyncWebServerRequest* r, ArMiddlewareNext next) {
  bool file = !r->url().startsWith("/api/") && r->url() != "/update";
  if (ESP.getFreeHeap() < MIN_FREE_HEAP || heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < MIN_BLOCK)
    return busy(r, file);
  if (file) {
    uint32_t now = millis();
    int s = -1;
    for (int i = 0; i < FILE_SLOTS && s < 0; i++)
      if (!slotBusy[i] || now - slotAt[i] > SLOT_TTL_MS) s = i;
    if (s < 0) return busy(r, true);
    slotBusy[s] = true;
    slotAt[s] = now;
    uint32_t gen = ++slotGen[s];
    r->onDisconnect([s, gen] {
      if (slotGen[s] == gen) slotBusy[s] = false;  // not if the slot expired and was reused
    });
  }
  next();
}

// ================================================================ routes
void apiBegin() {
  if (started) return;
  started = true;
  cmdQueue = xQueueCreate(8, sizeof(Cmd));
  statusLock = xSemaphoreCreateMutex();
  buildWidgetsJson();
  refreshStatus();

  server.addMiddleware(loadGuard);

  server.on("/api/status", HTTP_GET, [](AsyncWebServerRequest* r) {
    char buf[sizeof statusJson];
    xSemaphoreTake(statusLock, portMAX_DELAY);
    memcpy(buf, statusJson, sizeof buf);
    xSemaphoreGive(statusLock);
    r->send(200, "application/json", buf);
  });

  server.on("/api/widgets", HTTP_GET,
            [](AsyncWebServerRequest* r) {
              if (widgetsInFs) return r->send(LittleFS, WIDGETS_PATH, "application/json");
              // straight from the string, no copy per request (heap is tight; widgetsJson never changes)
              r->send(200, "application/json", (const uint8_t*)widgetsJson.c_str(), widgetsJson.length());
            });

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

  server.on(
      "/api/event", HTTP_POST, [](AsyncWebServerRequest* r) { enqueueBody(r, CMD_EVENT, ""); }, nullptr, onBody);

  // Configurator page: firmware/web/ -> /www/index.html.gz via `pio run -t uploadfs` (see web/prepare_fs.py).
  // The handler finds the .gz itself and sends it with Content-Encoding: gzip.
  server.serveStatic("/", LittleFS, "/www/").setDefaultFile("index.html").setCacheControl("no-cache");

  server.onNotFound([](AsyncWebServerRequest* r) {
    if (r->url() == "/" || r->url() == "/index.html") {
      r->send(200, "text/html; charset=utf-8",
              "<meta charset=utf-8><body style='background:#070a0e;color:#c5cfd9;font-family:sans-serif'>"
              "<h2>Dotto</h2><p>Сторінку конфігуратора ще не завантажено (pio run -t uploadfs).</p>"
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
// Last line of defence: a flood of connections can leave the heap so fragmented that the web
// server can no longer allocate anything (largest block ~2 KB) while the rest keeps running.
// Normal idle state is ~36 KB free / ~15 KB largest block. If the heap stays below the low marks
// for HEAP_BAD_SEC in a row, restart: config is on flash, the companion resends data in a minute.
static void heapWatchdog() {
  static const uint32_t HEAP_BAD_SEC = 30;
  static uint32_t badSec = 0;
  bool bad = ESP.getFreeHeap() < 12 * 1024 || heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 4 * 1024;
  badSec = bad ? badSec + 1 : 0;
  if (badSec == 5) Serial.printf("api: heap low (%u free, %u block)\n", (unsigned)ESP.getFreeHeap(),
                                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  if (badSec >= HEAP_BAD_SEC) {
    Serial.println("api: heap has not recovered for 30 s, restarting");
    Serial.flush();
    ESP.restart();
  }
}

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
      case CMD_EVENT:
        ok = eventPost(c.body, c.len, err);  // "failed" here is usually a filter: off / task too short
        break;
    }
    if (!ok) Serial.printf("api: command %d (%s) failed: %s\n", c.type, c.id, err.c_str());
    free(c.body);
  }
  uint32_t now = millis();
  if (now - lastStatus >= 1000) {
    lastStatus = now;
    refreshStatus();
    heapWatchdog();
  }
}
