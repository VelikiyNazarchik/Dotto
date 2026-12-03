"""Adds the Dotto hook to Claude Code (~/.claude/settings.json), keeping everything else.

  python companion/install_hook.py            install or update
  python companion/install_hook.py --remove   take the Dotto hooks out again

Before changing settings.json it saves a copy next to it:
~/.claude/settings.json.dotto-backup-<date>-<time>. Only entries whose command runs
dotto_hook.py are ever added or removed; other hooks and settings are left as they are.
A settings.json that is not valid JSON is not touched at all.
"""
from __future__ import annotations

import json
import os
import shutil
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
APP_DIR = Path.home() / ".dotto"
SETTINGS = Path.home() / ".claude" / "settings.json"
EVENTS = ("UserPromptSubmit", "Stop", "Notification")
MARK = "dotto_hook.py"


def _q(p: Path) -> str:
    s = p.as_posix()  # forward slashes work in Git Bash, PowerShell and cmd
    return f'"{s}"' if " " in s else s


def _hook_command() -> str:
    APP_DIR.mkdir(parents=True, exist_ok=True)
    # A copy under ~/.dotto: the repo path has Cyrillic in it, the hook command should not.
    hook = APP_DIR / "dotto_hook.py"
    shutil.copy2(HERE / "dotto_hook.py", hook)
    # Where to find the device: same settings as the companion.
    cfg = {}
    for name in ("config.json", "config.example.json"):
        try:
            cfg = json.loads((HERE / name).read_text(encoding="utf-8"))
            break
        except (OSError, ValueError):
            continue
    (APP_DIR / "hook_config.json").write_text(
        json.dumps({"host": cfg.get("host", "dotto.local"), "fallback_ip": cfg.get("fallback_ip", "")}),
        encoding="utf-8")
    venv = APP_DIR / "venv" / "Scripts" / "python.exe"
    python = venv if venv.exists() else Path(sys.executable)
    return f"{_q(python)} {_q(hook)}"


def _strip_ours(groups: list) -> list:
    out = []
    for g in groups:
        if not isinstance(g, dict) or not isinstance(g.get("hooks"), list):
            out.append(g)  # not ours, keep as is
            continue
        hooks = [h for h in g["hooks"] if MARK not in str(h.get("command", "") if isinstance(h, dict) else "")]
        if hooks or not g["hooks"]:
            out.append({**g, "hooks": hooks})
    return out


def main() -> int:
    remove = "--remove" in sys.argv[1:]
    try:
        raw = SETTINGS.read_text(encoding="utf-8") if SETTINGS.exists() else "{}"
        data = json.loads(raw or "{}")
    except (OSError, ValueError) as e:
        print(f"{SETTINGS} could not be read as JSON ({e}); nothing changed.")
        return 1
    if not isinstance(data, dict) or not isinstance(data.get("hooks", {}), dict):
        print(f"{SETTINGS} has an unexpected shape; nothing changed.")
        return 1

    if SETTINGS.exists():
        backup = SETTINGS.with_name(f"settings.json.dotto-backup-{time.strftime('%Y%m%d-%H%M%S')}")
        shutil.copy2(SETTINGS, backup)
        print(f"backup: {backup}")

    hooks = data.setdefault("hooks", {})
    cmd = None if remove else _hook_command()
    for ev in EVENTS:
        groups = _strip_ours(hooks.get(ev, []) if isinstance(hooks.get(ev), list) else [])
        if cmd:
            groups.append({"hooks": [{"type": "command", "command": cmd, "async": True, "timeout": 15}]})
        if groups:
            hooks[ev] = groups
        else:
            hooks.pop(ev, None)
    if not hooks:
        data.pop("hooks")

    SETTINGS.parent.mkdir(parents=True, exist_ok=True)
    tmp = SETTINGS.with_name("settings.json.dotto-tmp")
    tmp.write_text(json.dumps(data, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    json.loads(tmp.read_text(encoding="utf-8"))  # never replace settings.json with broken JSON
    os.replace(tmp, SETTINGS)
    if remove:
        print("Dotto hooks removed.")
    else:
        print(f"Dotto hooks added for {', '.join(EVENTS)}:\n  {cmd}")
        print("Claude Code picks them up in new sessions (and usually right away).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
