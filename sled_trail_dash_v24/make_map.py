#!/usr/bin/env python3
"""Makes offline map tiles for Sled Trail Dash from OpenStreetMap data.

Setup:   pip install pillow
Use:     python make_map.py LAT LON RADIUS_KM
Example: python make_map.py 45.33 -79.21 15
Then copy the "map" folder to the top level of a FAT32 TF card.

It downloads the raw map data once and draws the tiles itself, because OpenStreetMap's
own tile server doesn't allow bulk downloads. Map data (c) OpenStreetMap contributors.
Not every snowmobile trail is in OpenStreetMap, and closures and ice conditions are not shown.
"""
import argparse, json, math, os, sys, urllib.parse, urllib.request
from collections import defaultdict
from PIL import Image, ImageDraw

ZOOMS = (13, 15)               # must match ZOOM_WIDE and ZOOM_CLOSE in the sketch
SS = 2                         # draw at 2x, then shrink, for smooth lines
LAND, WATER = "#f4f1e8", "#8fc4ea"
ROADS = {"motorway": ("#d9534f", 5), "trunk": ("#d9534f", 5), "primary": ("#e08a2e", 4),
         "secondary": ("#e0b030", 4), "tertiary": ("#8a8a8a", 3), "unclassified": ("#8a8a8a", 2.5),
         "residential": ("#8a8a8a", 2), "service": ("#b0b0b0", 1.5), "track": ("#8b5a2b", 1.5),
         "path": ("#8b5a2b", 1.2)}
TRAIL = ("#d400a8", 4)         # snowmobile trails


def world(lat, lon, z):
    n, r = 256 * 2 ** z, math.radians(lat)
    return (lon + 180) / 360 * n, (1 - math.log(math.tan(r) + 1 / math.cos(r)) / math.pi) / 2 * n


def download(s, w, n, e, cache):
    if os.path.exists(cache):
        print("Using saved data:", cache)
        with open(cache, encoding="utf-8") as f:
            return json.load(f)
    q = f"""[out:json][timeout:180][bbox:{s},{w},{n},{e}];(
      way[highway~"^({'|'.join(ROADS)})(_link)?$"];way[snowmobile~"^(yes|designated)$"];
      way[natural=water];relation[natural=water];way[waterway~"^(river|stream|canal)$"];
      way[railway=rail];relation[route=snowmobile];);out geom;"""
    print("Downloading map data, this can take a few minutes...")
    req = urllib.request.Request("https://overpass-api.de/api/interpreter",
                                 urllib.parse.urlencode({"data": q}).encode(),
                                 {"User-Agent": "sled-trail-dash-map/2 (personal offline map)"})
    with urllib.request.urlopen(req, timeout=300) as r:
        data = json.load(r)
    if "remark" in data:
        sys.exit("The map server gave up: " + data["remark"] + "\nTry a smaller radius.")
    with open(cache, "w", encoding="utf-8") as f:
        json.dump(data, f)
    return data


def points(geom):
    return [(p["lat"], p["lon"]) for p in geom or [] if p]


def rings(parts):
    """Joins the pieces of a lake shore into closed rings."""
    parts, out = [list(p) for p in parts if len(p) > 1], []
    while parts:
        ring = parts.pop()
        joined = True
        while ring[0] != ring[-1] and joined:
            joined = False
            for i, p in enumerate(parts):
                if p[0] == ring[-1]: ring += p[1:]
                elif p[-1] == ring[-1]: ring += p[-2::-1]
                else: continue
                parts.pop(i); joined = True
                break
        if ring[0] == ring[-1] and len(ring) > 3:
            out.append(ring)
    return out


def features(data):
    """Returns (layer, kind, points, colour, width) in drawing order."""
    out = []
    for el in data["elements"]:
        t = el.get("tags", {})
        if el["type"] == "relation":
            m = [x for x in el.get("members", []) if x["type"] == "way"]
            if t.get("route") == "snowmobile":
                out += [(9, "line", points(x.get("geometry")), *TRAIL) for x in m]
            else:
                for role, layer, col in (("outer", 0, WATER), ("inner", 1, LAND)):
                    out += [(layer, "area", r, col, 0) for r in
                            rings(points(x.get("geometry")) for x in m if (x.get("role") or "outer") == role)]
            continue
        g = points(el.get("geometry"))
        if len(g) < 2:
            continue
        if t.get("natural") == "water":
            out.append((2, "area", g, WATER, 0))
        elif t.get("snowmobile") in ("yes", "designated"):
            out.append((8, "line", g, *TRAIL))
        elif "waterway" in t:
            out.append((3, "line", g, WATER, 1.5 if t["waterway"] == "stream" else 4))
        elif "railway" in t:
            out.append((4, "line", g, "#444444", 1.5))
        elif "highway" in t:
            col, wd = ROADS.get(t["highway"].replace("_link", ""), ("#8a8a8a", 1.5))
            out.append((5 + wd / 10, "line", g, col, wd))
    return sorted((f for f in out if len(f[2]) > 1), key=lambda f: f[0])


def main():
    a = argparse.ArgumentParser(description="Make offline map tiles for Sled Trail Dash")
    a.add_argument("lat", type=float); a.add_argument("lon", type=float); a.add_argument("radius_km", type=float)
    a.add_argument("--out", default="map")
    a = a.parse_args()
    if not 0 < a.radius_km <= 30:
        sys.exit("Use a radius from 1 to 30 km. For more, run it again with another centre: the tiles add up.")
    dlat = a.radius_km / 111.2
    dlon = dlat / math.cos(math.radians(a.lat))
    s, n, w, e = a.lat - dlat, a.lat + dlat, a.lon - dlon, a.lon + dlon
    data = download(s, w, n, e, f"osm_{a.lat}_{a.lon}_{a.radius_km}.json")
    feats = features(data)
    if not feats:
        sys.exit("No map data came back. Check that you typed latitude first, then longitude.")
    total = 0
    for z in ZOOMS:
        x0, y0 = (int(v // 256) for v in world(n, w, z))
        x1, y1 = (int(v // 256) for v in world(s, e, z))
        todo = defaultdict(list)
        scale = 1 if z >= 15 else 0.6
        for _, kind, pts, col, wd in feats:
            p = [world(la, lo, z) for la, lo in pts]
            xs, ys = [q[0] for q in p], [q[1] for q in p]
            for tx in range(max(x0, int((min(xs) - 8) // 256)), min(x1, int((max(xs) + 8) // 256)) + 1):
                for ty in range(max(y0, int((min(ys) - 8) // 256)), min(y1, int((max(ys) + 8) // 256)) + 1):
                    todo[tx, ty].append((kind, p, col, wd * scale))
        for tx in range(x0, x1 + 1):
            os.makedirs(f"{a.out}/{z}/{tx}", exist_ok=True)
            for ty in range(y0, y1 + 1):
                im = Image.new("RGB", (256 * SS, 256 * SS), LAND)
                d = ImageDraw.Draw(im)
                for kind, p, col, wd in todo.get((tx, ty), ()):
                    q = [((x - tx * 256) * SS, (y - ty * 256) * SS) for x, y in p]
                    if kind == "area": d.polygon(q, fill=col)
                    else: d.line(q, fill=col, width=max(1, round(wd * SS)), joint="curve")
                im.resize((256, 256), Image.LANCZOS).save(f"{a.out}/{z}/{tx}/{ty}.jpg", quality=85)
                total += 1
        print(f"Zoom {z} done")
    print(f'{total} tiles made. Copy the "{a.out}" folder to the top level of the TF card.')


if __name__ == "__main__":
    main()
