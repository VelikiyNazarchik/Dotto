// Display smoke test: color fills + centered text.
#include <Arduino.h>
#include "display_config.h"

static LGFX tft;
static LGFX_Sprite spr(&tft);

void setup() {
  Serial.begin(115200);
  tft.init();
  tft.setRotation(0);
  tft.setBrightness(255);
  spr.setColorDepth(16);
  if (!spr.createSprite(240, 240)) Serial.println("sprite alloc failed");
}

void drawFrame(uint16_t bg, const char* label) {
  spr.fillScreen(bg);
  spr.drawCircle(120, 120, 119, TFT_WHITE);       // edge check
  spr.fillCircle(120, 6, 4, TFT_YELLOW);           // "top" marker
  spr.setTextDatum(middle_center);
  spr.setTextColor(TFT_WHITE);
  spr.setFont(&fonts::FreeSansBold18pt7b);
  spr.drawString(label, 120, 105);
  spr.setFont(&fonts::FreeSans9pt7b);
  spr.drawString("Claude Gauge test", 120, 145);
  spr.pushSprite(0, 0);
}

void loop() {
  static const struct { uint16_t c; const char* n; } frames[] = {
      {TFT_RED, "RED"}, {TFT_GREEN, "GREEN"}, {TFT_BLUE, "BLUE"}, {TFT_BLACK, "BLACK"}};
  for (auto& f : frames) {
    drawFrame(f.c, f.n);
    Serial.printf("frame: %s\n", f.n);
    delay(1500);
  }
}
