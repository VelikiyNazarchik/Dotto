"""Companion settings page: http://localhost:47864 (this PC only).

Secrets stay on the PC: the Gemini key and the alerts.in.ua token are written to
companion/config.json and never sent back to the browser (only their last 4 characters) and never
to the Dotto device. Changes apply to the
running companion right away.

Only reachable from this computer: the server listens on 127.0.0.1, accepts only Host
localhost / 127.0.0.1 (no DNS rebinding) and only same-origin JSON POSTs (another site open in
the browser, the Dotto page included, cannot change settings).
"""
from __future__ import annotations

import json
import logging
import os
import threading
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

log = logging.getLogger("dotto")

PAGE = Path(__file__).with_name("settings.html")
MOODS = ("happy", "sad", "love", "neutral")
EDITABLE = ("gemini_model", "ollama_model", "ollama_url")
TEST_LYRICS = "We're dancing all night, the sun is up, I feel so good, so free, let's party!"


def save_config(path: Path, changes: dict) -> dict:
    """Merge changes into config.json (other keys kept), atomic write. Returns the file's content."""
    try:
        data = json.loads(path.read_text(encoding="utf-8")) if path.exists() else {}
    except ValueError:
        data = {}
    data.update(changes)
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(data, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    os.replace(tmp, path)
    return data


class Settings:
    """What the handlers work on: the live config dict, its file and the running music watcher."""

    def __init__(self, cfg: dict, cfg_path: Path, watcher=None, port: int = 47864):
        self.cfg, self.path, self.watcher, self.port = cfg, cfg_path, watcher, port
        self.lock = threading.Lock()

    @property
    def finder(self):
        return self.watcher.moods if self.watcher else None

    @staticmethod
    def _hint(secret: str) -> str:
        return f"…{secret[-4:]}" if len(secret) >= 8 else ("задано" if secret else "")

    def public(self) -> dict:
        key = (self.cfg.get("gemini_api_key") or "").strip()
        token = (self.cfg.get("alerts_token") or "").strip()
        return {
            "gemini_key_set": bool(key),
            "gemini_key_hint": self._hint(key),
            "alerts_token_set": bool(token),
            "alerts_token_hint": self._hint(token),
            **{k: self.cfg.get(k, "") for k in EDITABLE},
            "music_moods": self.cfg.get("music_moods") or {},
            "music_enabled": self.watcher is not None,
            "music_beat": bool(self.cfg.get("music_beat", True)),
        }

    def update(self, body: dict) -> dict:
        changes = {}
        for k in EDITABLE:
            if k in body:
                v = str(body[k]).strip()
                if not v or len(v) > 200:
                    raise ValueError(f"{k}: порожнє або задовге значення")
                changes[k] = v
        if "music_beat" in body:
            changes["music_beat"] = bool(body["music_beat"])
        if body.get("gemini_key_clear"):
            changes["gemini_api_key"] = ""
        elif body.get("gemini_api_key"):
            key = str(body["gemini_api_key"]).strip()
            if len(key) < 20 or len(key) > 200 or any(c.isspace() for c in key):
                raise ValueError("ключ Gemini виглядає неправильно")
            changes["gemini_api_key"] = key
        if body.get("alerts_token_clear"):
            changes["alerts_token"] = ""
        elif body.get("alerts_token"):
            token = str(body["alerts_token"]).strip()
            if len(token) < 10 or len(token) > 200 or any(c.isspace() for c in token):
                raise ValueError("токен alerts.in.ua виглядає неправильно")
            changes["alerts_token"] = token
        if "music_moods" in body:
            moods = body["music_moods"]
            if not isinstance(moods, dict) or len(moods) > 2000:
                raise ValueError("music_moods: очікується список пісень")
            clean = {}
            for name, mood in moods.items():
                name = " ".join(str(name).split())
                if name and mood in MOODS and len(name) <= 200:
                    clean[name] = mood
            changes["music_moods"] = clean
        with self.lock:
            save_config(self.path, changes)
            self.cfg.update(changes)
            if self.finder:
                self.finder.configure(self.cfg)
        log.info("settings: saved %s", ", ".join(sorted(changes)) or "nothing")
        return self.public()

    def set_now_mood(self, mood: str, scope: str) -> dict:
        w = self.watcher
        if not w or not w.track or not w.track[1]:
            raise ValueError("зараз нічого не грає")
        if mood not in MOODS:
            raise ValueError("невідомий настрій")
        artist, title = w.track
        name = artist if scope == "artist" and artist else (f"{artist} — {title}" if artist else title)
        moods = dict(self.cfg.get("music_moods") or {})
        moods[name] = mood
        self.update({"music_moods": moods})
        w.set_mood(mood, "list")
        return {"name": name, "mood": mood}

    def status(self) -> dict:
        w, f = self.watcher, self.finder
        now = None
        if w and w.track and w.track[1]:
            now = {"artist": w.track[0], "title": w.track[1], "mood": w.mood, "source": w.source,
                   "playing": bool(w.data.get("playing"))}
        return {"now": now, "stats": dict(f.stats()) if f else {}}

    def test(self) -> dict:
        f = self.finder
        if not f:
            return {"gemini": "музика вимкнена в config.json", "ollama": ""}
        from sources.music import PROMPT, LLMUnavailable
        prompt = PROMPT.format(artist="Test", title="Test", lyrics=TEST_LYRICS)
        if not f.gemini_key:
            gemini = "ключ не задано"
        else:
            try:
                gemini = f"працює (тестова пісня: {f._pick(f._gemini(prompt))})"
                f.gemini_off_until = 0
            except LLMUnavailable as e:
                gemini = f"не працює: {e}" + (" — ліміт вичерпано, поки що працюватиме Ollama" if "429" in str(e) else "")
                if "429" not in str(e):
                    f.gemini_off_until = 0  # a test failure should not pause real lookups
        try:
            with urllib.request.urlopen(f"{f.ollama_url}/api/tags", timeout=3) as r:
                names = [m.get("name", "") for m in json.loads(r.read().decode()).get("models", [])]
            want = f.ollama_model if ":" in f.ollama_model else f.ollama_model + ":latest"
            ollama = ("працює, модель є" if want in names
                      else f"запущена, але моделі {f.ollama_model} немає: виконайте ollama pull {f.ollama_model}")
            if want in names:
                f.ollama_off_until = 0
        except Exception:  # noqa: BLE001
            ollama = "не запущена або не встановлена (ollama.com)"
        return {"gemini": gemini, "ollama": ollama}


class Handler(BaseHTTPRequestHandler):
    settings: Settings  # set by serve()
    server_version = "dotto-companion"

    def log_message(self, *args):  # pythonw has no console
        pass

    def _allowed_host(self) -> bool:
        port = self.settings.port
        return self.headers.get("Host", "") in (f"localhost:{port}", f"127.0.0.1:{port}")

    def _send(self, code: int, body, ctype="application/json; charset=utf-8"):
        data = body if isinstance(body, bytes) else json.dumps(body, ensure_ascii=False).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Frame-Options", "DENY")
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        if not self._allowed_host():
            return self._send(403, {"error": "forbidden"})
        s = self.settings
        if self.path in ("/", "/index.html"):
            return self._send(200, PAGE.read_bytes(), "text/html; charset=utf-8")
        if self.path == "/api/settings":
            return self._send(200, s.public())
        if self.path == "/api/status":
            return self._send(200, s.status())
        self._send(404, {"error": "not found"})

    def do_POST(self):
        port = self.settings.port
        origin = self.headers.get("Origin")
        if (not self._allowed_host() or (origin and origin not in (f"http://localhost:{port}", f"http://127.0.0.1:{port}"))
                or not self.headers.get("Content-Type", "").startswith("application/json")):
            return self._send(403, {"error": "forbidden"})
        try:
            n = int(self.headers.get("Content-Length") or 0)
            if n > 256_000:
                return self._send(413, {"error": "too large"})
            body = json.loads(self.rfile.read(n).decode() or "{}")
            if not isinstance(body, dict):
                raise ValueError("очікується JSON-об'єкт")
            s = self.settings
            if self.path == "/api/settings":
                return self._send(200, s.update(body))
            if self.path == "/api/test":
                return self._send(200, s.test())
            if self.path == "/api/test-alerts":
                from sources.alerts import check_token
                token = (s.cfg.get("alerts_token") or "").strip()
                return self._send(200, {"alerts": check_token(token) if token else "токен не задано"})
            if self.path == "/api/now-mood":
                return self._send(200, s.set_now_mood(body.get("mood", ""), body.get("scope", "track")))
            self._send(404, {"error": "not found"})
        except ValueError as e:
            self._send(400, {"error": str(e)})
        except Exception as e:  # noqa: BLE001
            log.warning("settings: %s: %s", type(e).__name__, e)
            self._send(500, {"error": "внутрішня помилка"})


def serve(settings: Settings) -> ThreadingHTTPServer | None:
    Handler.settings = settings
    try:
        srv = ThreadingHTTPServer(("127.0.0.1", settings.port), Handler)
    except OSError as e:
        log.warning("settings: port %s busy (%s), settings page off", settings.port, e)
        return None
    threading.Thread(target=srv.serve_forever, name="settings", daemon=True).start()
    log.info("settings page: http://localhost:%s", settings.port)
    return srv
