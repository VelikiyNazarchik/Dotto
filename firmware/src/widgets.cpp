// Widget registry. To add a widget: write src/widgets/<name>.h, include it here and add
// one line to WIDGETS. It then appears in the playlist, the API and the configurator.
#pragma GCC optimize("O2")
#include "widget.h"
#include "widgets/limits.h"

Widget* const WIDGETS[] = {
    new LimitsWidget("claude", "Ліміти Claude", "CLAUDE"),
    new LimitsWidget("codex", "Ліміти Codex", "CODEX"),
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
