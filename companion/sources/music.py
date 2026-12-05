"""Now playing for the music_eyes widget: what Windows media controls report (any player that
shows up in the volume flyout: Spotify, YouTube Music / SoundCloud in a browser, ...) plus the
mood of the track.

Mood of a new track, first answer wins, result cached in ~/.dotto/music_moods.json:
  1. your list   config.json "music_moods": {"Artist — Title": "sad", "Artist": "happy"}
  2. cache       every track is looked up once
  3. lyrics      lyrics from LRCLIB (free, no key) -> an LLM picks happy / sad / love / neutral:
                 Gemini ("gemini_api_key"); when its quota runs out, a local Ollama model
  4. title       love / heart / кохання / серце / любов in the title -> love, else neutral
The display gets a quick answer right away (list, cache or title); the lyrics + LLM answer
follows a few seconds later and the eyes switch to it.

Sent to POST /api/data/music_eyes every 10 s and right away when the track or pause changes:
  {"title":"...","artist":"...","dur":225,"pos":83,"playing":true,"mood":"love"}
What leaves the PC for the mood: artist + title to LRCLIB, artist + title + lyrics to Gemini
(Ollama runs locally). The log says where each mood came from, never which track it was.
"""
from __future__ import annotations

import asyncio
import json
import logging
import os
import queue
import re
import threading
import time
import unicodedata
import urllib.error
import urllib.parse
import urllib.request
from collections import Counter
from datetime import datetime, timezone
from pathlib import Path

log = logging.getLogger("dotto")

WIDGET = "music_eyes"
MOODS = ("happy", "sad", "love", "neutral")
CACHE_PATH = Path.home() / ".dotto" / "music_moods.json"
CACHE_MAX = 5000
NO_LYRICS_RETRY = 7 * 86400  # LRCLIB gets new lyrics all the time: ask again after a week
USER_AGENT = "dotto-companion/1.0"
LRCLIB = "https://lrclib.net/api"
GEMINI_URL = "https://generativelanguage.googleapis.com/v1beta/models/{model}:generateContent"
LYRICS_CHARS = 1800  # verse + chorus is plenty and keeps requests small

TITLE_LOVE = ("love", "heart", "кохан", "серц", "любов")

# What the device font can draw (tools/make_fonts.py TEXT_CHARS)
FONT_CHARS = set(chr(c) for c in range(0x20, 0x7F)) | set(chr(c) for c in range(0x410, 0x450)) \
    | set("ЄєІіЇїҐґЁё·—–…’°«»")
REPLACE = {"‘": "'", "ʼ": "’", "“": "\"", "”": "\"", "„": "\"", "‐": "-", "‑": "-", "×": "x", " ": " "}

PLAYING = 4  # GlobalSystemMediaTransportControlsSessionPlaybackStatus.PLAYING

PROMPT = """You classify the mood of a song from its lyrics, for animated eyes on a desk display.
Pick exactly one:
- "love": mainly a tender song about romantic love or being in love
- "sad": grief, heartbreak, a breakup, loneliness, despair, or a dark story, even if the music sounds upbeat
- "happy": joy, fun, partying, celebration, optimism
- "neutral": anything else, mixed, or unclear
Answer with JSON only: {{"mood": "...", "confidence": 0.0-1.0}}

Song: {artist} - {title}
Lyrics:
{lyrics}"""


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
    return data[: max_bytes - 3].decode("utf-8", "ignore").rstrip() + "…"


_JUNK = re.compile(r"\s*[(\[][^)\]]*\b(official|video|audio|lyrics?|visuali[sz]er|hd|4k|remaster(ed)?|clip|mv|"
                   r"кліп|прем.?єра|премьера|караоке)\b[^)\]]*[)\]]", re.I)
_FEAT = re.compile(r"\s*[(\[]?\s*\b(feat\.?|ft\.?|featuring)\s+[^)\]]*[)\]]?", re.I)
_REMASTER = re.compile(r"\s+-\s+(\d{4}\s+)?remaster(ed)?(\s+\d{4})?(\s+version)?\s*$", re.I)
_CHANNEL = re.compile(r"\s*(-\s*topic|vevo|official)\s*$", re.I)
_SEP = re.compile(r"\s+[-–—]\s+")
_LABELISH = ("records", "music", "label", "official", "channel", "tv", "media", "sound")


def norm(s: str) -> str:
    """Lowercase, ё -> е, no quotes/punctuation, single spaces: a key for matching names."""
    s = unicodedata.normalize("NFKC", s).lower().replace("ё", "е")
    s = re.sub(r"[’'`\"«»]", "", s)
    return " ".join(re.sub(r"[^\w]+", " ", s).split())


_TRANSLIT = dict(zip("абвгґдеєжзиіїйклмнопрстуфхцчшщьюяыэъё",
                     ["a", "b", "v", "h", "g", "d", "e", "ye", "zh", "z", "y", "i", "yi", "y", "k", "l", "m", "n",
                      "o", "p", "r", "s", "t", "u", "f", "kh", "ts", "ch", "sh", "shch", "", "yu", "ya", "y", "e",
                      "", "e"]))


def _same_name(a: str, b: str) -> bool:
    """"ARTEM PIVOVAROV" vs "Артем Пивоваров": compare transliterated, loosely (г = h = g, и = y = i)."""
    def lat(s):
        s = "".join(_TRANSLIT.get(c, c) for c in norm(s))
        return s.replace("kh", "h").replace("g", "h").replace("y", "i").replace(" ", "")
    la, lb = lat(a), lat(b)
    return bool(la) and (la == lb or la in lb or lb in la)


def clean_track(artist: str, title: str) -> tuple[str, str]:
    """Undo what YouTube and SoundCloud do to names, so lyrics and lists can find the song:
    "(Official Video)", "[Lyrics]", "ft. X", "Artist - Topic", and the real artist hidden in the
    title ("Artist - Song") when the uploader is a channel or label."""
    artist = _CHANNEL.sub("", (artist or "").strip()).strip()
    title = (title or "").strip()
    title = re.sub(r"\s*\|.*$", "", title)
    for _ in range(3):
        t = _FEAT.sub("", _JUNK.sub("", title)).strip()
        if t == title:
            break
        title = t
    title = _REMASTER.sub("", title).strip()
    parts = _SEP.split(title, maxsplit=1)
    if len(parts) == 2 and parts[0] and parts[1]:
        left, right = parts
        a, l = norm(artist), norm(left)
        if not a or a in l or l in a or _same_name(artist, left) or any(w in a.split() for w in _LABELISH):
            artist, title = left.strip(), right.strip()
    return artist or "", title or ""


# Not songs: shown on the display like any track, but no lyrics / model lookup for them.
_VOICE_TITLE = re.compile(r"^\W*((today|yesterday)\s+at|сьогодні\s+о|вчора\s+о|сегодня\s+в|вчера\s+в)?\W*"
                          r"(\d{1,2}[./-]\d{1,2}([./-]\d{2,4})?)?\W*(at|о|в)?\W*\d{1,2}:\d{2}\W*$", re.I)
_MEDIA_FILE = re.compile(r"\.(mp4|mov|mkv|webm|avi|m4v|ogg|oga|opus)\s*$", re.I)
LONG_SEC = 20 * 60


def not_a_song(app: str, title: str, dur: int) -> str | None:
    """Why this is not a song (a voice message, a video file, a long video / stream), or None.
    Telegram as a whole is not skipped: music played there is still music; its voice messages
    are titled with just a date/time, which the first rule catches."""
    if _VOICE_TITLE.match(title or ""):
        return "voice message"
    if _MEDIA_FILE.search(title or ""):
        return "media file"
    if dur > LONG_SEC:
        return "long video"
    return None


def mood_from_title(title: str) -> str:
    t = title.lower()
    return "love" if any(w in t for w in TITLE_LOVE) else "neutral"


# ----------------------------------------------------------------------------- mood
class LLMUnavailable(Exception):
    pass


class MoodFinder:
    def __init__(self, cfg: dict):
        self.cache = self._load()
        self.lock = threading.Lock()
        self.configure(cfg)

    def configure(self, cfg: dict):
        """(Re)read the settings: at start and when the settings page saves."""
        self.gemini_key = (cfg.get("gemini_api_key") or "").strip()
        self.gemini_model = cfg.get("gemini_model") or "gemini-flash-lite-latest"
        self.ollama_url = (cfg.get("ollama_url") or "http://localhost:11434").rstrip("/")
        self.ollama_model = cfg.get("ollama_model") or "gemma3:4b"
        self.mine = {norm(k): v for k, v in (cfg.get("music_moods") or {}).items() if v in MOODS}
        self.gemini_off_until = 0.0  # new key / model: try again right away
        self.ollama_off_until = 0.0

    # --- cache
    @staticmethod
    def key(artist: str, title: str) -> str:
        return f"{norm(artist)}\x1f{norm(title)}"

    def _load(self) -> dict:
        try:
            data = json.loads(CACHE_PATH.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return {}
        # entries are {"mood", "src", "t"}; drop the old string-only ones (Last.fm era)
        return {k: v for k, v in data.items() if isinstance(v, dict) and v.get("mood") in MOODS}

    def _save(self):
        with self.lock:
            if len(self.cache) > CACHE_MAX:  # keep the newest entries
                self.cache = dict(list(self.cache.items())[-CACHE_MAX:])
            data = json.dumps(self.cache, ensure_ascii=False)
        try:
            CACHE_PATH.parent.mkdir(parents=True, exist_ok=True)
            tmp = CACHE_PATH.with_suffix(".tmp")
            tmp.write_text(data, encoding="utf-8")
            os.replace(tmp, CACHE_PATH)
        except OSError as e:
            log.debug("music: cache not saved: %s", e)

    def _remember(self, artist: str, title: str, mood: str, src: str):
        with self.lock:
            self.cache[self.key(artist, title)] = {"mood": mood, "src": src, "t": int(time.time())}
        self._save()

    # --- fast path: no network
    def from_list(self, artist: str, title: str) -> str | None:
        a, t = norm(artist), norm(title)
        for k in (f"{a} {t}", t, a):  # "Artist — Title", the title alone, the artist alone
            if k and k in self.mine:
                return self.mine[k]
        return None

    def quick(self, artist: str, title: str) -> tuple[str, str]:
        """(mood, source) right now: your list, cache or the title."""
        m = self.from_list(artist, title)
        if m:
            return m, "list"
        hit = self.cache.get(self.key(artist, title))
        if hit:
            return hit["mood"], hit["src"]
        return mood_from_title(title), "title"

    def needs_lookup(self, artist: str, title: str) -> bool:
        if not title or self.from_list(artist, title):
            return False
        hit = self.cache.get(self.key(artist, title))
        if not hit:
            return True
        return hit["src"] == "no-lyrics" and time.time() - hit.get("t", 0) > NO_LYRICS_RETRY

    # --- slow path: lyrics + LLM
    def lookup(self, artist: str, title: str, dur: int = 0) -> tuple[str, str]:
        lyrics, instrumental = self.lyrics(artist, title, dur)
        if instrumental:
            self._remember(artist, title, "neutral", "instrumental")
            return "neutral", "instrumental"
        if not lyrics:
            mood = mood_from_title(title)
            self._remember(artist, title, mood, "no-lyrics")
            return mood, "no-lyrics"
        try:
            mood, src = self.classify(artist, title, lyrics)
        except LLMUnavailable:  # not cached: the watcher tries again while the track plays
            return mood_from_title(title), "pending"
        self._remember(artist, title, mood, src)
        return mood, src

    def lyrics(self, artist: str, title: str, dur: int) -> tuple[str, bool]:
        """(plain lyrics, instrumental). Exact match first, then a search."""
        def call(path, **q):
            url = f"{LRCLIB}/{path}?{urllib.parse.urlencode(q)}"
            req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
            with urllib.request.urlopen(req, timeout=8) as r:
                return json.loads(r.read().decode())

        q = {"artist_name": artist, "track_name": title}
        if dur > 0:
            q["duration"] = dur
        try:
            r = call("get", **q)
        except urllib.error.HTTPError:  # 404: no exact match, try the search
            r = None
        except Exception as e:  # noqa: BLE001
            log.info("music: lrclib failed (%s)", type(e).__name__)
            return "", False
        if not r or not (r.get("plainLyrics") or r.get("instrumental")):
            try:
                found = call("search", track_name=title, artist_name=artist) if artist else call("search", q=title)
            except Exception:  # noqa: BLE001
                found = []
            r = next((x for x in found if x.get("plainLyrics") or x.get("instrumental")), None)
        if not r:
            return "", False
        return (r.get("plainLyrics") or "").strip(), bool(r.get("instrumental"))

    def classify(self, artist: str, title: str, lyrics: str) -> tuple[str, str]:
        prompt = PROMPT.format(artist=artist or "?", title=title, lyrics=lyrics[:LYRICS_CHARS])
        now = time.time()
        if self.gemini_key and now >= self.gemini_off_until:
            try:
                return self._pick(self._gemini(prompt)), "gemini"
            except LLMUnavailable as e:
                log.info("music: gemini unavailable (%s), trying ollama", e)
        if now >= self.ollama_off_until:
            try:
                return self._pick(self._ollama(prompt)), "ollama"
            except LLMUnavailable as e:
                log.info("music: ollama unavailable (%s)", e)
        raise LLMUnavailable("no model")

    @staticmethod
    def _pick(answer: dict) -> str:
        mood = str(answer.get("mood", "")).lower().strip()
        try:
            conf = float(answer.get("confidence", 1))
        except (TypeError, ValueError):
            conf = 1.0
        return mood if mood in MOODS and conf >= 0.5 else "neutral"

    def _gemini(self, prompt: str) -> dict:
        body = {
            "contents": [{"parts": [{"text": prompt}]}],
            "generationConfig": {
                "temperature": 0,
                "responseMimeType": "application/json",
                "responseSchema": {"type": "OBJECT", "required": ["mood", "confidence"], "properties": {
                    "mood": {"type": "STRING", "enum": list(MOODS)}, "confidence": {"type": "NUMBER"}}},
            },
        }
        req = urllib.request.Request(GEMINI_URL.format(model=self.gemini_model), method="POST",
                                     data=json.dumps(body).encode(),
                                     headers={"Content-Type": "application/json", "x-goog-api-key": self.gemini_key,
                                              "User-Agent": USER_AGENT})
        try:
            with urllib.request.urlopen(req, timeout=20) as r:
                data = json.loads(r.read().decode())
        except urllib.error.HTTPError as e:
            pause, why = self._gemini_pause(e)
            self.gemini_off_until = time.time() + pause
            raise LLMUnavailable(f"HTTP {e.code}{why}") from None
        except Exception as e:  # noqa: BLE001  (timeout, network)
            self.gemini_off_until = time.time() + 120
            raise LLMUnavailable(type(e).__name__) from None
        try:
            return json.loads(data["candidates"][0]["content"]["parts"][0]["text"])
        except (KeyError, IndexError, ValueError):
            raise LLMUnavailable("unexpected answer") from None

    @staticmethod
    def _gemini_pause(e: urllib.error.HTTPError) -> tuple[int, str]:
        """How long to leave Gemini alone (Ollama meanwhile) after an HTTP error.
        429 per day: an hour (checked again hourly); 429 per minute: what Google asks (~1 min);
        5xx (overloaded): a minute; anything else (bad key / model): 10 min."""
        if e.code >= 500:
            return 60, ""
        if e.code != 429:
            return 600, ""
        try:
            details = json.loads(e.read().decode() or "{}").get("error", {}).get("details", [])
        except (ValueError, OSError):
            details = []
        quotas = " ".join(str(v.get("quotaId", "")) for d in details for v in d.get("violations", []))
        if "PerDay" in quotas:
            return 3600, ", daily quota"
        delay = next((d.get("retryDelay") for d in details if d.get("retryDelay")), "60s")
        try:
            return min(300, max(10, int(float(str(delay).rstrip("s"))) + 1)), ", per-minute limit"
        except ValueError:
            return 60, ", per-minute limit"

    def _ollama(self, prompt: str) -> dict:
        body = {
            "model": self.ollama_model, "stream": False, "options": {"temperature": 0},
            "messages": [{"role": "user", "content": prompt}],
            "format": {"type": "object", "required": ["mood", "confidence"], "properties": {
                "mood": {"type": "string", "enum": list(MOODS)}, "confidence": {"type": "number"}}},
        }
        req = urllib.request.Request(f"{self.ollama_url}/api/chat", method="POST", data=json.dumps(body).encode(),
                                     headers={"Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(req, timeout=120) as r:  # first call loads the model
                data = json.loads(r.read().decode())
            return json.loads(data["message"]["content"])
        except Exception as e:  # noqa: BLE001
            self.ollama_off_until = time.time() + 600  # not installed / not running / no model
            raise LLMUnavailable(type(e).__name__) from None

    def retry_in(self) -> float:
        """Seconds until a model may answer again (Gemini or Ollama, whichever is sooner)."""
        now = time.time()
        waits = [max(0.0, self.ollama_off_until - now)]
        if self.gemini_key:
            waits.append(max(0.0, self.gemini_off_until - now))
        return min(waits)

    def stats(self) -> Counter:
        return Counter(v.get("src", "?") for v in self.cache.values())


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
    artist, title = clean_track(props.artist or props.album_artist or "", props.title or "")
    return {
        "app": s.source_app_user_model_id or "",
        "title": title,
        "artist": artist,
        "dur": int(dur),
        "pos": int(min(pos, dur) if dur > 0 else pos),
        "playing": playing,
    }


def now_playing() -> dict | None:
    return asyncio.run(_now_playing())


class MusicWatcher(threading.Thread):
    """Polls the media session every second; sends on changes and every `interval` seconds.
    Lyrics + LLM lookups run in a second thread so the progress keeps flowing meanwhile."""

    def __init__(self, post, cfg: dict):
        super().__init__(name="music", daemon=True)
        self.post = post  # post(widget_id, data) -> raises on failure
        self.interval = max(2, int(cfg.get("music_interval_sec", 10)))
        self.moods = MoodFinder(cfg)
        self.jobs: queue.Queue = queue.Queue()
        self.last_key = None
        self.last_sent = 0.0
        self.mood = "neutral"
        self.source = ""
        self.track = None  # (artist, title) on screen
        self.data: dict = {}
        self.clock_base, self.clock_since = 0.0, None  # own play time, for players without a timeline
        self.had_timeline = False

    def _position(self, np: dict) -> int | None:
        """Position in seconds, None = don't send one (the display keeps counting on its own).
        Browsers often report no timeline (length and position 0), or report one and drop it to
        0 for a moment. Sending those zeros reset the time on the display every few seconds, so:
        - a track that had a real timeline: a momentary 0 is ignored;
        - a player that never gives one: we count the time since the track started ourselves,
          pausing with the player."""
        now = time.time()
        if np["playing"] and self.clock_since is None:
            self.clock_since = now
        elif not np["playing"] and self.clock_since is not None:
            self.clock_base += now - self.clock_since
            self.clock_since = None
        if np["dur"] > 0 or np["pos"] > 0:
            self.had_timeline = True
            return np["pos"]
        if self.had_timeline:
            return None
        return int(self.clock_base + (now - self.clock_since if self.clock_since else 0))

    def set_mood(self, mood: str, source: str):
        """Mood for the track on screen, from the settings page buttons."""
        self.mood, self.source = mood, source
        if "mood" in self.data:
            self._send(dict(self.data, mood=mood))

    def run(self):
        threading.Thread(target=self._worker, name="music-mood", daemon=True).start()
        log.info("music: watching Windows media sessions (gemini %s, ollama %s)",
                 "on" if self.moods.gemini_key else "off", self.moods.ollama_model)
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
        np = now_playing()
        if np is None:  # no player: the widget hides itself 30 s after "playing" stops
            data, key = {"playing": False}, None
        else:
            track = (np["artist"], np["title"])
            key = (*track, np["playing"])
            if track != self.track:
                self.track = track
                self.clock_base, self.clock_since, self.had_timeline = 0.0, None, False
                self.mood, self.source = self.moods.quick(*track)
                skip = None if self.source == "list" else not_a_song(np["app"], np["title"], np["dur"])
                if skip:  # videos, voice messages: shown, but no lyrics / model requests
                    self.mood, self.source = "neutral", "skip"
                    log.info("music: new track, not a song (%s), no mood lookup", skip)
                else:
                    log.info("music: new track, mood %s (%s)", self.mood, self.source)
                    if self.moods.needs_lookup(*track):
                        self.jobs.put((track, np["dur"], 0))
            data = {"title": device_text(np["title"], 120) or "?", "artist": device_text(np["artist"], 60),
                    "dur": np["dur"], "pos": self._position(np), "playing": np["playing"], "mood": self.mood}
            if data["pos"] is None:  # timeline dropped for a moment: keep what the display has
                del data["pos"], data["dur"]
        self.data = data
        if key != self.last_key or time.time() - self.last_sent >= self.interval:
            self._send(data)
        self.last_key = key

    RETRIES = 3

    def _worker(self):
        while True:
            track, dur, attempt = self.jobs.get()
            if track != self.track:  # skipped already
                continue
            try:
                mood, src = self.moods.lookup(*track, dur)
            except Exception as e:  # noqa: BLE001
                log.warning("music: mood lookup failed: %s: %s", type(e).__name__, e)
                continue
            if src == "pending":  # no model right now (overloaded / limit): try again later
                if attempt < self.RETRIES:
                    wait = max(30.0, self.moods.retry_in() + 5)
                    log.info("music: no model right now, retry %d in %.0f s", attempt + 1, wait)
                    threading.Timer(wait, self.jobs.put, args=((track, dur, attempt + 1),)).start()
                src = "title"
            log.info("music: mood %s (%s)", mood, src)
            if track == self.track and self.source != "list":
                changed = mood != self.mood
                self.mood, self.source = mood, src
                if changed and "mood" in self.data:
                    self._send(dict(self.data, mood=mood))

    def _send(self, data: dict):
        try:
            self.post(WIDGET, data)
        except Exception as e:  # noqa: BLE001
            log.debug("music: send failed: %s", e)
        self.last_sent = time.time()  # on failure: retry on the next interval, not every second
