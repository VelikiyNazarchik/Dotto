"""Claude Code hook for Dotto: tells the desk display when Claude Code finished a task (Stop)
or needs you (Notification). install_hook.py copies it to ~/.dotto and registers it in
~/.claude/settings.json as an async command hook for UserPromptSubmit, Stop and Notification,
so Claude Code never waits for it and it costs no tokens (no model calls, no output).

What reaches the device: the event type, how long the task ran (seconds) and the kind of wait
("permission"). The hook input also carries the prompt, paths and the session id: the prompt and
paths are never used; only "session id -> start time" is kept, in ~/.dotto/hook_state.json.
~/.dotto/hook.log gets one line per call (event, outcome; never the prompt), last 200 lines kept.

  python dotto_hook.py                 (Claude Code runs it: hook JSON on stdin)
  python dotto_hook.py --test [done|alert]   send a test event and print the result
"""
from __future__ import annotations

import json
import os
import socket
import sys
import time
import urllib.request
from pathlib import Path

APP_DIR = Path.home() / ".dotto"
STATE = APP_DIR / "hook_state.json"   # {session_id: time the prompt was sent}
DEVICE = APP_DIR / "device.json"      # {"ip": ...}: last working IP, written by the companion
CONFIG = APP_DIR / "hook_config.json"  # {"host": "dotto.local", "fallback_ip": ""}, by install_hook.py
LOG = APP_DIR / "hook.log"
STATE_TTL = 2 * 86400                  # forget prompts that never got a Stop
LOG_LINES = 200


def _load(path: Path, default):
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return default


def _save_state(state: dict):
    try:
        APP_DIR.mkdir(parents=True, exist_ok=True)
        tmp = STATE.with_suffix(".tmp")
        tmp.write_text(json.dumps(state), encoding="utf-8")
        os.replace(tmp, STATE)
    except OSError:
        pass


def _log(msg: str):
    try:
        lines = LOG.read_text(encoding="utf-8").splitlines()[-(LOG_LINES - 1):] if LOG.exists() else []
        lines.append(time.strftime("%Y-%m-%d %H:%M:%S ") + msg)
        LOG.write_text("\n".join(lines) + "\n", encoding="utf-8")
    except OSError:
        pass


def _targets() -> list[str]:
    out = []
    ip = _load(DEVICE, {}).get("ip")
    if ip:
        out.append(ip)
    cfg = _load(CONFIG, {})
    host = cfg.get("host") or "dotto.local"
    try:
        resolved = socket.getaddrinfo(host, 80, socket.AF_INET)[0][4][0]
        if resolved not in out:
            out.append(resolved)
    except OSError:
        pass
    fb = cfg.get("fallback_ip")
    if fb and fb not in out:
        out.append(fb)
    return out


def post(event: dict) -> str | None:
    body = json.dumps(event, separators=(",", ":")).encode()
    for target in _targets():
        try:
            req = urllib.request.Request(f"http://{target}/api/event", data=body, method="POST",
                                         headers={"Content-Type": "application/json"})
            with urllib.request.urlopen(req, timeout=3) as r:
                if r.status == 200:
                    return target
        except Exception:  # noqa: BLE001  (device off / busy: nothing to do, try the next address)
            continue
    return None


def _wait_kind(data: dict) -> str | None:
    """"permission" when Claude Code waits for an approval or an answer; None to stay quiet.
    The idle reminder ("waiting for your input", a minute after a reply) is skipped: the
    "done" event already covered that."""
    t = str(data.get("notification_type") or "")
    if t in ("permission_prompt", "elicitation_dialog"):
        return "permission"
    if t:
        return None  # idle_prompt, auth_success, ...
    msg = str(data.get("message") or "").lower()
    if "permission" in msg or "approve" in msg:
        return "permission"
    return None


def main() -> int:
    if len(sys.argv) > 1 and sys.argv[1] == "--test":
        kind = sys.argv[2] if len(sys.argv) > 2 else "done"
        ev = ({"type": "alert", "kind": "permission"} if kind == "alert"
              else {"type": "claude_done", "elapsed_sec": 95})
        ev["test"] = True
        target = post(ev)
        print(f"sent to {target}" if target else "device unreachable")
        return 0 if target else 1

    try:
        data = json.load(sys.stdin)
    except ValueError:
        return 0
    event = data.get("hook_event_name")
    sid = str(data.get("session_id") or "")
    now = time.time()

    if event == "UserPromptSubmit":
        state = {k: v for k, v in _load(STATE, {}).items() if now - v < STATE_TTL}
        state[sid] = now
        _save_state(state)
        _log("UserPromptSubmit: start noted")
    elif event == "Stop":
        if data.get("stop_hook_active"):
            _log("Stop: stop_hook_active, skipped")
            return 0
        state = _load(STATE, {})
        start = state.pop(sid, None)
        _save_state(state)
        if start is None:  # unknown start (hook installed mid-task): stay quiet
            _log("Stop: no start for this session, skipped")
        else:
            el = int(now - start)
            target = post({"type": "claude_done", "elapsed_sec": el})
            _log(f"Stop: {el} s -> {target or 'device unreachable'}")
    elif event == "Notification":
        kind = _wait_kind(data)
        if kind:
            target = post({"type": "alert", "kind": kind})
            _log(f"Notification {data.get('notification_type') or '?'}: {target or 'device unreachable'}")
        else:
            _log(f"Notification {data.get('notification_type') or '?'}: skipped")
    else:
        _log(f"{event}: ignored")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:  # noqa: BLE001  (a hook must never break Claude Code)
        _log(f"error: {type(e).__name__}")
        sys.exit(0)
