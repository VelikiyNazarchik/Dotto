"""Air raid alerts for the air_alert widget.

The region is whatever is chosen in the widget's settings on the device (read from its
/api/config); nothing is fetched while the widget is switched off.

Sources:
  - alerts.in.ua with a token (free, request it at https://alerts.in.ua/api-request; entered on the
    settings page, stays in config.json, never sent to the device): level red / yellow, threats
    (ballistics, drones...), alerts in single districts / communities.
  - ubilling.net.ua/aerialalerts without a token: oblast alert yes / no only.
Every 20 s (alerts.in.ua allows 8-10 requests a minute per IP; If-Modified-Since keeps it cheap).

To the device: {"region","state","level","since_sec","threat","areas","oblasts","levels","raions"}, see
firmware/src/widgets/air_alert.h. Sent when something changes and every minute anyway.
"raions": one mark per district of the region, in the order of raions.json (tools/make_oblasts.py):
  R / Y  the whole district, red / yellow    r / y  only a community or town in it    .  quiet
"""
from __future__ import annotations

import json
import logging
import threading
import time
import urllib.error
import urllib.request
from datetime import datetime
from pathlib import Path

log = logging.getLogger("dotto")

USER_AGENT = "dotto-companion/1.0"
POLL_SEC = 20
KEEPALIVE_SEC = 60        # the device shows "no data" after 3 min without anything
STANDING_SEC = 7 * 86400  # older alerts (occupied areas, alert since 2022) don't count for the country
ALERTS_URL = "https://api.alerts.in.ua/v1/alerts/active.json"
HISTORY_URL = "https://api.alerts.in.ua/v1/regions/{uid}/alerts/month_ago.json"
UBILLING_URL = "https://ubilling.net.ua/aerialalerts/"

# alerts.in.ua location uid -> (alerts.in.ua title, ubilling key)
REGIONS = {
    "31": ("м. Київ", "м. Київ"),
    "14": ("Київська область", "Київська область"),
    "4": ("Вінницька область", "Вінницька область"),
    "8": ("Волинська область", "Волинська область"),
    "9": ("Дніпропетровська область", "Дніпропетровська область"),
    "28": ("Донецька область", "Донецька область"),
    "10": ("Житомирська область", "Житомирська область"),
    "11": ("Закарпатська область", "Закарпатська область"),
    "12": ("Запорізька область", "Запорізька область"),
    "13": ("Івано-Франківська область", "Івано-Франківська область"),
    "15": ("Кіровоградська область", "Кіровоградська область"),
    "16": ("Луганська область", "Луганська область"),
    "27": ("Львівська область", "Львівська область"),
    "17": ("Миколаївська область", "Миколаївська область"),
    "18": ("Одеська область", "Одеська область"),
    "19": ("Полтавська область", "Полтавська область"),
    "5": ("Рівненська область", "Рівненська область"),
    "20": ("Сумська область", "Сумська область"),
    "21": ("Тернопільська область", "Тернопільська область"),
    "22": ("Харківська область", "Харківська область"),
    "23": ("Херсонська область", "Херсонська область"),
    "3": ("Хмельницька область", "Хмельницька область"),
    "24": ("Черкаська область", "Черкаська область"),
    "26": ("Чернівецька область", "Чернівецька область"),
    "25": ("Чернігівська область", "Чернігівська область"),
    "29": ("Автономна Республіка Крим", None),
    "30": ("м. Севастополь", "Севастополь"),
}
# most dangerous first; the first two found go to the screen
THREATS = [
    ("ballistic_missiles", "Балістика"),
    ("cruise_missiles", "Крилаті ракети"),
    ("unspecified_missiles", "Ракети"),
    ("guided_aerial_bombs", "КАБи"),
    ("mig31k_departure", "Зліт МіГ-31К"),
    ("strategic_aircraft_activity", "Стратегічна авіація"),
    ("tactic_aircraft_activity", "Тактична авіація"),
    ("drones", "Дрони"),
    ("air_defense", "Працює ППО"),
]


# `python dotto_companion.py --alerts-demo`: what each state looks like on the screen
DEMO = [
    ("червона тривога", {"state": "full", "level": "red", "levels": True, "since_sec": 754,
                         "threat": "Балістика, Дрони", "areas": "", "oblasts": 12}),
    ("жовта тривога", {"state": "full", "level": "yellow", "levels": True, "since_sec": 4300,
                       "threat": "Дрони", "areas": "", "oblasts": 9}),
    ("тривога в частині області", {"state": "partial", "level": "red", "levels": True, "since_sec": 300,
                                   "threat": "Крилаті ракети", "areas": "Бучанський, Броварський, Обухівський",
                                   "oblasts": 6}),
    ("тривога без токена (рівень невідомий)", {"state": "full", "level": "", "levels": False, "since_sec": 95,
                                              "threat": "", "areas": "", "oblasts": 14}),
    ("тривоги немає", {"state": "none", "level": "", "levels": True, "since_sec": 3 * 3600 + 1200,
                       "threat": "", "areas": "", "oblasts": 4}),
]


# alerts.in.ua: location_oblast_uid of district / community alerts holds the district's own uid,
# not the oblast's, so alerts are matched to regions by the oblast title
TITLES = {title: uid for uid, (title, _) in REGIONS.items()}


def _region_of(a: dict) -> str | None:
    return TITLES.get(a.get("location_oblast")) or TITLES.get(a.get("location_title"))


_DISTRICTS: dict | None = None
_MARK_RANK = ".yrYR"  # a whole district beats a community in it, red beats yellow


def _norm(name: str | None) -> str:
    n = (name or "").replace(" район", "").strip().lower()
    return n.replace("ʼ", "").replace("’", "").replace("'", "").replace("`", "")


def _district_marks(region: str, alerts: list) -> str:
    global _DISTRICTS
    if _DISTRICTS is None:
        try:
            _DISTRICTS = json.loads(Path(__file__).with_name("raions.json").read_text(encoding="utf-8"))
        except (OSError, ValueError) as e:
            log.warning("alerts: raions.json unreadable (%s); districts won't light up", e)
            _DISTRICTS = {}
    info = _DISTRICTS.get(region)
    if not info:
        return ""
    index = {_norm(n): i for i, n in enumerate(info["raions"])}
    towns = {_norm(k): v for k, v in info["towns"].items()}
    marks = ["."] * len(info["raions"])
    for a in alerts:
        whole = a.get("location_type") == "raion"
        if whole:
            name = a.get("location_title")
        else:  # community: its district is given; a city alert has none, look the town up
            town = (a.get("location_title") or "").removeprefix("м. ")
            name = a.get("location_raion") or towns.get(_norm(town))
        i = index.get(_norm(name))
        if i is None:
            log.debug("alerts: no district for %r in region %s", a.get("location_title"), region)
            continue
        m = "R" if (a.get("alert_level") or "red") == "red" else "Y"
        m = m if whole else m.lower()
        if _MARK_RANK.index(m) > _MARK_RANK.index(marks[i]):
            marks[i] = m
    if alerts and all(m == "." for m in marks):  # none matched: "unknown" (dim map), not "all quiet"
        return ""
    return "".join(marks)


class TokenRejected(Exception):
    pass


def _ts(iso: str | None) -> float | None:
    if not iso:
        return None
    try:
        return datetime.fromisoformat(iso.replace("Z", "+00:00")).timestamp()
    except ValueError:
        return None


def _get(url: str, headers: dict | None = None, timeout=15):
    """(status, body bytes, headers); 304 comes back as a status, not an exception."""
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT, **(headers or {})})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, r.read(), r.headers
    except urllib.error.HTTPError as e:
        if e.code == 304:
            return 304, b"", e.headers
        if e.code in (401, 403):
            raise TokenRejected(f"HTTP {e.code}") from None
        raise


def _short_area(a: dict) -> str:
    t = (a.get("location_title") or "").strip()
    for suffix, short in ((" район", ""), (" територіальна громада", " ТГ"), (" міська громада", " ТГ"),
                          (" громада", " ТГ")):
        if t.endswith(suffix):
            return t[: -len(suffix)] + short
    return t


def _threats(alerts: list, level: str) -> str:
    """Named threats; often the source lists none. Yellow is by definition the drone level, so
    then "Дрони"; red without details stays just the level (missiles, aviation, bombs...)."""
    found = {t.get("threat_type") for a in alerts for t in (a.get("threats") or [])}
    names = [name for key, name in THREATS if key in found]
    if not names and level == "yellow":
        names = ["Дрони"]
    return ", ".join(names[:2])


def _fit_utf8(s: str, limit: int) -> str:
    """At most `limit` UTF-8 bytes, cut at a comma (the device buffer is 160 bytes)."""
    while len(s.encode()) > limit and ", " in s:
        s = s.rsplit(", ", 1)[0]
    return s if len(s.encode()) <= limit else s.encode()[:limit].decode(errors="ignore")


class AlertsClient:
    """Fetches the alerts; no device here, so `python dotto_companion.py --alerts` can use it too."""

    def __init__(self, cfg: dict):
        self.cfg = cfg
        self.cache = None              # alerts.in.ua: last list + Last-Modified
        self.last_modified = None
        self.ended: dict[str, float] = {}      # region -> when we saw its alert end
        self.was_alert: dict[str, bool] = {}
        self.history_tried: dict[str, float] = {}
        self.token_off_until = 0.0
        self.source = ""

    @property
    def token(self) -> str:
        return (self.cfg.get("alerts_token") or "").strip()

    def fetch(self, region: str) -> dict | None:
        data = None
        if self.token and time.time() >= self.token_off_until:
            try:
                data = self._alerts_in_ua(region)
                self.source = "alerts.in.ua"
            except TokenRejected as e:
                log.warning("alerts: alerts.in.ua did not take the token (%s); using ubilling, retry in 10 min", e)
                self.token_off_until = time.time() + 600
            except Exception as e:  # noqa: BLE001
                log.info("alerts: alerts.in.ua failed (%s: %s); using ubilling this time", type(e).__name__, e)
        if data is None:
            data = self._ubilling(region)
            self.source = "ubilling"
        if data is None:
            return None
        alert = data["state"] != "none"
        if self.was_alert.get(region) and not alert:
            self.ended[region] = time.time()
        self.was_alert[region] = alert
        if not alert and data["since_sec"] < 0 and region in self.ended:
            data["since_sec"] = int(time.time() - self.ended[region])
        return {"region": region, **data}

    # ------------------------------------------------------------------ alerts.in.ua
    def _alerts_in_ua(self, region: str) -> dict:
        headers = {"Authorization": f"Bearer {self.token}"}
        if self.last_modified and self.cache is not None:
            headers["If-Modified-Since"] = self.last_modified
        status, body, h = _get(ALERTS_URL, headers)
        if status != 304:
            self.cache = [a for a in json.loads(body.decode("utf-8")).get("alerts", [])
                          if a.get("alert_type") == "air_raid" and not a.get("finished_at")]
            self.last_modified = h.get("Last-Modified")
        alerts, now = self.cache, time.time()

        oblasts = {_region_of(a) for a in alerts
                   if _region_of(a) and now - (_ts(a.get("started_at")) or now) < STANDING_SEC}
        title = REGIONS[region][0]
        mine = [a for a in alerts if _region_of(a) == region]
        full = [a for a in mine if a.get("location_title") == title]  # the whole oblast / city
        part = [a for a in mine if a not in full]
        out = {"oblasts": len(oblasts), "levels": True, "threat": "", "areas": "", "since_sec": -1, "raions": ""}
        if full:
            a = full[0]
            level = a.get("alert_level") or "red"
            out.update(state="full", level=level, threat=_threats(full, level))
            n = len(_district_marks(region, []))
            out["raions"] = ("R" if level == "red" else "Y") * n
            started = _ts(a.get("started_at"))
        elif part:
            red = any((a.get("alert_level") or "red") == "red" for a in part)
            # red districts first, then the newest (long-standing frontline ones last)
            part.sort(key=lambda a: ((a.get("alert_level") or "red") != "red", -(_ts(a.get("started_at")) or 0)))
            names = list(dict.fromkeys(_short_area(a) for a in part if _short_area(a)))
            out.update(state="partial", level="red" if red else "yellow", threat=_threats(part, "red" if red else "yellow"),
                       areas=_fit_utf8(", ".join(names), 150), raions=_district_marks(region, part))
            # frontline communities can be under alert for months: the time is of the current wave
            starts = [_ts(a.get("started_at")) or now for a in part]
            fresh = [t for t in starts if now - t < STANDING_SEC]
            started = min(fresh or starts)
        else:
            out.update(state="none", level="")
            started = self._last_end(region)
        if started:
            out["since_sec"] = max(0, int(now - started))
        return out

    def _last_end(self, region: str) -> float | None:
        """When the last alert of the region ended: seen by us, else once from the history (its own
        limit is 2 requests a minute, so at most once per region per 10 min)."""
        if region in self.ended:
            return self.ended[region]
        if time.time() - self.history_tried.get(region, 0) < 600:
            return None
        self.history_tried[region] = time.time()
        try:
            _, body, _ = _get(HISTORY_URL.format(uid=region), {"Authorization": f"Bearer {self.token}"})
            ends = [_ts(a.get("finished_at")) for a in json.loads(body.decode("utf-8")).get("alerts", [])
                    if a.get("alert_type") == "air_raid" and a.get("location_title") == REGIONS[region][0]]
            ends = [e for e in ends if e]
            if ends:
                self.ended[region] = max(ends)
                return self.ended[region]
        except Exception as e:  # noqa: BLE001
            log.debug("alerts: history for %s failed: %s", region, e)
        return None

    # ------------------------------------------------------------------ ubilling
    def _ubilling(self, region: str) -> dict | None:
        key = REGIONS.get(region, (None, None))[1]
        if not key:
            return None  # not in this source: the device shows "no data" rather than a wrong "quiet"
        _, body, _ = _get(UBILLING_URL)
        d = json.loads(body.decode("utf-8"))
        if not isinstance(d, dict) or not isinstance(d.get("states"), dict):
            raise ValueError("ubilling: unexpected answer")
        states, cached = d["states"], d.get("cachedat", "")

        def ago(s):  # both times are Kyiv local time from the same server: the difference is right
            try:
                return (datetime.fromisoformat(cached) - datetime.fromisoformat(s)).total_seconds()
            except (TypeError, ValueError):
                return None

        oblasts = sum(1 for k, v in states.items() if v.get("alertnow") and (ago(v.get("changed")) or 0) < STANDING_SEC
                      and k in {u for _, u in REGIONS.values()})
        st = states.get(key)
        if st is None:
            return None
        since = ago(st.get("changed"))
        alert = bool(st.get("alertnow"))
        if not alert and since == 0:  # "changed" = time of the cache for regions without an alert
            since = None
        return {"state": "full" if alert else "none", "level": "", "levels": False, "threat": "", "areas": "",
                "oblasts": oblasts, "since_sec": int(since) if since is not None and since >= 0 else -1}


def check_token(token: str) -> str:
    """For the settings page test button."""
    try:
        status, body, _ = _get(ALERTS_URL, {"Authorization": f"Bearer {token}"})
        n = len({_region_of(a) for a in json.loads(body.decode("utf-8")).get("alerts", [])
                 if a.get("alert_type") == "air_raid" and _region_of(a)})
        return f"працює (тривога зараз у {n} регіонах, разом з окупованими)"
    except TokenRejected as e:
        return f"не працює: токен не прийнято ({e})"
    except Exception as e:  # noqa: BLE001
        return f"не працює: {type(e).__name__}: {e}"


class AlertsWatcher(threading.Thread):
    def __init__(self, dev, cfg: dict):
        """dev: Device (get_json for the widget settings, post_widget for the data)."""
        super().__init__(name="alerts", daemon=True)
        self.dev, self.client = dev, AlertsClient(cfg)
        self.last_key, self.last_sent, self.region = None, 0.0, None
        self.fails = 0

    def _region(self) -> str | None:
        """Region chosen on the device, None if the widget is off (or the firmware has none)."""
        conf = self.dev.get_json("/api/config")
        for e in conf.get("playlist", []):
            if e.get("id") == "air_alert" and e.get("enabled"):
                r = str((e.get("cfg") or {}).get("region") or "31")
                return r if r in REGIONS else "31"
        return None

    def run(self):
        log.info("alerts: watching (alerts.in.ua %s)", "with token" if self.client.token else "no token, ubilling")
        while True:
            pause = POLL_SEC
            try:
                region = self._region()
                if region is None:
                    pause = 60
                else:
                    self._tick(region)
                self.fails = 0
            except Exception as e:  # noqa: BLE001
                self.fails += 1
                if self.fails in (1, 30):
                    log.warning("alerts: %s: %s", type(e).__name__, e)
            time.sleep(pause)

    def _tick(self, region: str):
        data = self.client.fetch(region)
        if data is None:
            return
        key = json.dumps({k: v for k, v in data.items() if k != "since_sec"}, sort_keys=True)
        now = time.time()
        if key == self.last_key and now - self.last_sent < KEEPALIVE_SEC:
            return
        self.dev.post_widget("air_alert", data)
        if key != self.last_key:
            log.info("alerts: %s: %s %s%s (%s)", REGIONS[region][0], data["state"], data.get("level") or "",
                     f" · {data['threat']}" if data.get("threat") else "", self.client.source)
        self.last_key, self.last_sent = key, now
