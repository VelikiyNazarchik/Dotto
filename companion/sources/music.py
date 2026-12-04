"""Now playing for the music_eyes widget: what Windows media controls report (any player that
shows up in the volume flyout: Spotify, browsers, ...) plus the mood of the track.

Mood, in order: Last.fm track.getTopTags (only with "lastfm_api_key" in config.json), then
keywords in the title, else "neutral". No LLM requests. Last.fm results are cached in
~/.dotto/music_moods.json, so each track is looked up once.

Sent to POST /api/data/music_eyes every 5 s and right away when the track or pause changes:
  {"title":"...","artist":"...","dur":225,"pos":83,"playing":true,"mood":"love"}
Titles are reduced to characters the device font has; nothing about the track is logged.
"""
from __future__ import annotations

import asyncio
import json
import logging
import os
import threading
import time
import unicodedata
import urllib.parse
import urllib.request
from datetime import datetime, timezone
from pathlib import Path

log = logging.getLogger("dotto")

WIDGET = "music_eyes"
CACHE_PATH = Path.home() / ".dotto" / "music_moods.json"
CACHE_MAX = 3000
LASTFM_URL = "https://ws.audioscrobbler.com/2.0/"

# Last.fm tag -> mood. A tag counts for a mood when it contains one of the words.
MOOD_TAGS = {
    "happy": ("happy", "upbeat", "party", "dance"),
    "sad": ("sad", "melanchol", "depressing", "depressive"),
    "love": ("love", "romantic"),
}
# "loved", "i love this", "favourite love" are about the listener, not the song
IGNORED_TAGS = ("loved", "i love", "favorite", "favourite", "seen live")
# fallback: words in the title
TITLE_LOVE = ("love", "heart", "кохан", "серц", "любов")

# What the device font can draw (tools/make_fonts.py TEXT_CHARS)
FONT_CHARS = set(chr(c) for c in range(0x20, 0x7F)) | set(chr(c) for c in range(0x410, 0x450)) \
    | set("ЄєІіЇїҐґЁё·—–…’°«»")
REPLACE = {"‘": "'", "ʼ": "’", "“": "\"", "”": "\"", "„": "\"", "‐": "-", "‑": "-", "×": "x", " ": " "}

PLAYING = 4  # GlobalSystemMediaTransportControlsSessionPlaybackStatus.PLAYING


# ----------------------------------------------------------------------------- text
def device_text(s: str, max_bytes: int) -> str:
    """Characters the device can draw, at most max_bytes of UTF-8 (cut on a character)."""
    out = []
    for ch in s:
        ch = REPLACE.get(ch, ch)
        if ch not in FONT_CHARS:
            base = unicodedata.normalize("NFKD", ch)  # é -> e + accent
            ch = "".join(c for c in base if c in FONT_CHARS)
        out.append(ch)
    text = " ".join("".join(out).split())
    data = text.encode("utf-8")
    if len(data) <= max_bytes:
        return text
    cut = data[: max_bytes - 3].decode("utf-8", "ignore").rstrip()
    return cut + "…"


# ----------------------------------------------------------------------------- mood
def mood_from_tags(tags: list[dict]) -> str:
    score = dict.fromkeys(MOOD_TAGS, 0)
    for t in tags[:15]:
        name = str(t.get("name", "")).lower().strip()
        if not name or any(name.startswith(x) for x in IGNORED_TAGS):
            continue
        weight = max(1, int(t.get("count") or 0))
        for mood, words in MOOD_TAGS.items():
            if any(w in name for w in words):
                score[mood] += weight
    best = max(score, key=score.get)
    return best if score[best] > 0 else "neutral"


def mood_from_title(title: str) -> str:
    t = title.lower()
    return "love" if any(w in t for w in TITLE_LOVE) else "neutral"


class MoodFinder:
    def __init__(self, api_key: str):
        self.key = (api_key or "").strip()
        self.cache = self._load()

    @staticmethod
    def _cache_key(artist: str, title: str) -> str:
        return f"{artist.strip().lower()}\x1f{title.strip().lower()}"

    def _load(self) -> dict:
        try:
            return json.loads(CACHE_PATH.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return {}

    def _save(self):
        try:
            if len(self.cache) > CACHE_MAX:  # keep the newest entries
                self.cache = dict(list(self.cache.items())[-CACHE_MAX:])
            CACHE_PATH.parent.mkdir(parents=True, exist_ok=True)
            tmp = CACHE_PATH.with_suffix(".tmp")
            tmp.write_text(json.dumps(self.cache, ensure_ascii=False), encoding="utf-8")
            os.replace(tmp, CACHE_PATH)
        except OSError as e:
            log.debug("music: cache not saved: %s", e)

    def quick(self, artist: str, title: str) -> str:
        """Cache or title keywords: no network, for sending right away."""
        return self.cache.get(self._cache_key(artist, title)) or mood_from_title(title)

    def needs_lookup(self, artist: str, title: str) -> bool:
        return bool(self.key and artist and title and self._cache_key(artist, title) not in self.cache)

    def lookup(self, artist: str, title: str) -> str:
        """Last.fm tags (slow, network). Caches the result; on errors falls back to quick()."""
        q = urllib.parse.urlencode({"method": "track.gettoptags", "artist": artist, "track": title,
                                    "autocorrect": 1, "api_key": self.key, "format": "json"})
        try:
            req = urllib.request.Request(f"{LASTFM_URL}?{q}", headers={"User-Agent": "dotto-companion/1.0"})
            with urllib.request.urlopen(req, timeout=5) as r:
                data = json.loads(r.read().decode())
        except Exception as e:  # noqa: BLE001
            log.info("music: last.fm lookup failed (%s)", type(e).__name__)
            return self.quick(artist, title)
        if "error" in data:  # 6 = track not found: cache that as "no tags"
            if data.get("error") != 6:
                log.info("music: last.fm error %s", data.get("error"))
                return self.quick(artist, title)
            tags = []
        else:
            tags = (data.get("toptags") or {}).get("tag") or []
            if isinstance(tags, dict):
                tags = [tags]
        mood = mood_from_tags(tags)
        if mood == "neutral":
            mood = mood_from_title(title)
        self.cache[self._cache_key(artist, title)] = mood
        self._save()
        return mood


# ----------------------------------------------------------------------------- now playing
async def _now_playing() -> dict | None:
    from winrt.windows.media.control import GlobalSystemMediaTransportControlsSessionManager as Manager

    mgr = await Manager.request_async()
    s = mgr.get_current_session()
    if s is None:
        return None
    props = await s.try_get_media_properties_async()
    tl = s.get_timeline_properties()
    playing = int(s.get_playback_info().playback_status) == PLAYING
    dur = max(0.0, (tl.end_time - tl.start_time).total_seconds())
    pos = max(0.0, (tl.position - tl.start_time).total_seconds())
    if playing and dur > 0 and tl.last_updated_time.year > 2000:  # position is as of last_updated_time
        pos += (datetime.now(timezone.utc) - tl.last_updated_time).total_seconds()
    return {
        "title": props.title or "",
        "artist": props.artist or props.album_artist or "",
        "dur": int(dur),
        "pos": int(min(pos, dur) if dur > 0 else pos),
        "playing": playing,
    }


def now_playing() -> dict | None:
    return asyncio.run(_now_playing())


class MusicWatcher(threading.Thread):
    """Polls the media session every second; sends on changes and every `interval` seconds."""

    def __init__(self, post, cfg: dict):
        super().__init__(name="music", daemon=True)
        self.post = post  # post(widget_id, data) -> raises on failure
        self.interval = max(2, int(cfg.get("music_interval_sec", 5)))
        self.moods = MoodFinder(cfg.get("lastfm_api_key", ""))
        self.last_key = None
        self.last_sent = 0.0
        self.mood = "neutral"

    def snapshot(self) -> dict | None:
        np = now_playing()
        if np is None:
            return None
        title = device_text(np["title"], 120) or "?"
        artist = device_text(np["artist"], 60)
        return {"title": title, "artist": artist, "dur": np["dur"], "pos": np["pos"],
                "playing": np["playing"], "_raw": (np["artist"], np["title"])}

    def run(self):
        log.info("music: watching Windows media sessions (last.fm %s)", "on" if self.moods.key else "off")
        fails = 0
        while True:
            try:
                self.tick()
                fails = 0
            except Exception as e:  # noqa: BLE001
                fails += 1
                if fails in (1, 30):
                    log.warning("music: %s: %s", type(e).__name__, e)
            time.sleep(1)

    def tick(self):
        snap = self.snapshot()
        if snap is None:  # no player: the widget hides itself 30 s after "playing" stops
            data, key = {"playing": False}, None
        else:
            artist, title = snap.pop("_raw")
            key = (artist, title, snap["playing"])
            if (artist, title) != (self.last_key or (None, None, None))[:2]:
                self.mood = self.moods.quick(artist, title)
                log.info("music: track changed, mood %s", self.mood)
            data = dict(snap, mood=self.mood)
        changed = key != self.last_key
        if changed or time.time() - self.last_sent >= self.interval:
            self._send(data)
        self.last_key = key
        if snap is not None and changed and self.moods.needs_lookup(*key[:2]):
            mood = self.moods.lookup(*key[:2])
            if mood != self.mood:
                log.info("music: last.fm says %s", mood)
                self.mood = mood
                self._send(dict(data, mood=mood))

    def _send(self, data: dict):
        try:
            self.post(WIDGET, data)
            self.last_sent = time.time()
        except Exception as e:  # noqa: BLE001
            log.debug("music: send failed: %s", e)
            self.last_sent = time.time()  # retry on the next interval, not every second
