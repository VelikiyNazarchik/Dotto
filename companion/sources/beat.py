"""Beat for the music_eyes widget: listens to what goes to the speakers (WASAPI loopback, stays
on this PC), ~47 times a second works out loudness, bass and whether a beat just hit, and sends
that to the device as a tiny UDP packet (~12 a second, right away on a beat). Only while a song is playing (not voice messages /
videos the music watcher skips).

Packet to UDP port 4211, 6 bytes:  "DB" seq flags level bass
  flags bit 0 = a beat since the previous packet; level, bass = 0..255 (auto-gain: relative to
  the recent loudest, so the volume setting does not matter)
"""
from __future__ import annotations

import logging
import socket
import struct
import threading
import time
import warnings

log = logging.getLogger("dotto")

PORT = 4211
RATE = 48000
BLOCK = 1024                   # ~21 ms at 48 kHz
BASS_HZ = (40, 160)            # kick drum / bass line
HISTORY = 45                   # ~1 s of blocks: the "usual" bass level a beat must stand out from
BEAT_RATIO = 1.45              # a beat: bass this much above the last second's average...
BEAT_GAP = 0.23                # ...and not sooner than this after the previous one (max ~260 bpm)
SEND_EVERY = 4                 # send every 4th block (~12 packets/s), and at once on a beat


class BeatWatcher(threading.Thread):
    def __init__(self, device_ip, active, cfg: dict):
        """device_ip() -> current device IP or None; active() -> a song is playing right now."""
        super().__init__(name="beat", daemon=True)
        self.device_ip, self.active = device_ip, active
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.seq = 0
        self.ip, self.ip_at = None, 0.0

    def run(self):
        import numpy as np
        import soundcard as sc

        warnings.filterwarnings("ignore", module="soundcard")  # "data discontinuity" chatter
        log.info("beat: listening to the speakers while music plays")
        fails = 0
        while True:
            if not self.active():
                time.sleep(0.5)
                continue
            try:
                spk = sc.default_speaker()
                mic = sc.get_microphone(id=str(spk.name), include_loopback=True)
                with mic.recorder(samplerate=RATE, channels=2, blocksize=BLOCK) as rec:
                    self._listen(rec, np)
                fails = 0
            except Exception as e:  # noqa: BLE001  (device changed / unplugged: reopen)
                fails += 1
                if fails in (1, 20):
                    log.warning("beat: %s: %s", type(e).__name__, e)
                time.sleep(2)

    def _listen(self, rec, np):
        freqs = np.fft.rfftfreq(BLOCK, 1 / RATE)
        bass_bins = (freqs >= BASS_HZ[0]) & (freqs <= BASS_HZ[1])
        window = np.hanning(BLOCK).astype(np.float32)
        hist = []
        peak_level = peak_bass = 1e-6
        last_beat = 0.0
        beat_pending = False
        n = 0
        idle_since = None
        while True:
            if not self.active():  # paused / stopped: release the device after a few seconds
                idle_since = idle_since or time.time()
                if time.time() - idle_since > 3:
                    self._send(0, 0, False)
                    return
            else:
                idle_since = None
            block = rec.record(numframes=BLOCK)
            mono = block.mean(axis=1) if block.ndim == 2 else block
            if len(mono) < BLOCK:
                continue
            level = float(np.sqrt(np.mean(mono ** 2)))
            spec = np.abs(np.fft.rfft(mono[:BLOCK] * window))
            bass = float(np.sum(spec[bass_bins] ** 2))

            # auto-gain: the loudest of the last ~20 s is "full"
            peak_level = max(level, peak_level * 0.9985)
            peak_bass = max(bass, peak_bass * 0.9985)

            now = time.time()
            avg = sum(hist) / len(hist) if hist else bass
            if (len(hist) >= HISTORY // 2 and bass > avg * BEAT_RATIO and bass > peak_bass * 0.12
                    and now - last_beat > BEAT_GAP):
                last_beat = now
                beat_pending = True
            hist.append(bass)
            if len(hist) > HISTORY:
                hist.pop(0)

            n += 1
            if beat_pending or n % SEND_EVERY == 0:
                quiet = level < 1e-4  # silence between tracks
                self._send(0 if quiet else int(255 * min(1.0, level / peak_level)),
                           0 if quiet else int(255 * min(1.0, (bass / peak_bass) ** 0.5)), beat_pending)
                beat_pending = False

    def _send(self, level: int, bass: int, beat: bool):
        now = time.time()
        if now - self.ip_at > 10:  # the IP rarely changes; don't resolve 12 times a second
            self.ip, self.ip_at = self.device_ip(), now
        if not self.ip:
            return
        self.seq = (self.seq + 1) & 0xFF
        try:
            self.sock.sendto(struct.pack("<2sBBBB", b"DB", self.seq, 1 if beat else 0, level, bass), (self.ip, PORT))
        except OSError:
            self.ip_at = 0  # resolve again next time
