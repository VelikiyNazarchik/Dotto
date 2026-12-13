// Widget interface. A widget is one screen: it describes its settings, takes settings and
// data as JSON, says when it needs a redraw and draws a full frame into the sprite.
// New widget = a class in src/widgets/<name>.h + one line in the registry (src/widgets.cpp).
#pragma once
#include <ArduinoJson.h>

#include "gauge.h"

class Widget {
 public:
  virtual ~Widget() = default;

  virtual const char* id() const = 0;    // stable key: config, /api/data/{id}
  virtual const char* name() const = 0;  // human-readable name for the configurator

  // Settings schema: append one object per parameter, e.g. via param() below:
  //   {key, label, type: number|text|select|multiselect|bool|color, default,
  //    min, max, step (number), max_len, pattern (text), options (select/multiselect), hint}
  // The configurator builds its form from this; nothing on the page is widget-specific.
  virtual void describe(JsonArray params) {}
  // Apply settings. Missing keys must fall back to the defaults from describe().
  virtual void configure(JsonObjectConst cfg) {}
  // External data (POST /api/data/{id}). {"clear":true} should drop the data.
  virtual bool onData(JsonObjectConst data, String& err) {
    err = "widget takes no data";
    return false;
  }
  // false = nothing to show yet; the scheduler skips the widget.
  virtual bool visible() const { return true; }
  // true = stay on screen past its playlist time (e.g. while an air raid alert goes on).
  virtual bool hold() const { return false; }
  // Called when the widget becomes the current screen (before its fade-in).
  virtual void onShow(uint32_t now) {}
  // Advance animations/clocks. Return true when the screen must be redrawn.
  virtual bool tick(uint32_t now) = 0;
  // Draw a complete frame (start with clearFrame()). Helpers from gauge.h draw into `s`.
  virtual void draw(LGFX_Sprite& s) = 0;
};

// Helper for describe(): adds {key, label, type} and returns the object for min/max/default.
inline JsonObject param(JsonArray params, const char* key, const char* type, const char* label) {
  JsonObject p = params.add<JsonObject>();
  p["key"] = key;
  p["type"] = type;
  p["label"] = label;
  return p;
}

// Registry (src/widgets.cpp). Registry order = default playlist order.
extern Widget* const WIDGETS[];
extern const int WIDGET_COUNT;
Widget* findWidget(const char* id);
bool anyWidgetHasData();
bool widgetData(const char* id, const char* json, size_t len, String& err);  // loop() only
int legacyData(const char* json, size_t len, String& err);                    // loop() only

// Scheduler playlist (config.cpp builds it from /config.json).
struct PlaylistEntry {
  Widget* w;
  bool enabled;
  uint32_t durMs;
};
void schedulerSetPlaylist(const PlaylistEntry* entries, int n);
