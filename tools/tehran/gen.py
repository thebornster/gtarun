# Grey-box Shahrak-e Gharb slice: OSM + DEM -> SA models, collision, IDE/IPL, IMG.
# Usage: gen.py <osm dir> <dem_slice.json> <out dir>
import glob, json, math, os, struct, sys, xml.etree.ElementTree as ET
from rw import dff, txd, col3, img

OSM, DEM, OUT = sys.argv[1:4]
GAME_X, GAME_Y = 500.0, -2540.0  # slice centre in SA world coordinates (open sea south of Santa Maria Beach)
HALF = 460.0
CHUNKS = 4
CH = 2 * HALF / CHUNKS
GRID = 5.0
BASE_ID = 18631
Z_OFFSET = 4.0  # the lowest DEM sample lands this far above sea level

dem = json.load(open(DEM))
lat0, lon0 = dem['lat0'], dem['lon0']
elev, n = dem['elev'], dem['n']
emin = min(elev)


def to_local(lat, lon):
    return (lon - lon0) * 111320 * math.cos(math.radians(lat0)), (lat - lat0) * 110574


def ground(x, y):
    fx = (x + dem['half']) / (2 * dem['half']) * (n - 1)
    fy = (y + dem['half']) / (2 * dem['half']) * (n - 1)
    fx, fy = max(0, min(n - 1.001, fx)), max(0, min(n - 1.001, fy))
    i, j = int(fy), int(fx)
    ty, tx = fy - i, fx - j
    e = lambda a, b: elev[a * n + b]
    v = (e(i, j) * (1 - tx) + e(i, j + 1) * tx) * (1 - ty) + (e(i + 1, j) * (1 - tx) + e(i + 1, j + 1) * tx) * ty
    return v - emin + Z_OFFSET


nodes, ways = {}, {}
for f in sorted(glob.glob(OSM + '/*.osm')):
    for e in ET.parse(f).getroot():
        if e.tag == 'node':
            nodes[e.get('id')] = to_local(float(e.get('lat')), float(e.get('lon')))
        elif e.tag == 'way':
            ways[e.get('id')] = ([nd.get('ref') for nd in e.findall('nd')], {k.get('k'): k.get('v') for k in e.findall('tag')})

inside = lambda p, m=0: abs(p[0]) < HALF - m and abs(p[1]) < HALF - m


def pip(p, poly):
    x, y = p
    c = False
    for (x1, y1), (x2, y2) in zip(poly, poly[1:] + poly[:1]):
        if (y1 > y) != (y2 > y) and x < (x2 - x1) * (y - y1) / (y2 - y1) + x1:
            c = not c
    return c


def area2(poly):
    return sum(a[0] * b[1] - b[0] * a[1] for a, b in zip(poly, poly[1:] + poly[:1]))


def triangulate(poly):
    """Ear clipping of a simple CCW polygon; returns index triples."""
    idx = list(range(len(poly)))
    out = []
    guard = 0
    while len(idx) > 3 and guard < 10000:
        guard += 1
        for k in range(len(idx)):
            i0, i1, i2 = idx[k - 1], idx[k], idx[(k + 1) % len(idx)]
            a, b, c = poly[i0], poly[i1], poly[i2]
            if (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]) <= 1e-9:
                continue
            if any(pip(poly[j], [a, b, c]) for j in idx if j not in (i0, i1, i2)):
                continue
            out.append((i0, i1, i2))
            idx.pop(k)
            break
        else:
            break
    if len(idx) == 3:
        out.append(tuple(idx))
    return out


class Mesh:
    def __init__(self):
        self.v, self.uv, self.day, self.night, self.t, self.col = [], [], [], [], [], []

    def vert(self, p, rgb, solid=True):
        self.v.append(p)
        self.uv.append((0.5, 0.5))
        self.day.append((*(int(c * 0.72) for c in rgb), 255))
        self.night.append((*(int(c * 0.2) for c in rgb), 255))
        return len(self.v) - 1

    def tri(self, a, b, c, mat, surface=None):
        self.t.append((a, b, c, mat))
        if surface is not None:
            self.col.append((a, b, c, surface))


SUN = (0.45, -0.6, 0.66)
shade = lambda rgb, k: tuple(min(255, int(c * k)) for c in rgb)
MATS = [(255, 255, 255, 255)]
PALETTE = [(226, 216, 198), (205, 195, 178), (236, 232, 222), (190, 174, 156), (214, 204, 188), (172, 160, 150)]

chunks = {(i, j): Mesh() for i in range(CHUNKS) for j in range(CHUNKS)}


def chunk_of(x, y):
    return min(CHUNKS - 1, max(0, int((x + HALF) // CH))), min(CHUNKS - 1, max(0, int((y + HALF) // CH)))


def chunk_origin(c):
    return -HALF + (c[0] + 0.5) * CH, -HALF + (c[1] + 0.5) * CH


# Parks and green areas colour the terrain.
greens = []
for ns, t in ways.values():
    if (t.get('leisure') in ('park', 'garden') or t.get('landuse') in ('grass', 'forest', 'recreation_ground')) and ns[0] == ns[-1]:
        poly = [nodes[x] for x in ns[:-1] if x in nodes]
        if len(poly) > 2 and any(inside(p) for p in poly):
            greens.append(poly)


def is_green(x, y):
    return any(pip((x, y), g) for g in greens)


# Terrain: a GRID-metre heightfield per chunk, plus a cliff down to the seabed along the slice edge.
steps = int(CH / GRID)
for c, m in chunks.items():
    ox, oy = -HALF + c[0] * CH, -HALF + c[1] * CH
    ids = {}
    for a in range(steps + 1):
        for b in range(steps + 1):
            x, y = ox + b * GRID, oy + a * GRID
            col = (96, 132, 70) if is_green(x, y) else (176, 164, 140)
            h = ground(x, y)
            dzx = ground(x + GRID, y) - ground(x - GRID, y)
            dzy = ground(x, y + GRID) - ground(x, y - GRID)
            nrm = (-dzx, -dzy, 2 * GRID)
            k = 0.75 + 0.3 * max(0, sum(p * q for p, q in zip(nrm, SUN)) / math.hypot(*nrm))
            ids[a, b] = m.vert((x, y, h), shade(col, k))
    for a in range(steps):
        for b in range(steps):
            p, q, r, s = ids[a, b], ids[a, b + 1], ids[a + 1, b + 1], ids[a + 1, b]
            surf = 9 if m.day[p][1] > 120 else 0
            m.tri(p, q, r, 0, surf)
            m.tri(p, r, s, 0, surf)
    for side in range(4):
        edge = [(0, b) for b in range(steps + 1)] if side == 0 else \
               [(steps, b) for b in range(steps, -1, -1)] if side == 1 else \
               [(a, 0) for a in range(steps, -1, -1)] if side == 2 else [(a, steps) for a in range(steps + 1)]
        at_rim = (side == 0 and c[1] == 0) or (side == 1 and c[1] == CHUNKS - 1) or \
                 (side == 2 and c[0] == 0) or (side == 3 and c[0] == CHUNKS - 1)
        if not at_rim:
            continue
        for (a0, b0), (a1, b1) in zip(edge, edge[1:]):
            t0, t1 = m.v[ids[a0, b0]], m.v[ids[a1, b1]]
            out = [(0, -1), (0, 1), (-1, 0), (1, 0)][side]
            def foot(t):
                if t[2] > 15:
                    return (t[0], t[1], -25.0)
                run = (t[2] + 3) * 3
                return (t[0] + out[0] * run, t[1] + out[1] * run, -3.0)
            low = t0[2] <= 15 and t1[2] <= 15
            cl = (194, 178, 140) if low else (140, 124, 104)
            u0, u1 = m.vert(t0, cl), m.vert(t1, cl)
            d0, d1 = m.vert(foot(t0), shade(cl, 0.8)), m.vert(foot(t1), shade(cl, 0.8))
            m.tri(u0, d0, d1, 0, 0)
            m.tri(u0, d1, u1, 0, 0)

# Roads: ribbons draped on the terrain.
WIDTH = {'trunk': 24, 'trunk_link': 9, 'primary': 18, 'secondary': 16, 'secondary_link': 8, 'tertiary': 12,
         'tertiary_link': 7, 'residential': 8, 'living_street': 6, 'service': 5, 'unclassified': 7,
         'footway': 2.5, 'pedestrian': 5, 'cycleway': 2.5, 'busway': 7}
ORDER = list(WIDTH)
for ns, t in ways.values():
    hw = t.get('highway')
    if hw not in WIDTH or t.get('tunnel') == 'yes' or t.get('area') == 'yes':
        continue
    pts = [nodes[x] for x in ns if x in nodes]
    dense = []
    for p, q in zip(pts, pts[1:]):
        k = max(1, int(math.dist(p, q) / 6))
        dense += [(p[0] + (q[0] - p[0]) * i / k, p[1] + (q[1] - p[1]) * i / k) for i in range(k)]
    if pts:
        dense.append(pts[-1])
    w = WIDTH[hw] / 2
    lift = 0.12 + 0.01 * (len(ORDER) - ORDER.index(hw))
    foot = hw in ('footway', 'pedestrian', 'cycleway')
    colr = (150, 144, 134) if foot else (64, 64, 66)
    for p, q in zip(dense, dense[1:]):
        mid = ((p[0] + q[0]) / 2, (p[1] + q[1]) / 2)
        if not inside(mid, 1):
            continue
        dx, dy = q[0] - p[0], q[1] - p[1]
        L = math.hypot(dx, dy) or 1
        nx, ny = -dy / L * w, dx / L * w
        m = chunks[chunk_of(*mid)]
        quad = [(p[0] + nx, p[1] + ny), (p[0] - nx, p[1] - ny), (q[0] - nx, q[1] - ny), (q[0] + nx, q[1] + ny)]
        quad = [(max(-HALF, min(HALF, x)), max(-HALF, min(HALF, y))) for x, y in quad]
        ids = [m.vert((x, y, ground(x, y) + lift), colr) for x, y in quad]
        m.tri(ids[0], ids[1], ids[2], 0, 4 if foot else 1)
        m.tri(ids[0], ids[2], ids[3], 0, 4 if foot else 1)

# Buildings: extruded footprints with flat roofs.
LEVELS = {'apartments': 5, 'residential': 4, 'house': 2, 'school': 3, 'university': 4, 'commercial': 4,
          'retail': 3, 'office': 7, 'hospital': 5, 'mosque': 2, 'garage': 1, 'roof': 1}
nb = 0
for wid, (ns, t) in ways.items():
    if 'building' not in t or ns[0] != ns[-1]:
        continue
    poly = [nodes[x] for x in ns[:-1] if x in nodes]
    if len(poly) < 3:
        continue
    cen = (sum(p[0] for p in poly) / len(poly), sum(p[1] for p in poly) / len(poly))
    if not inside(cen, 3) or not all(inside(p, 0.5) for p in poly):
        continue
    if area2(poly) < 0:
        poly.reverse()
    seed = int(wid) * 2654435761 & 0xFFFFFFFF
    try:
        height = float(t['height'].split()[0]) if 'height' in t else \
                 float(t['building:levels']) * 3.2 + 1 if 'building:levels' in t else None
    except ValueError:
        height = None
    if not height:
        height = (LEVELS.get(t['building'], 4) + (seed >> 8) % 3 - 1) * 3.2 + 1
    base = min(ground(*p) for p in poly) - 2
    top = max(ground(*p) for p in poly) + height
    rgb = PALETTE[seed % len(PALETTE)]
    m = chunks[chunk_of(*cen)]
    for p, q in zip(poly, poly[1:] + poly[:1]):
        dx, dy = q[0] - p[0], q[1] - p[1]
        L = math.hypot(dx, dy) or 1
        k = 0.62 + 0.42 * max(0, (dy / L * SUN[0] - dx / L * SUN[1]))
        c = shade(rgb, k)
        a, b = m.vert((p[0], p[1], base), shade(c, 0.85)), m.vert((q[0], q[1], base), shade(c, 0.85))
        cc, d = m.vert((q[0], q[1], top), c), m.vert((p[0], p[1], top), c)
        m.tri(a, b, cc, 0, 4)
        m.tri(a, cc, d, 0, 4)
    roof = [m.vert((x, y, top), (168, 166, 160)) for x, y in poly]
    for i0, i1, i2 in triangulate(poly):
        m.tri(roof[i0], roof[i1], roof[i2], 0, 4)
    nb += 1

# Part of the nearest chunk model: SA's atomic model store (14000) has only ~20 free slots.
def causeway():
    path = [(150 - GAME_X, -1950 - GAME_Y), (20 - GAME_X, -2070 - GAME_Y), (20 - GAME_X, -2960 - GAME_Y),
            (75 - GAME_X, -2960 - GAME_Y)]
    deck = lambda i, n: 3.0 if i < len(path) - 2 or n == 0 else 3.0 + (ground(*path[-1]) + 0.3 - 3.0) * n
    for i, (p, q) in enumerate(zip(path, path[1:])):
        L = math.dist(p, q)
        k = max(1, int(L / 180) + 1)
        for j in range(k):
            a = (p[0] + (q[0] - p[0]) * j / k, p[1] + (q[1] - p[1]) * j / k)
            b = (p[0] + (q[0] - p[0]) * (j + 1) / k, p[1] + (q[1] - p[1]) * (j + 1) / k)
            za, zb = deck(i, j / k), deck(i, (j + 1) / k)
            m = chunks[chunk_of((a[0] + b[0]) / 2, (a[1] + b[1]) / 2)]
            dx, dy = b[0] - a[0], b[1] - a[1]
            nx, ny = -dy / math.dist(a, b) * 6, dx / math.dist(a, b) * 6
            ext = (dx / math.dist(a, b) * 6, dy / math.dist(a, b) * 6)
            a2, b2 = (a[0] - ext[0], a[1] - ext[1]), (b[0] + ext[0], b[1] + ext[1])
            top = [(a2[0] + nx, a2[1] + ny, za), (a2[0] - nx, a2[1] - ny, za), (b2[0] - nx, b2[1] - ny, zb),
                   (b2[0] + nx, b2[1] + ny, zb)]
            t = [m.vert(v, (64, 64, 66)) for v in top]
            m.tri(t[0], t[1], t[2], 0, 1)
            m.tri(t[0], t[2], t[3], 0, 1)
            for u, v in ((0, 3), (2, 1)):
                pu, pv = top[u], top[v]
                ids = [m.vert(pu, (150, 140, 125)), m.vert(pv, (150, 140, 125)),
                       m.vert((pv[0], pv[1], -4), (90, 85, 75)), m.vert((pu[0], pu[1], -4), (90, 85, 75))]
                m.tri(ids[0], ids[2], ids[1], 0, 7)
                m.tri(ids[0], ids[3], ids[2], 0, 7)


causeway()
os.makedirs(OUT, exist_ok=True)
entries, ide, ipl, cols = [], ['objs'], ['inst'], b''
white = bytes([255, 255, 255, 255]) * 16
entries.append(('thr_grey.txd', txd('thr_white', 4, 4, white)))
for k, (c, m) in enumerate(sorted(chunks.items())):
    if not m.t:
        continue
    name = 'thr_%d%d' % c
    ox, oy = chunk_origin(c)
    verts = [(x - ox, y - oy, z) for x, y, z in m.v]
    entries.append((name + '.dff', dff(verts, m.uv, m.day, m.night, m.t, MATS, 'thr_white')))
    used = sorted({i for f in m.col for i in f[:3]})
    remap = {i: j for j, i in enumerate(used)}
    cols += col3(name, [verts[i] for i in used], [(remap[a], remap[b], remap[cc], s) for a, b, cc, s in m.col])
    ide.append('%d, %s, thr_grey, 299, 0' % (BASE_ID + k, name))
    ipl.append('%d, %s, 0, %.3f, %.3f, 0.0, 0, 0, 0, 1, -1' % (BASE_ID + k, name, GAME_X + ox, GAME_Y + oy))
    print(name, 'verts', len(m.v), 'tris', len(m.t), 'col faces', len(m.col))
entries.append(('thr_col.col', cols))
open(os.path.join(OUT, 'tehran.img'), 'wb').write(img(entries))
open(os.path.join(OUT, 'tehran.ide'), 'w').write('\r\n'.join(ide + ['end', '']))
open(os.path.join(OUT, 'tehran.ipl'), 'w').write('\r\n'.join(ipl + ['end', '']))
print('buildings', nb, 'greens', len(greens))
