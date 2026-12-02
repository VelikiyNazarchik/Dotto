# PlatformIO pre-script: builds the LittleFS image contents (firmware/data/) before
# `pio run -t buildfs` / `-t uploadfs`.
#
#  1. web/*.html|css|js  ->  data/www/<file>.gz   (gzip -9; the server sends .gz as-is)
#  2. uploadfs only: the image replaces the whole partition, including /config.json, so the
#     current config is downloaded from the device first and put into the image.
#     Device address: DOTTO_HOST env var, else custom_dotto_host from platformio.ini.
#     Device unreachable -> upload stops, unless DOTTO_FS_FRESH=1 (device starts with defaults).
import gzip
import json
import os
import shutil
import urllib.request
from pathlib import Path

Import("env")  # noqa: F821  (provided by PlatformIO/SCons)

TARGETS = set(COMMAND_LINE_TARGETS)  # noqa: F821
if TARGETS & {"buildfs", "uploadfs", "uploadfsota"}:
    project = Path(env.subst("$PROJECT_DIR"))
    web = project / "web"
    data = Path(env.subst("$PROJECT_DATA_DIR"))
    www = data / "www"
    shutil.rmtree(www, ignore_errors=True)
    www.mkdir(parents=True)

    total_raw = total_gz = 0
    for src in sorted(web.iterdir()):
        if src.suffix not in (".html", ".css", ".js", ".svg", ".ico"):
            continue
        raw = src.read_bytes()
        packed = gzip.compress(raw, compresslevel=9, mtime=0)
        (www / (src.name + ".gz")).write_bytes(packed)
        total_raw += len(raw)
        total_gz += len(packed)
        print(f"web: {src.name} {len(raw)} -> {len(packed)} B gz")
    print(f"web: {total_raw} -> {total_gz} B total")

    cfg_file = data / "config.json"
    cfg_file.unlink(missing_ok=True)
    if TARGETS & {"uploadfs", "uploadfsota"}:
        host = os.environ.get("DOTTO_HOST") or env.GetProjectOption("custom_dotto_host", "dotto.local")
        try:
            with urllib.request.urlopen(f"http://{host}/api/config", timeout=6) as r:
                cfg = json.loads(r.read().decode("utf-8"))
            if not isinstance(cfg, dict) or "playlist" not in cfg:
                raise ValueError("unexpected answer")
            cfg_file.write_text(json.dumps(cfg, ensure_ascii=False, separators=(",", ":")), encoding="utf-8")
            print(f"web: kept the device config ({host}, {len(cfg['playlist'])} widgets)")
        except Exception as e:  # noqa: BLE001
            if os.environ.get("DOTTO_FS_FRESH") == "1":
                print(f"web: device config not read ({e}); DOTTO_FS_FRESH=1, uploading without it")
            else:
                print(f"\nweb: could not read the config from http://{host}/api/config: {e}")
                print("     uploadfs would wipe it. Set DOTTO_HOST=<ip> if mDNS does not resolve,")
                print("     or DOTTO_FS_FRESH=1 to upload anyway and start from the default config.\n")
                env.Exit(1)
