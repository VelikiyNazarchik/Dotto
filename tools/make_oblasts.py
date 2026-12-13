"""Oblast silhouettes for the air_alert widget -> firmware/include/oblasts_gen.h

Sources (not kept in the repo, pass their paths):
  oblasts:     UA_FULL_Ukraine.geojson from https://github.com/EugeneBorshch/ukraine_geojson (OSM data)
  kyiv:        Nominatim lookup of OSM relation 421866 with polygon_geojson=1 (city of Kyiv)
  sevastopol:  Nominatim search "Sevastopol" with polygon_geojson=1
Map data (c) OpenStreetMap contributors, ODbL.

    py tools/make_oblasts.py ua.geojson kyiv.json sevastopol.json

Each region is scaled to fit BOX_W x BOX_H pixels (aspect kept), simplified (Douglas-Peucker) and stored
as rings of uint8 points. The city of Kyiv is cut out of the Kyiv oblast as a hole (even-odd fill).
"""
from __future__ import annotations

import json
import math
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "firmware" / "include" / "oblasts_gen.h"
BOX_W, BOX_H = 84, 62
TOLERANCE = 0.55   # px; smaller = more points
MIN_PART = 0.03    # islands / bits smaller than this share of the main part are dropped

# alerts.in.ua uid -> name in the oblasts file
UIDS = {
    "14": "Київська область", "4": "Вінницька область", "8": "Волинська область",
    "9": "Дніпропетровська область", "28": "Донецька область", "10": "Житомирська область",
    "11": "Закарпатська область", "12": "Запорізька область", "13": "Івано-Франківська область",
    "15": "Кіровоградська область", "16": "Луганська область", "27": "Львівська область",
    "17": "Миколаївська область", "18": "Одеська область", "19": "Полтавська область",
    "5": "Рівненська область", "20": "Сумська область", "21": "Тернопільська область",
    "22": "Харківська область", "23": "Херсонська область", "3": "Хмельницька область",
    "24": "Черкаська область", "26": "Чернівецька область", "25": "Чернігівська область",
    "29": "Автономна Республіка Крим",
}


def outer_rings(geom: dict) -> list[list]:
    polys = geom["coordinates"] if geom["type"] == "MultiPolygon" else [geom["coordinates"]]
    return [p[0] for p in polys]


def all_rings(geom: dict) -> list[list]:
    """The oblasts file keeps islands as extra rings of one Polygon (not holes): take them all,
    shape() drops the small ones."""
    polys = geom["coordinates"] if geom["type"] == "MultiPolygon" else [geom["coordinates"]]
    return [r for p in polys for r in p]


def area(ring) -> float:
    return abs(sum(x0 * y1 - x1 * y0 for (x0, y0), (x1, y1) in zip(ring, ring[1:] + ring[:1]))) / 2


def dp(pts, tol):
    """Douglas-Peucker, iterative."""
    if len(pts) < 3:
        return pts
    keep = [False] * len(pts)
    keep[0] = keep[-1] = True
    stack = [(0, len(pts) - 1)]
    while stack:
        a, b = stack.pop()
        (ax, ay), (bx, by) = pts[a], pts[b]
        dx, dy = bx - ax, by - ay
        n = math.hypot(dx, dy) or 1e-9
        best, idx = -1.0, -1
        for i in range(a + 1, b):
            px, py = pts[i]
            d = abs(dy * (px - ax) - dx * (py - ay)) / n
            if d > best:
                best, idx = d, i
        if best > tol:
            keep[idx] = True
            stack += [(a, idx), (idx, b)]
    return [p for p, k in zip(pts, keep) if k]


def shape(rings_lonlat: list[list], holes: list[list] = ()) -> tuple[int, int, list[list]]:
    main = max(area(r) for r in rings_lonlat)
    rings = [r for r in rings_lonlat if area(r) >= main * MIN_PART] + list(holes)
    lat0 = sum(p[1] for r in rings for p in r) / sum(len(r) for r in rings)
    k = math.cos(math.radians(lat0))
    proj = [[(lon * k, -lat) for lon, lat in r] for r in rings]
    xs = [p[0] for r in proj for p in r]
    ys = [p[1] for r in proj for p in r]
    s = min((BOX_W - 1) / (max(xs) - min(xs)), (BOX_H - 1) / (max(ys) - min(ys)))
    w, h = round((max(xs) - min(xs)) * s) + 1, round((max(ys) - min(ys)) * s) + 1
    out = []
    for r in proj:
        px = [((x - min(xs)) * s, (y - min(ys)) * s) for x, y in r]
        if px[0] == px[-1]:
            px = px[:-1]
        mid = len(px) // 2  # closed ring: start == end would make every distance 0, so two halves
        simple = dp(px[: mid + 1], TOLERANCE)[:-1] + dp(px[mid:] + [px[0]], TOLERANCE)[:-1]
        ring = []
        for x, y in simple:
            q = (min(w - 1, max(0, round(x))), min(h - 1, max(0, round(y))))
            if not ring or ring[-1] != q:
                ring.append(q)
        if len(ring) >= 3:
            assert len(ring) < 256, len(ring)
            out.append(ring)
    return w, h, out


def main():
    ua_path, kyiv_path, sev_path = sys.argv[1:4]
    feats = {f["properties"]["name"]: f["geometry"]
             for f in json.loads(Path(ua_path).read_text(encoding="utf-8"))["features"]}
    kyiv = outer_rings(json.loads(Path(kyiv_path).read_text(encoding="utf-8"))[0]["geojson"])
    sev = next(r["geojson"] for r in json.loads(Path(sev_path).read_text(encoding="utf-8"))
               if r["geojson"]["type"] in ("Polygon", "MultiPolygon"))

    shapes = {"31": shape(kyiv), "30": shape(outer_rings(sev))}
    for uid, name in UIDS.items():
        shapes[uid] = shape(all_rings(feats[name]), holes=kyiv if uid == "14" else ())

    lines = ["// AUTO-GENERATED by tools/make_oblasts.py. Do not edit.",
             "// Region silhouettes for the air_alert widget. Map data (c) OpenStreetMap contributors, ODbL.",
             "// data: rings, each = point count, then x,y pairs (0..w-1, 0..h-1). Even-odd fill.",
             "#pragma once", "#include <stdint.h>", "",
             "struct OblastShape {", "  const char* uid;", "  uint8_t w, h;", "  const uint8_t* data;", "  uint16_t len;", "};", ""]
    total = 0
    for uid, (w, h, rings) in shapes.items():
        data = [len(rings)]
        for r in rings:
            data.append(len(r))
            for x, y in r:
                data += [x, y]
        total += len(data)
        body = ",".join(map(str, data))
        lines.append(f"static const uint8_t OBL_{uid}[] = {{{body}}};  // {w}x{h}, {sum(len(r) for r in rings)} points")
    lines += ["", "static const OblastShape OBLASTS[] = {"]
    lines += [f'    {{"{uid}", {w}, {h}, OBL_{uid}, sizeof OBL_{uid}}},' for uid, (w, h, _) in shapes.items()]
    lines += ["};", ""]
    OUT.write_text("\n".join(lines), encoding="utf-8")
    print(f"{OUT.relative_to(ROOT)}: {len(shapes)} regions, {total} bytes")


if __name__ == "__main__":
    main()
