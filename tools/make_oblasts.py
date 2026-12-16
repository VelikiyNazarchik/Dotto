"""Region maps for the air_alert widget: each oblast split into its districts (raions, 2020 reform).
-> firmware/include/oblasts_gen.h   (shapes)
-> companion/sources/raions.json    (district names per region, in the same order: the companion
                                     tells the device which of them are under alert by position;
                                     + town -> district, alerts for a city come without a district)

Source (not kept in the repo): OCHA "Ukraine - Subnational Administrative Boundaries" (CC BY-IGO),
https://data.humdata.org/dataset/cod-ab-ukr -> ukr_admin_boundaries.geojson.zip, files
ukr_admin2.geojson (districts) and ukr_admincapitals.geojson (towns with their district)

    py tools/make_oblasts.py ukr_admin2.geojson ukr_admincapitals.geojson

Each region is scaled to fit BOX_W x BOX_H pixels (aspect kept), every district simplified
(Douglas-Peucker) and stored as rings of uint8 points in the region's box, with its bounding box.
Kyiv and Sevastopol are one unit each. The city of Kyiv is not part of any Kyiv oblast district,
so it stays a hole in the oblast.
"""
from __future__ import annotations

import json
import math
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "firmware" / "include" / "oblasts_gen.h"
OUT_NAMES = ROOT / "companion" / "sources" / "raions.json"
BOX_W, BOX_H = 100, 70     # keep in sync with air_alert.h
TOLERANCE = 0.6            # px; smaller = more points
MIN_RING_PX = 4.0          # islands smaller than this many square pixels are dropped

# alerts.in.ua uid -> region name in the OCHA data (adm1_name1)
UIDS = {
    "31": "Київ", "14": "Київська", "4": "Вінницька", "8": "Волинська", "9": "Дніпропетровська",
    "28": "Донецька", "10": "Житомирська", "11": "Закарпатська", "12": "Запорізька",
    "13": "Івано-Франківська", "15": "Кіровоградська", "16": "Луганська", "27": "Львівська",
    "17": "Миколаївська", "18": "Одеська", "19": "Полтавська", "5": "Рівненська", "20": "Сумська",
    "21": "Тернопільська", "22": "Харківська", "23": "Херсонська", "3": "Хмельницька",
    "24": "Черкаська", "26": "Чернівецька", "25": "Чернігівська", "29": "Автономна Республіка Крим",
    "30": "Севастополь",
}


def rings_of(geom: dict) -> list[list]:
    polys = geom["coordinates"] if geom["type"] == "MultiPolygon" else [geom["coordinates"]]
    return [r for p in polys for r in p]  # outer rings and holes alike: the fill is even-odd


def area(ring) -> float:
    return abs(sum(x0 * y1 - x1 * y0 for (x0, y0), (x1, y1) in zip(ring, ring[1:] + ring[:1]))) / 2


def dp(pts, tol):
    """Douglas-Peucker, iterative (open polyline)."""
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


def region(districts: list[tuple[str, list]]) -> tuple[int, int, list]:
    """districts: [(name, rings lon/lat)] -> (w, h, [(name, bbox, rings px)])"""
    allpts = [p for _, rings in districts for r in rings for p in r]
    lat0 = sum(p[1] for p in allpts) / len(allpts)
    k = math.cos(math.radians(lat0))
    xs = [p[0] * k for p in allpts]
    ys = [-p[1] for p in allpts]
    x0, y0 = min(xs), min(ys)
    s = min((BOX_W - 1) / (max(xs) - x0), (BOX_H - 1) / (max(ys) - y0))
    w, h = round((max(xs) - x0) * s) + 1, round((max(ys) - y0) * s) + 1
    out = []
    for name, rings in districts:
        prings = []
        for r in rings:
            px = [((lon * k - x0) * s, (-lat - y0) * s) for lon, lat in r]
            if px[0] == px[-1]:
                px = px[:-1]
            if len(px) < 3 or area(px) < MIN_RING_PX:
                continue
            mid = len(px) // 2  # closed ring: start == end would make every distance 0, so two halves
            simple = dp(px[: mid + 1], TOLERANCE)[:-1] + dp(px[mid:] + [px[0]], TOLERANCE)[:-1]
            ring = []
            for x, y in simple:
                q = (min(w - 1, max(0, round(x))), min(h - 1, max(0, round(y))))
                if not ring or ring[-1] != q:
                    ring.append(q)
            if len(ring) >= 3:
                assert len(ring) < 256, len(ring)
                prings.append(ring)
        assert prings, name
        bx = [p[0] for r in prings for p in r]
        by = [p[1] for r in prings for p in r]
        out.append((name, (min(bx), min(by), max(bx), max(by)), prings))
    return w, h, out


def main():
    feats = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))["features"]
    by_region: dict[str, list] = {}
    for f in feats:
        p = f["properties"]
        by_region.setdefault(p["adm1_name1"], []).append((p["adm2_name1"], rings_of(f["geometry"])))

    lines = ["// AUTO-GENERATED by tools/make_oblasts.py. Do not edit.",
             "// Region maps for the air_alert widget: districts (raions) of each region.",
             "// Boundaries: OCHA COD-AB Ukraine (CC BY-IGO), data.humdata.org/dataset/cod-ab-ukr",
             "// district data: rings, each = point count, then x,y pairs in the region box. Even-odd fill.",
             "#pragma once", "#include <stdint.h>", "",
             "struct RaionShape {", "  const uint8_t* data;", "  uint8_t x0, y0, x1, y1;  // bounding box", "};",
             "struct OblastShape {", "  const char* uid;", "  uint8_t w, h, count;", "  const RaionShape* raions;", "};", ""]
    towns: dict[str, dict] = {}
    for f in json.loads(Path(sys.argv[2]).read_text(encoding="utf-8"))["features"]:
        p = f["properties"]
        if p.get("name_1") and p.get("adm2_name1"):
            towns.setdefault(p["adm1_name1"], {})[p["name_1"]] = p["adm2_name1"]
    names, total, table = {}, 0, []
    for uid, oname in UIDS.items():
        w, h, ds = region(sorted(by_region[oname], key=lambda d: d[0]))
        names[uid] = {"raions": [n for n, _, _ in ds], "towns": dict(sorted(towns.get(oname, {}).items()))}
        for i, (name, _, rings) in enumerate(ds):
            data = [len(rings)]
            for r in rings:
                data.append(len(r))
                for x, y in r:
                    data += [x, y]
            total += len(data)
            pts = sum(len(r) for r in rings)
            lines.append(f"static const uint8_t R_{uid}_{i}[] = {{{','.join(map(str, data))}}};  // {name}, {pts} pts")
        lines.append(f"static const RaionShape RAIONS_{uid}[] = {{")
        lines += [f"    {{R_{uid}_{i}, {b[0]}, {b[1]}, {b[2]}, {b[3]}}}," for i, (_, b, _) in enumerate(ds)]
        lines.append("};")
        table.append(f'    {{"{uid}", {w}, {h}, {len(ds)}, RAIONS_{uid}}},')
    lines += ["", "static const OblastShape OBLASTS[] = {", *table, "};", ""]
    OUT.write_text("\n".join(lines), encoding="utf-8")
    OUT_NAMES.write_text(json.dumps(names, ensure_ascii=False, separators=(",", ":")) + "\n", encoding="utf-8")
    print(f"{OUT.relative_to(ROOT)}: {len(UIDS)} regions, {sum(len(v['raions']) for v in names.values())} districts, "
          f"{total} bytes; {sum(len(v['towns']) for v in names.values())} towns")


if __name__ == "__main__":
    main()
