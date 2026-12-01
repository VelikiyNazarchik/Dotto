# Claude Gauge (tokentach)

Настільний круглий дисплей, що показує ліміти Claude Code і Codex: 5-годинне вікно (велика дуга)
і тижневий ліміт. Залізо: ESP32-C3 SuperMini + круглий GC9A01 1.28" 240x240.

```
firmware/    прошивка (PlatformIO, Arduino, LovyanGFX, WiFiManager)
companion/   програма для ПК (Python): збирає ліміти і шле їх на пристрій раз на 60 с
tools/       генератор шрифтів з кирилицею (DejaVu Sans → VLW)
```

Прошивка (`firmware/`):

| Файл | Що всередині |
|---|---|
| `src/main.cpp` | `setup()` і `loop()` |
| `src/config.cpp` | `/config.json` у LittleFS: читання, нормалізація, застосування, збереження |
| `src/api.cpp` | REST API (ESPAsyncWebServer) і черга команд до `loop()` |
| `src/scheduler.cpp` | плейлист віджетів, переходи з затемненням, системні екрани (очікування, портал) |
| `src/widgets.cpp` | реєстр віджетів |
| `src/widgets/*.h` | самі віджети (`limits.h` — ліміти Claude/Codex) |
| `src/gfx.cpp` | дисплей, шрифти, хелпери тексту, передача кадру, затемнення |
| `src/ring.cpp` | кольори й рендер дуги (градієнт, згладжування, світіння) |
| `src/net.cpp` | Wi-Fi, портал, HTTP, mDNS, JSON, команди USB Serial, кнопка BOOT |
| `include/widget.h` | інтерфейс `Widget` |
| `include/gauge.h` | спільні константи й оголошення |
| `include/display_config.h` | піни й налаштування дисплея |
| `include/fonts_gen.h` | згенеровані шрифти (дані, не редагувати вручну) |

## Розпіновка

| Дисплей | ESP32-C3 |
|---|---|
| VCC | 3.3V |
| GND | GND |
| SCL | GPIO4 |
| SDA | GPIO6 |
| CS  | GPIO7 |
| DC  | GPIO2 |
| RST | GPIO3 |

## Перепрошивка

PlatformIO вже встановлений у `%USERPROFILE%\.platformio`. Плата з'являється як `USB Serial Device (COM5)`.
Якщо номер порту інший, змініть `upload_port`/`monitor_port` у `firmware/platformio.ini`.

```powershell
cd firmware
& "$env:USERPROFILE\.platformio\penv\Scripts\pio.exe" run -e gauge -t upload
```

- Тест дисплея (кольорові заливки + текст): `... run -e display_test -t upload`.
- Якщо заливка не стартує: затисніть **BOOT**, перепідключіть USB, відпустіть BOOT і повторіть команду.
- Збірка лежить у `%USERPROFILE%\.platformio\builds\claude-gauge`, бо лінкер ESP32 не працює
  з кириличним шляхом (`Документи`).
- Шрифти перегенеровуються так: `python tools/make_fonts.py` (потрібен Pillow; береться DejaVu Sans з matplotlib).
- Перепрошивка не стирає збережений Wi-Fi і конфіг.
- Розмітка флешу (`firmware/partitions.csv`): прошивка 2.9 МБ і LittleFS 1 МБ, без OTA.

## Wi-Fi

При першому запуску (або якщо збережена мережа недоступна) пристрій відкриває точку доступу
**Claude-Gauge-Setup**. Підключіться до неї, відкрийте http://192.168.4.1 → *Configure WiFi* →
виберіть домашню мережу 2.4 ГГц → пароль Wi-Fi → *Save*. Портал неблокуючий: дисплей і USB Serial
працюють і під час налаштування. Через 10 хв портал закривається, і пристрій далі пробує збережену мережу.

**Як змінити або скинути Wi-Fi** (будь-який спосіб):
- затисніть кнопку **BOOT** на платі на 5 секунд (під час роботи, не при ввімкненні);
- або надішліть у USB Serial (115200) рядок `RESET_WIFI`.

Налаштування стираються, пристрій перезавантажується і знову відкриває портал.

На SuperMini потужність передавача обмежена до 8.5 dBm. Це відомий обхід поганої антени цих плат:
на повній потужності вони часто не можуть підключитися.

Інші команди Serial: `STATUS` (стан, IP, поточний екран, вільна пам'ять), `SCAN` (видимі мережі), `WIFI_RETRY`,
`PERF` (час рендеру кадру), `DATA <id> <json>` (дані для віджета, `{"clear":true}` — стерти), `SHOW <id>` (показати віджет зараз).

### Нотатки про продуктивність
- Буфер кадру — 16-бітний спрайт 240×236. Дуга займає рядки 2..237, а 240×240 (115 200 Б) не влазить
  у найбільший вільний блок купи на ядрі Arduino 3.x (~114.6 КБ).
- Дуга рендериться з таблиці одного октанта (8-кратна симетрія) зі згладжуванням країв. Під час анімації
  на дисплей передається лише прямокутник, що змінився, тож виходить ~30 кадрів/с.
- Файли прошивки компілюються з `-O2` через `#pragma` у кожному файлі. Глобальний `-O2` збільшує IRAM-код ядра і
  відбирає пам'ять у буфера кадру.

## Протокол пристрою

REST API (`Content-Type: application/json`):

| Запит | Що робить |
|---|---|
| `GET /api/status` | стан: IP, поточний екран, які віджети мають дані, вільна RAM і місце у LittleFS |
| `GET /api/widgets` | список віджетів і схеми їхніх налаштувань |
| `GET /api/config` / `PUT /api/config` | конфіг (`/config.json` у LittleFS): плейлист, тривалість, налаштування віджетів |
| `POST /api/data/{id}` | дані для віджета, напр. `/api/data/claude` з `{"session_pct":41,"session_reset_sec":6300,"week_pct":19,"week_reset_sec":540000}` |
| `POST /api/show/{id}` | показати віджет зараз |

```bash
curl -X POST http://claude-gauge.local/api/show/claude
curl -X PUT http://claude-gauge.local/api/config -H "Content-Type: application/json" \
     -d '{"playlist":[{"id":"claude","enabled":true,"duration":10}]}'
```

Записи відповідають `{"ok":true}`, як тільки команду прийнято; застосовується вона в наступному проході `loop()`.

Старий формат лишився для сумісності: `POST /update` (або той самий JSON одним рядком у USB Serial):

```json
{"providers":[
  {"name":"CLAUDE","session_pct":41,"session_reset_sec":6300,"week_pct":19,"week_reset_sec":540000},
  {"name":"CODEX","session_pct":2,"session_reset_sec":17760,"week_pct":18,"week_reset_sec":453600}
]}
```

Необов'язкове поле `session_label` (за замовчуванням `"5 год"`). `GET /` повертає стан пристрою.
Якщо даних немає понад 10 хвилин, екран приглушується і показує «немає даних · N хв».
Провайдери змінюються кожні 8 с, а відлік до скидання оновлюється щосекунди локально.

## Компаньйон (ПК)

**Звідки беруться дані**
- **Claude**: `GET https://api.anthropic.com/api/oauth/usage` з OAuth-токеном Claude Code
  (`~/.claude/.credentials.json`, заголовок `anthropic-beta: oauth-2025-04-20`). Це той самий ендпоінт,
  який викликає `/usage` у Claude Code 2.1.x (перевірено в бінарнику на цьому ПК). Поля `five_hour` і `seven_day`
  (`utilization`, `resets_at`). Значення звірені з карткою використання в програмі Claude.
  Коли токен закінчується, компаньйон оновлює його через `platform.claude.com/v1/oauth/token`
  і атомарно записує назад у той самий файл, як це робить Claude Code.
  - Десктопна програма Claude зберігає свій токен окремо, тому один раз потрібен логін CLI:
    `claude auth login`. Окремого CLI на цьому ПК немає, тож логін зроблено через бінарник, що йде з
    десктопною програмою: `%LOCALAPPDATA%\Claude-Data\claude_*\claude-code\<версія>\...\claude.exe auth login`.
    Якщо токен відкликано (у лозі `token refresh failed: HTTP 400/401`), повторіть логін.
- **Codex**: остання подія `token_count` з `rate_limits` у `~/.codex/sessions/**/rollout-*.jsonl`
  (primary — 5-годинне вікно, secondary — тиждень). Зараз Codex на цьому ПК не встановлено, тому
  він пропускається, і цей шлях ще не перевірений на реальних даних. Дані оновлюються, лише коли ви користуєтесь Codex.

**Безпека:** на пристрій ідуть тільки назва, відсотки й секунди до скидання. Токени не логуються і не залишають ПК
(окрім запитів до самого Anthropic).

**Як відправляються дані:** `claude-gauge.local` → `fallback_ip` з `companion/config.json` → USB Serial (якщо підключено, потрібен pyserial).

**Встановлення й автозапуск** (venv у `%USERPROFILE%\.claude-gauge`, ярлик у папці Автозавантаження, запуск через `pythonw` без вікна):

```powershell
powershell -ExecutionPolicy Bypass -File companion\install.ps1
```

Зупинити:

```powershell
powershell -ExecutionPolicy Bypass -File companion\stop.ps1
```

Запустити знову (без перевстановлення): двічі клацніть ярлик «Claude Gauge Companion» у `shell:startup` або виконайте `install.ps1` ще раз.

Прибрати автозапуск:

```powershell
powershell -ExecutionPolicy Bypass -File companion\uninstall.ps1
```

Разова перевірка (друкує JSON, нічого не надсилає):

```powershell
python companion\claude_gauge_companion.py --dry-run
```

Лог: `%USERPROFILE%\.claude-gauge\companion.log`.
