"""Dotto companion: collects Claude Code / Codex usage limits and pushes them
to the ESP32 display every 60 s (HTTP to dotto.local, fallback IP, or USB Serial).
Also sends what is playing (Windows media controls) to the music_eyes widget, see sources/music.py,
and air raid alerts for the region chosen in the air_alert widget, see sources/alerts.py.

Only percentages and seconds-until-reset ever leave this PC for the device.
OAuth tokens are read locally, used only against Anthropic's own API, and never logged.

    pythonw dotto_companion.py            # run forever (background)
    python  dotto_companion.py --once     # one cycle, print the payload
    python  dotto_companion.py --dry-run  # collect + print, do not send
    python  dotto_companion.py --music    # print what is playing + its mood, do not send
    python  dotto_companion.py --alerts 31  # print the alert data for a region (uid), do not send
    python  dotto_companion.py --alerts-demo  # show every alert state on the device, then the real one
"""
from __future__ import annotations

import argparse
import json
import logging
import logging.handlers
import os
import socket
import sys
import tempfile
import time
import urllib.error
import urllib.request
from datetime import datetime, timezone
from pathlib import Path

HOME = Path.home()
# Not %LOCALAPPDATA%: writes there from packaged (MSIX) apps get silently redirected.
APP_DIR = HOME / ".dotto"
CONFIG_PATH = Path(__file__).with_name("config.json")

DEFAULT_CONFIG = {
    "host": "dotto.local",
    "fallback_ip": "",
    "serial_port": "auto",        # "auto" (find ESP32-C3 by USB id), "COM5", or "" to disable
    "interval_sec": 60,
    "claude_credentials": str(HOME / ".claude" / ".credentials.json"),
    "codex_home": str(Path(os.environ.get("CODEX_HOME", HOME / ".codex"))),
    "enable_claude": True,
    "enable_codex": True,
    "enable_music": True,         # now playing -> music_eyes widget (needs the winrt packages)
    "music_interval_sec": 10,     # the device counts the position itself; changes go out at once
    "gemini_api_key": "",         # mood from lyrics (aistudio.google.com/apikey); empty = Ollama only
    "gemini_model": "gemini-flash-lite-latest",
    "ollama_model": "gemma3:4b",  # local fallback when Gemini's quota runs out (ollama.com)
    "ollama_url": "http://localhost:11434",
    "music_moods": {},            # your own: {"Artist — Title": "sad", "Artist": "happy"}
    "settings_port": 47864,       # settings page http://localhost:47864 (this PC only)
    "music_beat": True,           # eyes react to the beat: speaker audio analysed here, levels via UDP
    "enable_alerts": True,        # air raid alerts -> air_alert widget (only while it is switched on)
    "alerts_token": "",           # alerts.in.ua token (alerts.in.ua/api-request): red/yellow level, threats
}

# Values below were taken from the Claude Code 2.1.x binary on this machine (see README).
USAGE_URL = "https://api.anthropic.com/api/oauth/usage"
TOKEN_URL = "https://platform.claude.com/v1/oauth/token"
CLIENT_ID = "9d1c250a-e61b-44d9-88ed-5944d1962f5e"
OAUTH_BETA = "oauth-2025-04-20"
USER_AGENT = "dotto-companion/1.0"
ESP_USB_VID = 0x303A
SINGLE_INSTANCE_PORT = 47863

log = logging.getLogger("dotto")


# ----------------------------------------------------------------------------- helpers
def load_config() -> dict:
    cfg = dict(DEFAULT_CONFIG)
    if CONFIG_PATH.exists():
        try:
            cfg.update(json.loads(CONFIG_PATH.read_text(encoding="utf-8")))
        except Exception as e:  # noqa: BLE001
            log.warning("config.json unreadable (%s); using defaults", e)
    return cfg


def http_json(url: str, method="GET", headers=None, body=None, timeout=15):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(url, data=data, method=method)
    req.add_header("User-Agent", USER_AGENT)
    if data is not None:
        req.add_header("Content-Type", "application/json")
    for k, v in (headers or {}).items():
        req.add_header(k, v)
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.status, json.loads(r.read().decode() or "null")


def secs_until(iso_or_epoch) -> int | None:
    if iso_or_epoch is None:
        return None
    try:
        if isinstance(iso_or_epoch, (int, float)):
            ts = float(iso_or_epoch)
            if ts > 1e12:
                ts /= 1000
        else:
            ts = datetime.fromisoformat(str(iso_or_epoch).replace("Z", "+00:00")).timestamp()
    except ValueError:
        return None
    return max(0, int(ts - time.time()))


# ----------------------------------------------------------------------------- Claude
class ClaudeSource:
    """5-hour and weekly limits, same endpoint Claude Code's /usage uses."""

    def __init__(self, cred_path: str):
        self.path = Path(cred_path)

    def _read(self) -> dict:
        return json.loads(self.path.read_text(encoding="utf-8"))

    def _write(self, data: dict):
        # Atomic replace so Claude Code never sees a half-written file.
        fd, tmp = tempfile.mkstemp(dir=self.path.parent, prefix=".cred-", suffix=".tmp")
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            json.dump(data, f)
        os.replace(tmp, self.path)

    def _refresh(self, stale_access: str) -> str | None:
        data = self._read()
        oauth = data.get("claudeAiOauth", {})
        if oauth.get("accessToken") != stale_access and oauth.get("expiresAt", 0) / 1000 > time.time() + 60:
            return oauth["accessToken"]  # Claude Code refreshed it meanwhile
        rt = oauth.get("refreshToken")
        if not rt:
            log.warning("Claude: no refresh token; run `claude` and /login")
            return None
        try:
            status, tok = http_json(TOKEN_URL, "POST", body={
                "grant_type": "refresh_token", "refresh_token": rt, "client_id": CLIENT_ID})
        except urllib.error.HTTPError as e:
            log.warning("Claude: token refresh failed: HTTP %s", e.code)
            return None
        oauth["accessToken"] = tok["access_token"]
        if tok.get("refresh_token"):
            oauth["refreshToken"] = tok["refresh_token"]
        if tok.get("expires_in"):
            oauth["expiresAt"] = int((time.time() + int(tok["expires_in"])) * 1000)
        data["claudeAiOauth"] = oauth
        self._write(data)
        log.info("Claude: access token refreshed")
        return oauth["accessToken"]

    def _usage(self, token: str) -> dict:
        _, body = http_json(USAGE_URL, headers={
            "Authorization": f"Bearer {token}", "anthropic-beta": OAUTH_BETA})
        return body

    def fetch(self) -> dict | None:
        if not self.path.exists():
            log.info("Claude: %s not found (log in with Claude Code CLI)", self.path)
            return None
        oauth = self._read().get("claudeAiOauth") or {}
        token = oauth.get("accessToken")
        if not token:
            return None
        if oauth.get("expiresAt", 0) / 1000 < time.time() + 60:
            token = self._refresh(token)
            if not token:
                return None
        try:
            u = self._usage(token)
        except urllib.error.HTTPError as e:
            if e.code != 401:
                log.warning("Claude: usage HTTP %s", e.code)
                return None
            token = self._refresh(token)
            if not token:
                return None
            u = self._usage(token)
        five, week = u.get("five_hour") or {}, u.get("seven_day") or {}
        return {
            "name": "CLAUDE",
            "session_label": "5 год",
            "session_pct": _pct(five.get("utilization")),
            "session_reset_sec": secs_until(five.get("resets_at")),
            "week_pct": _pct(week.get("utilization")),
            "week_reset_sec": secs_until(week.get("resets_at")),
        }


def _pct(v):
    return None if v is None else round(float(v), 1)


# ----------------------------------------------------------------------------- Codex
class CodexSource:
    """Codex CLI writes its latest rate-limit snapshot into session rollout files
    (~/.codex/sessions/YYYY/MM/DD/rollout-*.jsonl, events of type "token_count")."""

    def __init__(self, codex_home: str):
        self.home = Path(codex_home)

    def fetch(self) -> dict | None:
        sessions = self.home / "sessions"
        if not sessions.is_dir():
            return None
        files = sorted(sessions.rglob("rollout-*.jsonl"), key=lambda p: p.stat().st_mtime, reverse=True)
        for f in files[:10]:
            snap = self._last_snapshot(f)
            if snap:
                return snap
        return None

    def _last_snapshot(self, f: Path) -> dict | None:
        try:
            lines = f.read_text(encoding="utf-8", errors="replace").splitlines()
        except OSError:
            return None
        for line in reversed(lines):
            if '"rate_limits"' not in line:
                continue
            try:
                ev = json.loads(line)
            except ValueError:
                continue
            payload = ev.get("payload") or {}
            rl = payload.get("rate_limits") or (payload.get("info") or {}).get("rate_limits")
            if not rl:
                continue
            ev_ts = secs_since_epoch(ev.get("timestamp")) or f.stat().st_mtime
            primary, secondary = rl.get("primary") or {}, rl.get("secondary") or {}
            s_pct, s_reset = _codex_window(primary, ev_ts)
            w_pct, w_reset = _codex_window(secondary, ev_ts)
            label = _window_label(primary.get("window_minutes"))
            return {"name": "CODEX", "session_label": label, "session_pct": s_pct,
                    "session_reset_sec": s_reset, "week_pct": w_pct, "week_reset_sec": w_reset}
        return None


def secs_since_epoch(iso):
    try:
        return datetime.fromisoformat(str(iso).replace("Z", "+00:00")).timestamp()
    except (TypeError, ValueError):
        return None


def _window_label(minutes) -> str:
    """300 -> "5 год", 10080 -> "7 дн", 43200 -> "30 дн" (free plan has one 30-day window)."""
    if not minutes:
        return "5 год"
    if minutes >= 1440:
        return f"{round(minutes / 1440)} дн"
    return f"{max(1, round(minutes / 60))} год"


def _codex_window(w: dict, ev_ts: float):
    if not w or w.get("used_percent") is None:
        return None, None
    if w.get("resets_at") is not None:
        reset = secs_until(w["resets_at"])
    elif w.get("resets_in_seconds") is not None:
        reset = max(0, int(ev_ts + w["resets_in_seconds"] - time.time()))
    else:
        reset = None
    pct = round(float(w["used_percent"]), 1)
    if reset == 0:
        pct = 0.0  # window already reset since Codex last reported
    return pct, reset


# ----------------------------------------------------------------------------- device
class Device:
    def __init__(self, cfg: dict):
        self.cfg = cfg
        # start from the last address that worked: when the router hands out a new IP and mDNS
        # is flaky, the old one is tried first and mDNS finds the new one
        try:
            self.cached_ip: str | None = json.loads((APP_DIR / "device.json").read_text(encoding="utf-8")).get("ip")
        except (OSError, ValueError):
            self.cached_ip = None

    def send(self, payload: dict) -> str:
        """Each provider goes to its widget: POST /api/data/<name lowercased>.
        Firmware before 1.2 has no /api: it answers 404 and gets the legacy /update instead."""
        for target in self._http_targets():
            try:
                if self._send_widgets(target, payload["providers"]):
                    self._remember(target)
                    return f"http {target}"
                self._post(target, "/update", payload)
                return f"http {target} (legacy)"
            except Exception as e:  # noqa: BLE001
                log.debug("http %s failed: %s", target, e)
                if target == self.cached_ip:
                    self.cached_ip = None
        if self._send_serial(json.dumps(payload, separators=(",", ":"))):
            return "serial"
        raise RuntimeError("device unreachable (mDNS, fallback IP and USB Serial all failed)")

    def current_ip(self) -> str | None:
        """Device IP for the UDP beat packets (the last one that worked, else resolve)."""
        if self.cached_ip:
            return self.cached_ip
        targets = self._http_targets()
        return targets[0] if targets else None

    def post_widget(self, widget: str, data: dict):
        """POST /api/data/<widget> over HTTP only (no serial: called every few seconds)."""
        err = None
        for target in self._http_targets():
            try:
                self._post(target, f"/api/data/{widget}", data)
                self._remember(target)
                return
            except Exception as e:  # noqa: BLE001
                err = e
                if target == self.cached_ip:
                    self.cached_ip = None
        raise RuntimeError(f"device unreachable ({err})")

    def get_json(self, path: str):
        """GET a JSON API path of the device over HTTP."""
        err = None
        for target in self._http_targets():
            try:
                with urllib.request.urlopen(f"http://{target}{path}", timeout=6) as r:
                    data = json.loads(r.read().decode("utf-8"))
                self._remember(target)
                return data
            except urllib.error.HTTPError:
                raise  # the device answered
            except Exception as e:  # noqa: BLE001
                err = e
                if target == self.cached_ip:
                    self.cached_ip = None
        raise RuntimeError(f"device unreachable ({err})")

    def _remember(self, ip: str):
        """Last working device IP for the Claude Code hook (dotto_hook.py): it then skips the
        slow mDNS lookup. Written only when it changes."""
        if getattr(self, "_remembered", None) == ip:
            return
        try:
            APP_DIR.mkdir(parents=True, exist_ok=True)
            tmp = APP_DIR / "device.json.tmp"
            tmp.write_text(json.dumps({"ip": ip}), encoding="utf-8")
            os.replace(tmp, APP_DIR / "device.json")
            self._remembered = ip
        except OSError as e:
            log.debug("could not save device.json: %s", e)

    @staticmethod
    def _post(target: str, path: str, obj: dict):
        req = urllib.request.Request(f"http://{target}{path}", method="POST",
                                     data=json.dumps(obj, separators=(",", ":")).encode(),
                                     headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(req, timeout=6) as r:
            if r.status != 200:
                raise RuntimeError(f"HTTP {r.status}")

    def _send_widgets(self, target: str, providers: list) -> bool:
        """False if the device has no /api (old firmware). Raises on network errors."""
        for p in providers:
            data = {k: v for k, v in p.items() if k != "name"}
            try:
                self._post(target, f"/api/data/{p['name'].lower()}", data)
            except urllib.error.HTTPError as e:
                if e.code == 404 and e.headers.get_content_type() != "application/json":
                    return False  # old firmware: plain-text 404 for any unknown path
                if e.code == 404:
                    log.info("device has no widget %r; skipped", p["name"].lower())
                    continue
                raise
        return True

    def _http_targets(self):
        targets = []
        if self.cached_ip:
            targets.append(self.cached_ip)
        host = self.cfg.get("host")
        if host:
            try:
                ip = socket.getaddrinfo(host, 80, socket.AF_INET)[0][4][0]
                if ip not in targets:
                    targets.append(ip)
                self.cached_ip = ip
            except OSError:
                pass
        fb = self.cfg.get("fallback_ip")
        if fb and fb not in targets:
            targets.append(fb)
        return targets

    def _send_serial(self, body: str) -> bool:
        port = self.cfg.get("serial_port")
        if not port:
            return False
        try:
            import serial
            from serial.tools import list_ports
        except ImportError:
            return False
        if port == "auto":
            found = [p.device for p in list_ports.comports() if p.vid == ESP_USB_VID]
            if not found:
                return False
            port = found[0]
        try:
            s = serial.Serial()
            s.port, s.baudrate, s.timeout = port, 115200, 2
            s.dtr = s.rts = False  # don't toggle the ESP32-C3 reset/boot lines
            s.open()
            with s:
                s.reset_input_buffer()
                s.write(body.encode() + b"\n")
                s.flush()
                deadline = time.time() + 3
                while time.time() < deadline:
                    line = s.readline().decode(errors="replace").strip()
                    if line.startswith("OK"):
                        return True
                    if line.startswith("ERR"):
                        log.warning("serial: device replied %s", line)
                        return False
        except Exception as e:  # noqa: BLE001
            log.debug("serial %s failed: %s", port, e)
        return False


# ----------------------------------------------------------------------------- main
def collect(cfg: dict) -> dict:
    providers = []
    sources = []
    if cfg.get("enable_claude", True):
        sources.append(("Claude", ClaudeSource(cfg["claude_credentials"])))
    if cfg.get("enable_codex", True):
        sources.append(("Codex", CodexSource(cfg["codex_home"])))
    for name, src in sources:
        try:
            p = src.fetch()
        except Exception as e:  # noqa: BLE001 — never let one source kill the loop
            log.warning("%s: %s: %s", name, type(e).__name__, e)
            p = None
        if p:
            providers.append(p)
    return {"providers": providers}


def setup_logging(console: bool):
    APP_DIR.mkdir(parents=True, exist_ok=True)
    log.setLevel(logging.INFO)
    fh = logging.handlers.RotatingFileHandler(APP_DIR / "companion.log", maxBytes=512_000,
                                              backupCount=2, encoding="utf-8")
    fh.setFormatter(logging.Formatter("%(asctime)s %(levelname)s %(message)s"))
    log.addHandler(fh)
    if console and sys.stderr:
        log.addHandler(logging.StreamHandler())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--once", action="store_true", help="run one cycle and exit")
    ap.add_argument("--dry-run", action="store_true", help="collect and print, do not send")
    ap.add_argument("--music", action="store_true", help="print what is playing and its mood, do not send")
    ap.add_argument("--music-stats", action="store_true", help="where the cached track moods came from")
    ap.add_argument("--settings", action="store_true", help="open the settings page in the browser")
    ap.add_argument("--alerts", metavar="UID", nargs="?", const="31",
                    help="print the air raid alert data for a region (alerts.in.ua uid, 31 = Kyiv), do not send")
    ap.add_argument("--alerts-demo", action="store_true", help="show each air raid alert state on the device for a few seconds")
    args = ap.parse_args()
    setup_logging(console=args.once or args.dry_run or args.music or args.music_stats or bool(args.alerts)
                  or args.alerts_demo)
    cfg = load_config()

    if args.settings:
        import webbrowser
        webbrowser.open(f"http://localhost:{int(cfg.get('settings_port', 47864))}")
        return

    if args.alerts_demo:
        from sources.alerts import DEMO, AlertsClient
        dev = Device(cfg)
        region = next((str((e.get("cfg") or {}).get("region") or "31") for e in dev.get_json("/api/config")["playlist"]
                       if e.get("id") == "air_alert"), "31")
        for label, d in DEMO:
            print(label)
            dev.post_widget("air_alert", {"region": region, **d})
            for target in dev._http_targets()[:1]:
                Device._post(target, "/api/show/air_alert", {})
            time.sleep(7)
        real = AlertsClient(cfg).fetch(region)
        if real:
            dev.post_widget("air_alert", real)
            print("зараз насправді:", real["state"])
        return

    if args.alerts:
        from sources.alerts import AlertsClient
        c = AlertsClient(cfg)
        print(json.dumps(c.fetch(args.alerts), ensure_ascii=False, indent=2))
        print("source:", c.source)
        return

    if args.music or args.music_stats:
        from sources.music import MoodFinder, now_playing
        finder = MoodFinder(cfg)
        if args.music_stats:
            st = finder.stats()
            total = sum(st.values()) or 1
            for src, n in st.most_common():
                print(f"{src:13} {n:5}  {100 * n / total:4.0f}%")
            return
        np = now_playing()
        if np:
            a, t = np["artist"], np["title"]
            np["mood"], np["mood_source"] = (finder.lookup(a, t, np["dur"]) if finder.needs_lookup(a, t)
                                             else finder.quick(a, t))
        print(json.dumps(np, ensure_ascii=False, indent=2))
        return

    if args.once or args.dry_run:
        payload = collect(cfg)
        print(json.dumps(payload, ensure_ascii=False, indent=2))
        if not args.dry_run:
            print("sent via", Device(cfg).send(payload))
        return

    # single instance guard
    guard = socket.socket()
    try:
        guard.bind(("127.0.0.1", SINGLE_INSTANCE_PORT))
    except OSError:
        log.info("another companion instance is already running; exiting")
        return

    log.info("companion started (interval %ss)", cfg["interval_sec"])
    dev = Device(cfg)
    watcher = None
    if cfg.get("enable_music", True):
        try:
            from sources.music import MusicWatcher
            watcher = MusicWatcher(dev.post_widget, cfg)
            watcher.start()
        except ImportError as e:
            log.warning("music: disabled, winrt packages missing (%s); run install.ps1 again", e)
    if watcher:  # always started; "music_beat" (settings page) switches it on and off live
        try:
            from sources.beat import BeatWatcher
            BeatWatcher(dev.current_ip, lambda: bool(cfg.get("music_beat", True)) and bool(watcher.data.get("playing"))
                        and watcher.source != "skip", cfg).start()
        except ImportError as e:
            log.warning("beat: disabled, soundcard/numpy missing (%s); run install.ps1 again", e)
    if cfg.get("enable_alerts", True):
        from sources.alerts import AlertsWatcher
        AlertsWatcher(dev, cfg).start()
    from settings_server import Settings, serve
    serve(Settings(cfg, CONFIG_PATH, watcher, int(cfg.get("settings_port", 47864))))
    while True:
        try:
            payload = collect(cfg)
            if payload["providers"]:
                via = dev.send(payload)
                pct = lambda v: "—" if v is None else f"{v}%"  # noqa: E731
                summary = ", ".join(f"{p['name']} {pct(p['session_pct'])}/{pct(p['week_pct'])}"
                                    for p in payload["providers"])
                log.info("sent via %s: %s", via, summary)
            else:
                log.info("no provider data available")
        except Exception as e:  # noqa: BLE001
            log.warning("cycle failed: %s", e)
        time.sleep(max(15, int(cfg["interval_sec"])))


if __name__ == "__main__":
    main()
