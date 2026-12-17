# Hormozan complex prototype: modelled ground cover, towers at measured floor counts, garden and street props -> SA IMG/IDE/IPL.
# Usage: hormozan.py <out dir>   (needs Pillow, numpy, opencv and shapely >= 2.1; reads data/osm, data/dem_hormozan.json, data/sat)
import glob, json, math, os, random, sys, xml.etree.ElementTree as ET
import numpy as np
from PIL import Image, ImageFilter
from rw import dff, txd_mips, col3, img
import cover
import textures

OUT = sys.argv[1]
GAME_X, GAME_Y = 500.0, -2540.0  # island centre in SA world coordinates (open sea south of Santa Maria Beach)
BASE_ID = 18631
Z_OFFSET = 4.0  # the lowest DEM sample lands this far above sea level
NCX, NCY = 8, 6
GRID = 4.0
FLOOR = 3.1

# Floors measured from roof displacement in the satellite image, calibrated on tower 3 = 20 (Negin checks out at 20).
FLOORS = {'1': 20, '2': 19, '3': 20, '4': 19, '5': 23, '6': 24, '7': 21, '8': 21, '9': 18, '10': 19, '11': 25,
          '12': 19, '14': 16, '15': 17, '16': 13, '17': 22, '18': 13}
STYLE = {'3': 'beige', '4': 'beige', '5': 'white', '6': 'white', '7': 'white', '9': 'grey', '10': 'grey',
         '14': 'grey', '15': 'grey', '16': 'grey', '17': 'grey', '18': 'grey', 'negin': 'beige'}

dem = json.load(open('data/dem_hormozan.json'))
LAT0, LAT1, LON0, LON1 = dem['lat0'], dem['lat1'], dem['lon0'], dem['lon1']
LATC, LONC = (LAT0 + LAT1) / 2, (LON0 + LON1) / 2
KX, KY = 111320 * math.cos(math.radians(LATC)), 110574
HX, HY = (LON1 - LON0) * KX / 2 - 2, (LAT1 - LAT0) * KY / 2 - 2
CW, CHH = 2 * HX / NCX, 2 * HY / NCY
emin = min(dem['elev'])


def to_local(lat, lon):
    return (lon - LONC) * KX, (lat - LATC) * KY


def dem_ground(x, y):
    n = dem['n']
    fx = max(0, min(n - 1.001, (x / KX + LONC - LON0) / (LON1 - LON0) * (n - 1)))
    fy = max(0, min(n - 1.001, (y / KY + LATC - LAT0) / (LAT1 - LAT0) * (n - 1)))
    i, j, ty, tx = int(fy), int(fx), fy - int(fy), fx - int(fx)
    e = lambda a, b: dem['elev'][a * n + b]
    v = (e(i, j) * (1 - tx) + e(i, j + 1) * tx) * (1 - ty) + (e(i + 1, j) * (1 - tx) + e(i + 1, j + 1) * tx) * ty
    return v - emin + Z_OFFSET


# Level platforms the garden features stand on (circles, and the court as a polygon), blended into the slope over PAD_BLEND m.
PAD_CIRCLES = [((50.9, 35.1), 8.5), ((110.0, 4.6), 10.5), ((78.0, -22.7), 11.5), ((112.0, -33.5), 8.5), ((-157.9, -109.1), 6.5)]
PAD_COURT = [(-120.8, -20.6), (-105.3, -9.4), (-84.0, -40.8), (-100.1, -52.6)]
PAD_BLEND = 5.0
pads = [(lambda p, c=c, r=r: math.dist(p, c) - r, dem_ground(*c)) for c, r in PAD_CIRCLES]


def court_dist(p):
    cx = sum(q[0] for q in PAD_COURT) / 4
    cy = sum(q[1] for q in PAD_COURT) / 4
    d = []
    for a, b in zip(PAD_COURT, PAD_COURT[1:] + PAD_COURT[:1]):
        nx, ny = b[1] - a[1], a[0] - b[0]
        L = math.hypot(nx, ny)
        sgn = 1 if (cx - a[0]) * nx + (cy - a[1]) * ny < 0 else -1
        d.append(sgn * ((p[0] - a[0]) * nx + (p[1] - a[1]) * ny) / L)
    return max(d)


pads.append((court_dist, dem_ground(sum(q[0] for q in PAD_COURT) / 4, sum(q[1] for q in PAD_COURT) / 4)))


def ground(x, y):
    v = dem_ground(x, y)
    for dist, z in pads:
        d = dist((x, y))
        if d < PAD_BLEND:
            w = 1.0 if d <= 0 else 1 - d / PAD_BLEND
            w = w * w * (3 - 2 * w)
            v = v * (1 - w) + z * w
    return v


# Satellite mosaics (Web Mercator z19 tiles, same tile range) and local metres -> mosaic pixels.
TX0, TY0 = map(int, open('data/sat/README.txt').read().split(':')[1].split()[:2])


def sat_px(x, y):
    lat, lon = y / KY + LATC, x / KX + LONC
    z = 2 ** 19
    return ((lon + 180) / 360 * z - TX0) * 256, ((1 - math.asinh(math.tan(math.radians(lat))) / math.pi) / 2 * z - TY0) * 256


# The 2019 Wayback capture has far less tower lean and shadow than the current one, so it is the base. The current one,
# colour-matched, fills its missing tile and the lots that were still construction sites in 2019 (local-metre boxes).
SAT_CURRENT = [(-300, 40, -140, 140), (60, -145, 150, -78), (-90, -200, 12, -100)]
sat19 = Image.open('data/sat/wayback4383.jpg').convert('RGB')
a19, acur = np.asarray(sat19, float), np.asarray(Image.open('data/sat/mosaic.jpg').convert('RGB'), float)
valid = a19.reshape(8, 256, 10, 256, 3).mean(axis=(1, 3, 4)) > 4
mask = Image.fromarray((~valid).repeat(256, 0).repeat(256, 1).astype(np.uint8) * 255)
for x0, y0, x1, y1 in SAT_CURRENT:
    (u0, v1), (u1, v0) = sat_px(x0, y0), sat_px(x1, y1)
    mask.paste(255, (int(u0), int(v0), int(u1), int(v1)))
ok = valid.repeat(256, 0).repeat(256, 1)
acur = (acur - acur[ok].mean(0)) / acur[ok].std(0) * a19[ok].std(0) + a19[ok].mean(0)
sat = Image.composite(Image.fromarray(acur.clip(0, 255).astype(np.uint8)), sat19, mask.filter(ImageFilter.GaussianBlur(12)))


nodes, node_tags, ways = {}, {}, {}
for f in sorted(glob.glob('data/osm/*.osm')):
    for e in ET.parse(f).getroot():
        if e.tag == 'node':
            nodes[e.get('id')] = to_local(float(e.get('lat')), float(e.get('lon')))
            if e.find('tag') is not None:
                node_tags[e.get('id')] = {k.get('k'): k.get('v') for k in e.findall('tag')}
        elif e.tag == 'way':
            ways[e.get('id')] = ([nd.get('ref') for nd in e.findall('nd')], {k.get('k'): k.get('v') for k in e.findall('tag')})

# Buildings OSM lacks, traced from the 2019 capture (roof outlines moved back by the lean): the community building
# in the middle of the complex and its rotunda.
TRACED = {'club': ([(-23.6, 58.7), (-7.1, 68.0), (19.5, 34.9), (6.6, 28.9), (-8.3, 17.2), (-11.1, 21.6), (-19.6, 35.3), (-22.0, 45.8)], 2),
          'rotunda': ([(-16.4 + 7 * math.cos(a * math.pi / 12), 26.0 + 7 * math.sin(a * math.pi / 12)) for a in range(24)], 1)}
for name, (poly, levels) in TRACED.items():
    ids = []
    for i, (x, y) in enumerate(poly):
        nodes['%s_%d' % (name, i)] = (x - 1.9, y + 0.3)
        ids.append('%s_%d' % (name, i))
    ways[name] = (ids + ids[:1], {'building': 'yes', 'building:levels': str(levels)})

inside = lambda p, m=0: abs(p[0]) < HX - m and abs(p[1]) < HY - m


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


# Materials, one texture each, shared by every model through one TXD: the facades, a plain white and the ground surfaces.
FACADES = ['beige', 'white', 'grey', 'light']
MAT_OF = {s: i for i, s in enumerate(FACADES)}
MAT_PLAIN, MAT_ASPHALT, MAT_STONE, MAT_BRICK, MAT_GRASS, MAT_BED, MAT_CURB, MAT_SAND, MAT_PAVERS, MAT_WALL, MAT_HEDGE = range(4, 15)
# Ground textures and the metres one tile covers.
GROUND_TEX = [('hmz_asphalt', textures.asphalt, 4.0), ('hmz_stone', textures.stone, 4.0), ('hmz_brick', textures.brick, 3.2),
              ('hmz_grass', textures.grass, 4.0), ('hmz_bed', textures.bed, 4.0), ('hmz_curb', textures.curb, 1.0),
              ('hmz_sand', textures.sand, 3.0), ('hmz_pavers', textures.pavers, 2.0), ('hmz_wall', textures.wallstone, 2.0),
              ('hmz_hedge', textures.hedge, 1.5)]
TEX_M = {MAT_ASPHALT + i: g[2] for i, g in enumerate(GROUND_TEX)}
# Facade tiles straightened from the reference photos: source corners (TL, TR, BR, BL) of a block 6 floors tall
# whose sides fall on matching piers, so the tile repeats; the last field is that block's width in metres.
FACADE_SRC = {
    'beige': ('TowerN-3-Hormozan.jpg', [(717, 1080), (1079, 1093), (1130, 1603), (762, 1590)], 13.2),
    'white': ('TowerN5-Hormozan.jpg', [(500, 462), (673, 462), (679, 704), (486, 704)], 13.4),
    'grey': ('Hormozan-street-entry(towers 10,9).png', [(204, 240), (275, 258), (259, 570), (189, 552)], 4.2),
    'light': ('Towers-hormozan-birdsview-2.jpg', [(773, 488), (892, 491), (893, 671), (778, 668)], 12.4),
}
TILE_FLOORS = 6
TILE_W = {k: v[2] for k, v in FACADE_SRC.items()}


def mips(im):
    levels = []
    while True:
        levels.append((im.width, im.height, im.convert('RGBA').tobytes('raw', 'BGRA')))
        if min(im.width, im.height) <= 4:
            return levels
        im = im.resize((im.width // 2, im.height // 2), Image.BOX)


def rectify(src, quad, size):
    """Perspective-maps the source quad (TL, TR, BR, BL) onto a size[0] x size[1] image."""
    w, h = size
    a, b = [], []
    for (x, y), (X, Y) in zip([(0, 0), (w, 0), (w, h), (0, h)], quad):
        a += [[x, y, 1, 0, 0, 0, -X * x, -X * y], [0, 0, 0, x, y, 1, -Y * x, -Y * y]]
        b += [X, Y]
    coef = np.linalg.solve(np.array(a, float), np.array(b, float))
    return src.transform(size, Image.PERSPECTIVE, tuple(coef), Image.BICUBIC)


def facade(style):
    name, quad, _ = FACADE_SRC[style]
    return mips(rectify(Image.open('data/hormozan_refs/' + name).convert('RGB'), quad, (512, 512)))


MAT_TEX = ([('hmz_f_' + s, facade(s)) for s in FACADES] + [('hmz_plain', mips(Image.new('RGB', (8, 8), (255, 255, 255))))]
           + [(name, mips(make())) for name, make, _ in GROUND_TEX])


class Mesh:
    def __init__(self):
        self.v, self.uv, self.day, self.night, self.t, self.col = [], [], [], [], [], []

    def vert(self, p, uv, rgb, night=None):
        self.v.append(p)
        self.uv.append(uv)
        self.day.append((*rgb, 255))
        self.night.append((*(night or tuple(int(c * 0.3) for c in rgb)), 255))
        return len(self.v) - 1

    def tri(self, a, b, c, mat, surface=None):
        self.t.append((a, b, c, mat))
        if surface is not None:
            self.col.append((a, b, c, surface))


chunks = {(i, j): Mesh() for i in range(NCX) for j in range(NCY)}
chunk_of = lambda x, y: (min(NCX - 1, max(0, int((x + HX) // CW))), min(NCY - 1, max(0, int((y + HY) // CHH))))
chunk_origin = lambda c: (-HX + (c[0] + 0.5) * CW, -HY + (c[1] + 0.5) * CHH)
SUN = (0.45, -0.6, 0.66)

# Terrain: a GRID-metre heightfield per chunk just under the modelled ground, and a cliff to the seabed at the rim.
for c, m in chunks.items():
    ox, oy = -HX + c[0] * CW, -HY + c[1] * CHH
    nxs, nys = int(math.ceil(CW / GRID)), int(math.ceil(CHH / GRID))
    ids = {}
    for a in range(nys + 1):
        for b in range(nxs + 1):
            x, y = ox + CW * b / nxs, oy + CHH * a / nys
            ids[a, b] = m.vert((x, y, ground(x, y) - 0.1), (x / 4, y / 4), (190, 190, 190))
    for a in range(nys):
        for b in range(nxs):
            p, q, r, s_ = ids[a, b], ids[a, b + 1], ids[a + 1, b + 1], ids[a + 1, b]
            m.tri(p, q, r, MAT_STONE, 0)
            m.tri(p, r, s_, MAT_STONE, 0)
    rim = []
    if c[1] == 0:
        rim.append([ids[0, b] for b in range(nxs + 1)])
    if c[1] == NCY - 1:
        rim.append([ids[nys, b] for b in range(nxs, -1, -1)])
    if c[0] == 0:
        rim.append([ids[a, 0] for a in range(nys, -1, -1)])
    if c[0] == NCX - 1:
        rim.append([ids[a, nxs] for a in range(nys + 1)])
    for edge in rim:
        for i0, i1 in zip(edge, edge[1:]):
            t0, t1 = m.v[i0], m.v[i1]
            cl = (140, 124, 104)
            u0, u1 = m.vert(t0, (0.5, 0.5), cl), m.vert(t1, (0.5, 0.5), cl)
            d0 = m.vert((t0[0], t0[1], -25.0), (0.5, 0.5), (100, 90, 76))
            d1 = m.vert((t1[0], t1[1], -25.0), (0.5, 0.5), (100, 90, 76))
            m.tri(u0, d0, d1, MAT_PLAIN, 0)
            m.tri(u0, d1, u1, MAT_PLAIN, 0)

# Buildings: extruded footprints with photo facades tiled from the ground up.
LEVELS = {'apartments': 5, 'residential': 4, 'house': 2, 'school': 3, 'university': 4, 'commercial': 4, 'yes': 3}


def building_key(t):
    name = t.get('name', '').translate(str.maketrans('۰۱۲۳۴۵۶۷۸۹', '0123456789'))
    return 'negin' if 'نگین' in name else name


def floors_of(t):
    key = building_key(t)
    if key in FLOORS:
        return FLOORS[key]
    if 'building:levels' in t:
        return int(float(t['building:levels']))
    if 'height' in t:
        return max(1, round(float(t['height'].split()[0]) / FLOOR))
    return LEVELS.get(t['building'], 3)


nb = 0
for wid, (ns, t) in ways.items():
    if 'building' not in t or ns[0] != ns[-1]:
        continue
    poly = [nodes[x] for x in ns[:-1] if x in nodes]
    if len(poly) < 3 or not all(inside(p, 0.5) for p in poly):
        continue
    if area2(poly) < 0:
        poly.reverse()
    key = building_key(t)
    floors = floors_of(t)
    style = STYLE.get(key, 'light')
    cen = (sum(p[0] for p in poly) / len(poly), sum(p[1] for p in poly) / len(poly))
    z0 = ground(*cen)
    base = min(ground(*p) for p in poly) - 2
    top = z0 + floors * FLOOR
    m = chunks[chunk_of(*cen)]
    s = 0.0
    for p, q in zip(poly, poly[1:] + poly[:1]):
        dx, dy = q[0] - p[0], q[1] - p[1]
        L = math.hypot(dx, dy) or 1
        k = 0.62 + 0.42 * max(0, (dy / L * SUN[0] - dx / L * SUN[1]))
        rgb = (min(255, int(235 * k)),) * 3
        u0, u1 = s / TILE_W[style], (s + L) / TILE_W[style]
        s += L
        vb, vt = -(base - z0) / (FLOOR * TILE_FLOORS), -(top - z0) / (FLOOR * TILE_FLOORS)
        a = m.vert((p[0], p[1], base), (u0, vb), rgb)
        b = m.vert((q[0], q[1], base), (u1, vb), rgb)
        cc = m.vert((q[0], q[1], top), (u1, vt), rgb)
        d = m.vert((p[0], p[1], top), (u0, vt), rgb)
        m.tri(a, b, cc, MAT_OF[style], 4)
        m.tri(a, cc, d, MAT_OF[style], 4)
    roof = [m.vert((x, y, top), (0.5, 0.5), (150, 148, 142)) for x, y in poly]
    for i0, i1, i2 in triangulate(poly):
        m.tri(roof[i0], roof[i1], roof[i2], MAT_PLAIN, 4)
    nb += 1


# Garden structures, traced from the 2019 capture: plain-material solids lit by vertex colour, in the chunk meshes.
def shade(rgb, nx, ny):
    k = 0.62 + 0.42 * max(0, nx * SUN[0] + ny * SUN[1])
    return tuple(min(255, int(c * k)) for c in rgb)


def prism(poly, z0, z1, rgb, top=None):
    """Walls and a flat top over a CCW footprint."""
    m = chunks[chunk_of(*poly[0])]
    for p, q in zip(poly, poly[1:] + poly[:1]):
        dx, dy = q[0] - p[0], q[1] - p[1]
        L = math.hypot(dx, dy) or 1
        c = shade(rgb, dy / L, -dx / L)
        a, b = m.vert((p[0], p[1], z0), (0.5, 0.5), c), m.vert((q[0], q[1], z0), (0.5, 0.5), c)
        cc, d = m.vert((q[0], q[1], z1), (0.5, 0.5), c), m.vert((p[0], p[1], z1), (0.5, 0.5), c)
        m.tri(a, b, cc, MAT_PLAIN, 4)
        m.tri(a, cc, d, MAT_PLAIN, 4)
    t = [m.vert((x, y, z1), (0.5, 0.5), top or rgb) for x, y in poly]
    for i0, i1, i2 in triangulate(poly):
        m.tri(t[i0], t[i1], t[i2], MAT_PLAIN, 4)


def arc(c, r, a0, a1, n, s=(1, 1)):
    return [(c[0] + r * s[0] * math.cos(math.radians(a0 + (a1 - a0) * i / n)),
             c[1] + r * s[1] * math.sin(math.radians(a0 + (a1 - a0) * i / n))) for i in range(n + 1)]


def ring(c, r0, r1, z0, z1, rgb, a0=0, a1=360, top=None, s=(1, 1)):
    n = max(8, int(abs(a1 - a0) / 10))
    inner, outer = arc(c, r0, a0, a1, n, s), arc(c, r1, a0, a1, n, s)
    for i in range(n):
        prism([inner[i], outer[i], outer[i + 1], inner[i + 1]], z0, z1, rgb, top)


def disc(c, r, z0, z1, rgb, top=None, n=24):
    prism(arc(c, r, 0, 360, n)[:-1], z0, z1, rgb, top)


def beam(p, q, w, z0, z1, rgb):
    dx, dy = q[0] - p[0], q[1] - p[1]
    L = math.hypot(dx, dy) or 1
    nx, ny = -dy / L * w / 2, dx / L * w / 2
    prism([(p[0] - nx, p[1] - ny), (q[0] - nx, q[1] - ny), (q[0] + nx, q[1] + ny), (p[0] + nx, p[1] + ny)], z0, z1, rgb)


def post(p, w, z0, z1, rgb):
    beam((p[0] - w / 2, p[1]), (p[0] + w / 2, p[1]), w, z0, z1, rgb)


def ramp(p, q, zp, zq, w, rgb):
    """A sloped plank from p at height zp to q at zq, visible from above and below."""
    m = chunks[chunk_of(*p)]
    dx, dy = q[0] - p[0], q[1] - p[1]
    L = math.hypot(dx, dy) or 1
    nx, ny = -dy / L * w / 2, dx / L * w / 2
    v = [m.vert(xyz, (0.5, 0.5), rgb) for xyz in ((p[0] - nx, p[1] - ny, zp), (q[0] - nx, q[1] - ny, zq),
                                                   (q[0] + nx, q[1] + ny, zq), (p[0] + nx, p[1] + ny, zp))]
    m.tri(v[0], v[1], v[2], MAT_PLAIN, 4)
    m.tri(v[0], v[2], v[3], MAT_PLAIN, 4)
    m.tri(v[0], v[2], v[1], MAT_PLAIN, 4)
    m.tri(v[0], v[3], v[2], MAT_PLAIN, 4)


STONE, WATER, BLUE, WOOD, RED, YELLOW, FENCE = ((205, 198, 186), (62, 112, 128), (40, 80, 170), (150, 110, 70),
                                                (190, 50, 40), (230, 190, 40), (40, 75, 55))

# Round fountain plaza by towers 9/11.
c = (50.9, 35.1)
z = ground(*c)
ring(c, 3.3, 3.7, z - 0.3, z + 0.55, STONE)
disc(c, 3.3, z - 0.3, z + 0.35, WATER)
disc(c, 0.5, z + 0.35, z + 1.1, STONE, n=12)

# Round lawn (OSM maps it as water) with a stone curb.
c = (110.0, 4.6)
ring(c, 9.8, 10.1, ground(*c) - 0.3, ground(*c) + 0.2, STONE)

# Terraced semicircle facing the lawn: inner planter bed, a seat wall and an outer wall.
c = (78.0, -22.7)
z = ground(*c)
ring(c, 6.0, 7.4, z - 0.3, z + 0.4, (120, 105, 85), 185, 335, top=(70, 92, 52))
ring(c, 7.4, 7.9, z - 0.3, z + 0.5, STONE, 185, 335)
ring(c, 10.5, 10.9, z - 0.3, z + 0.5, STONE, 185, 335)

# Playground: an oval sand pit with two play towers, a bridge, a slide and a swing frame.
c = (112.0, -33.5)
z = ground(*c)
ring(c, 0.97, 1.0, z - 0.3, z + 0.3, STONE, s=(8, 6))
for tx, ty in ((-3, 1), (1, -1)):
    t = (c[0] + tx, c[1] + ty)
    for ox, oy in ((-0.65, -0.65), (0.65, -0.65), (0.65, 0.65), (-0.65, 0.65)):
        post((t[0] + ox, t[1] + oy), 0.12, z, z + 3.0, BLUE)
    beam((t[0] - 0.75, t[1]), (t[0] + 0.75, t[1]), 1.5, z + 1.4, z + 1.5, WOOD)
    beam((t[0] - 0.85, t[1]), (t[0] + 0.85, t[1]), 1.7, z + 2.8, z + 3.0, RED)
beam((c[0] - 2.2, c[1] + 0.6), (c[0] + 0.2, c[1] - 0.6), 0.8, z + 1.4, z + 1.5, WOOD)
ramp((c[0] + 1.8, c[1] - 1.6), (c[0] + 4.6, c[1] - 3.6), z + 1.5, z + 0.3, 0.6, YELLOW)
sw = [(c[0] + 2.5, c[1] + 3.0), (c[0] + 5.5, c[1] + 1.5)]
for p in sw:
    post(p, 0.12, z, z + 2.4, BLUE)
beam(sw[0], sw[1], 0.1, z + 2.3, z + 2.4, BLUE)
for k in (0.33, 0.67):
    s = (sw[0][0] + (sw[1][0] - sw[0][0]) * k, sw[0][1] + (sw[1][1] - sw[0][1]) * k)
    beam((s[0] - 0.25, s[1] - 0.12), (s[0] + 0.25, s[1] + 0.12), 0.25, z + 0.45, z + 0.5, (30, 30, 30))

# Fenced court between towers 1, 4 and 5: posts, two rails and a hoop at each short end.
court = [(-119.5, -20.9), (-105.6, -10.8), (-85.3, -40.5), (-99.8, -51.3)]
cen = (sum(p[0] for p in court) / 4, sum(p[1] for p in court) / 4)
z = ground(*cen)
for p, q in zip(court, court[1:] + court[:1]):
    n = max(1, round(math.dist(p, q) / 3))
    for i in range(n):
        post((p[0] + (q[0] - p[0]) * i / n, p[1] + (q[1] - p[1]) * i / n), 0.08, z, z + 3.0, FENCE)
    for h in (1.0, 2.95):
        beam(p, q, 0.05, z + h, z + h + 0.05, FENCE)
for p, q in ((court[0], court[1]), (court[2], court[3])):
    mid = ((p[0] + q[0]) / 2, (p[1] + q[1]) / 2)
    L = math.dist(mid, cen)
    d = ((cen[0] - mid[0]) / L, (cen[1] - mid[1]) / L)
    pole = (mid[0] + d[0] * 0.6, mid[1] + d[1] * 0.6)
    post(pole, 0.14, z, z + 3.4, (90, 90, 95))
    bc = (mid[0] + d[0] * 1.2, mid[1] + d[1] * 1.2)
    beam((bc[0] - d[1] * 0.9, bc[1] + d[0] * 0.9), (bc[0] + d[1] * 0.9, bc[1] - d[0] * 0.9), 0.05, z + 2.9, z + 3.95,
         (235, 235, 235))
    hc = (mid[0] + d[0] * 1.45, mid[1] + d[1] * 1.45)
    ring(hc, 0.2, 0.23, z + 3.03, z + 3.05, (220, 90, 30))

# Tiered octagonal fountain south-west of tower 6.
c = (-157.9, -109.1)
z = ground(*c)
for r, h in ((5.8, 0.5), (3.9, 1.0), (2.1, 1.5)):
    oct_ = arc(c, r, 22.5, 382.5, 8)[:-1]
    prism(oct_, z - 0.3, z + h, (220, 220, 210), top=(70, 128, 118))
disc(c, 0.9, z + 1.5, z + 2.2, (230, 230, 225), n=12)

# Trees: stock SA trees wherever the 2019 capture shows canopy (green and textured), 6.5 m apart, off footprints and roads.
TREES = [(767, 'Elmtreegrn_hi'), (768, 'Elmtreegrn2_hi'), (763, 'Ash1_hi'), (769, 'Locust_hi'), (770, 'Pinebg_hi'),
         (766, 'Cedar1_hi')]
# Carriageway widths in metres, kerb to kerb, parking lanes included.
ROAD_W = {'secondary': 13, 'tertiary': 12, 'residential': 8.5, 'living_street': 5, 'service': 4, 'secondary_link': 7,
          'tertiary_link': 7}
blur = np.asarray(sat19.filter(ImageFilter.BoxBlur(2)), float)
exg = np.pad(2 * blur[..., 1] - blur[..., 0] - blur[..., 2], 3, mode='edge')
texture = np.lib.stride_tricks.sliding_window_view(exg, (7, 7)).std(axis=(-1, -2))
footprints = [[nodes[x] for x in ns[:-1] if x in nodes] for ns, t in ways.values() if 'building' in t and ns[0] == ns[-1]]
roads = [(p, q, ROAD_W[t['highway']]) for ns, t in ways.values() if t.get('highway') in ROAD_W
         for p, q in zip([nodes[x] for x in ns if x in nodes], [nodes[x] for x in ns if x in nodes][1:])]


def seg_dist(p, a, b):
    ax, ay = b[0] - a[0], b[1] - a[1]
    t = max(0, min(1, ((p[0] - a[0]) * ax + (p[1] - a[1]) * ay) / ((ax * ax + ay * ay) or 1)))
    return math.hypot(p[0] - a[0] - t * ax, p[1] - a[1] - t * ay)


CLEAR = [((50.9, 35.1), 8.5), ((110.0, 4.6), 11.0), ((78.0, -22.7), 11.5), ((112.0, -33.5), 8.5), ((-157.9, -109.1), 7.0)]
cands = []
for y in np.arange(-HY + 3, HY - 3, 1.5):
    for x in np.arange(-HX + 3, HX - 3, 1.5):
        u, v = sat_px(x, y)
        r, g, b = blur[int(v), int(u)]
        if g - r >= 4 and g - b >= 12 and texture[int(v), int(u)] >= 4 and r + g + b < 450:
            cands.append((g - r + g - b + texture[int(v), int(u)], x, y))
cands.sort(reverse=True)
trees, near = [], {}
for _, x, y in cands:
    cell = (int(x // 7), int(y // 7))
    if any(math.hypot(x - tx, y - ty) < 6.5 for i in (-1, 0, 1) for j in (-1, 0, 1) for tx, ty in near.get((cell[0] + i, cell[1] + j), ())):
        continue
    if any(abs(p[0][0] - x) < 80 and abs(p[0][1] - y) < 80 and pip((x, y), p) for p in footprints if len(p) > 2):
        continue
    if any(seg_dist((x, y), p, q) < w / 2 + 1.5 for p, q, w in roads):
        continue
    if any(math.dist((x, y), c) < r for c, r in CLEAR) or pip((x, y), court):
        continue
    near.setdefault(cell, []).append((x, y))
    trees.append((x, y))
rnd = random.Random(1)

# Ground cover: every surface is modelled. Roads come from OSM; paving, brick, lawn and planted beds are classified from
# the imagery and raised to their real heights, so kerbs and bed edges stand up as walls.
import cv2
import shapely
from shapely.geometry import LineString, Point

to_px, to_local = cover.pixel_affine(sat_px)
region = shapely.box(-HX + 0.5, -HY + 0.5, HX - 0.5, HY - 0.5)
road_ways = [(t, [nodes[x] for x in ns if x in nodes]) for ns, t in ways.values() if t.get('highway') in ROAD_W]
road_ways = [(t, p) for t, p in road_ways if len(p) > 1]
road_geom = shapely.union_all([LineString(p).buffer(ROAD_W[t['highway']] / 2) for t, p in road_ways]).intersection(region)

# The complex: OSM's residential landuse for it plus Hormozan Park.
complex_area = shapely.union_all([shapely.Polygon([nodes[x] for x in ways[w][0] if x in nodes]).buffer(2)
                                  for w in ('778259380', '540020208')])
shapely.prepare(complex_area)

# Pixels hidden behind leaning towers (roofs shift by LEAN metres per metre of height in the 2019 capture).
LEAN = (0.275, -0.04)
H, W = a19.shape[:2]
lean_m, foot_m, canopy_m = (np.zeros((H, W), np.uint8) for _ in range(3))
for ns, t in ways.values():
    if 'building' in t and ns[0] == ns[-1]:
        poly = [nodes[x] for x in ns[:-1] if x in nodes]
        if len(poly) < 3:
            continue
        h = floors_of(t) * FLOOR
        P = np.array([to_px(*p) for p in poly], np.int32)
        Q = np.array([to_px(p[0] + LEAN[0] * h, p[1] + LEAN[1] * h) for p in poly], np.int32)
        cv2.fillPoly(foot_m, [P], 1)
        for quad in [P, Q] + [np.array([P[i], P[i - 1], Q[i - 1], Q[i]]) for i in range(len(P))]:
            cv2.fillPoly(lean_m, [quad], 1)
for x, y in trees:
    cv2.circle(canopy_m, tuple(int(v) for v in to_px(x, y)), 10, 1, -1)
cls = cover.classify(np.asarray(sat), acur.clip(0, 255), lean_m.astype(bool), foot_m.astype(bool), canopy_m.astype(bool))
# Traced features override the classifier.
px = lambda pts: np.array([to_px(*p) for p in pts], np.int32)
cv2.fillPoly(cls, [px(court)], cover.PAVING)
for c, r, k in (((50.9, 35.1), 8.5, cover.PAVING), ((110.0, 4.6), 9.9, cover.LAWN), ((112.0, -33.5), 8.3, cover.PAVING)):
    cv2.fillPoly(cls, [px(arc(c, r, 0, 360, 36))], k)

OFFSET = {cover.PAVING: 0.15, cover.BRICK: 0.15, cover.LAWN: 0.2, cover.BED: 0.3}
CLASS_MAT = {cover.PAVING: MAT_STONE, cover.BRICK: MAT_BRICK, cover.LAWN: MAT_GRASS, cover.BED: MAT_BED}
SURFACE = {MAT_ASPHALT: 1, MAT_STONE: 4, MAT_BRICK: 4, MAT_GRASS: 9, MAT_BED: 19, MAT_SAND: 29, MAT_PAVERS: 4}


def surface(poly, off, mat, walls):
    T = TEX_M[mat]
    for piece in cover.tiles(poly, 8.0):
        m = chunks[chunk_of(piece.centroid.x, piece.centroid.y)]
        idx = {}
        for tri in cover.triangles(piece):
            vs = []
            for x, y in tri:
                k = (round(x, 3), round(y, 3))
                if k not in idx:
                    idx[k] = m.vert((x, y, ground(x, y) + off), (x / T, y / T), (228, 228, 228))
                vs.append(idx[k])
            m.tri(*vs, mat, SURFACE[mat])
    if not walls:
        return
    for ring_ in cover.rings(poly):
        for p, q in zip(ring_, ring_[1:]):
            L = math.dist(p, q)
            if L < 0.01:
                continue
            m = chunks[chunk_of((p[0] + q[0]) / 2, (p[1] + q[1]) / 2)]
            c = shade((215, 212, 205), (q[1] - p[1]) / L, -(q[0] - p[0]) / L)
            n = max(1, math.ceil(L / 4))
            for i in range(n):
                a = (p[0] + (q[0] - p[0]) * i / n, p[1] + (q[1] - p[1]) * i / n)
                b = (p[0] + (q[0] - p[0]) * (i + 1) / n, p[1] + (q[1] - p[1]) * (i + 1) / n)
                s0, s1 = L * i / n, L * (i + 1) / n
                za, zb = ground(*a), ground(*b)
                v = [m.vert((a[0], a[1], za - 0.15), (s0, 0.15 + off), c), m.vert((b[0], b[1], zb - 0.15), (s1, 0.15 + off), c),
                     m.vert((b[0], b[1], zb + off), (s1, 0), c), m.vert((a[0], a[1], za + off), (s0, 0), c)]
                m.tri(v[0], v[1], v[2], MAT_CURB)
                m.tri(v[0], v[2], v[3], MAT_CURB)


cover_polys = {}
for k in OFFSET:
    cover_polys[k] = []
    for p in cover.vectorise(cls, k, to_local):
        for q in cover.parts(p.difference(road_geom).intersection(region)):
            if q.area > 0.3:
                cover_polys[k].append(q)
                if k == cover.PAVING:
                    for r in cover.parts(q.intersection(complex_area)):
                        surface(r, OFFSET[k], MAT_STONE, True)
                    for r in cover.parts(q.difference(complex_area)):
                        surface(r, OFFSET[k], MAT_PAVERS, True)
                else:
                    surface(q, OFFSET[k], CLASS_MAT[k], True)
for q in cover.parts(road_geom):
    surface(q, 0.0, MAT_ASPHALT, False)
print('ground cover', {k: len(v) for k, v in cover_polys.items()})


def quad_flat(p, q, w, z_off, rgb, night=None):
    """A flat strip along p->q, width w, draped z_off above the ground (markings)."""
    dx, dy = q[0] - p[0], q[1] - p[1]
    L = math.hypot(dx, dy) or 1
    nx, ny = -dy / L * w / 2, dx / L * w / 2
    m = chunks[chunk_of(*p)]
    pts = [(p[0] - nx, p[1] - ny), (q[0] - nx, q[1] - ny), (q[0] + nx, q[1] + ny), (p[0] + nx, p[1] + ny)]
    v = [m.vert((x, y, ground(x, y) + z_off), (0.5, 0.5), rgb, night) for x, y in pts]
    m.tri(v[0], v[1], v[2], MAT_PLAIN)
    m.tri(v[0], v[2], v[3], MAT_PLAIN)


def along(pts, step, phase=0.0):
    """Points every `step` metres along a polyline, with the unit direction there."""
    out, d = [], step - phase
    for p, q in zip(pts, pts[1:]):
        L = math.dist(p, q)
        while d <= L:
            t = d / L
            out.append(((p[0] + (q[0] - p[0]) * t, p[1] + (q[1] - p[1]) * t), ((q[0] - p[0]) / L, (q[1] - p[1]) / L)))
            d += step
        d -= L
    return out


# Road markings: dashed centre lines on two-way roads and zebra crossings at marked OSM crossings.
WHITE_PAINT = (236, 236, 230)
for t, p in road_ways:
    if ROAD_W[t['highway']] >= 8 and t.get('oneway') != 'yes':
        for c, d in along(p, 9.0):
            if region.contains(Point(c)):
                quad_flat(c, (c[0] + d[0] * 3, c[1] + d[1] * 3), 0.15, 0.03, WHITE_PAINT)
road_node_dir = {}
for ns, t in ways.values():
    if t.get('highway') in ROAD_W:
        for i, n in enumerate(ns):
            if n in nodes and i + 1 < len(ns) and ns[i + 1] in nodes:
                road_node_dir.setdefault(n, (nodes[n], nodes[ns[i + 1]], ROAD_W[t['highway']]))
crossings = []
for n, tg in node_tags.items():
    if tg.get('highway') == 'crossing' and tg.get('crossing') != 'unmarked' and n in road_node_dir:
        c, q, w = road_node_dir[n]
        if not region.contains(Point(c)):
            continue
        L = math.dist(c, q)
        d = ((q[0] - c[0]) / L, (q[1] - c[1]) / L)
        crossings.append(c)
        k = -w / 2 + 0.6
        while k <= w / 2 - 0.6:
            o = (c[0] - d[1] * k, c[1] + d[0] * k)
            quad_flat((o[0] - d[0] * 1.5, o[1] - d[1] * 1.5), (o[0] + d[0] * 1.5, o[1] + d[1] * 1.5), 0.5, 0.03, WHITE_PAINT)
            k += 1.0

print('complex area %.0f m2' % complex_area.area)

taken = {}


def free(p, r, key):
    cell = (int(p[0] // r), int(p[1] // r))
    if any(math.dist(p, o) < r for i in (-1, 0, 1) for j in (-1, 0, 1) for o in taken.get((key, cell[0] + i, cell[1] + j), ())):
        return False
    taken.setdefault((key, *cell), []).append(p)
    return True


def class_at(p):
    if not inside(p, 1):
        return 'outside'
    u, v = to_px(*p)
    if road_geom.contains(Point(p)):
        return 'road'
    return cls[int(v), int(u)] if not foot_m[int(v), int(u)] else 'building'


GLOBE_POLE = (232, 232, 228)


def globe_lamp(p, z):
    post(p, 0.08, z, z + 2.0, GLOBE_POLE)
    post(p, 0.16, z, z + 0.35, GLOBE_POLE)
    m = chunks[chunk_of(*p)]
    r, top = 0.2, z + 2.0 + 0.18
    ring_pts = [(p[0] + r * math.cos(a * math.pi / 4), p[1] + r * math.sin(a * math.pi / 4)) for a in range(8)]
    lit = (255, 248, 225)
    up = m.vert((p[0], p[1], top + r), (0.5, 0.5), (240, 240, 235), lit)
    dn = m.vert((p[0], p[1], top - r), (0.5, 0.5), (240, 240, 235), lit)
    mid = [m.vert((x, y, top), (0.5, 0.5), (240, 240, 235), lit) for x, y in ring_pts]
    for i in range(8):
        a, b = mid[i], mid[(i + 1) % 8]
        m.tri(a, b, up, MAT_PLAIN, 4)
        m.tri(b, a, dn, MAT_PLAIN, 4)


def bench(p, d, z):
    """A park bench at p, its back toward direction d."""
    side = (-d[1], d[0])
    off = lambda a, b: (p[0] + side[0] * a + d[0] * b, p[1] + side[1] * a + d[1] * b)
    for a in (-0.7, 0.7):
        beam(off(a, -0.2), off(a, 0.2), 0.08, z, z + 0.45, (50, 50, 52))
        post(off(a, 0.22), 0.08, z, z + 0.85, (50, 50, 52))
    beam(off(-0.85, 0.0), off(0.85, 0.0), 0.45, z + 0.42, z + 0.47, WOOD)
    beam(off(-0.85, 0.24), off(0.85, 0.24), 0.05, z + 0.55, z + 0.85, WOOD)


# Globe lamps and benches along the edges of beds and lawns inside the complex, on the paved side.
lamps = benches = 0
for k in (cover.BED, cover.LAWN):
    for poly in cover_polys[k]:
        if poly.length < 20 or not complex_area.contains(poly.centroid):
            continue
        for ring_ in cover.rings(poly):
            for i, (c, d) in enumerate(along(ring_, 8.0)):
                n = (d[1], -d[0])
                spot = (c[0] + n[0] * 0.7, c[1] + n[1] * 0.7)
                if class_at(spot) not in (cover.PAVING, cover.BRICK):
                    continue
                z = ground(*spot) + 0.15
                if i % 2 == 0 and free(spot, 14, 'lamp'):
                    globe_lamp(spot, z)
                    lamps += 1
                elif i % 2 == 1 and free(spot, 22, 'bench'):
                    bench((c[0] + n[0] * 0.9, c[1] + n[1] * 0.9), (-n[0], -n[1]), z)
                    benches += 1

# Street lights on both pavements of the larger roads: a pole with an arm reaching over the road.
streetlights = 0
for t, p in road_ways:
    w = ROAD_W[t['highway']]
    if w < 8:
        continue
    for side in (1, -1):
        for c, d in along(p, 30.0, 15.0 if side < 0 else 0.0):
            n = (-d[1] * side, d[0] * side)
            s = (c[0] + n[0] * (w / 2 + 0.8), c[1] + n[1] * (w / 2 + 0.8))
            if not region.contains(Point(s)) or class_at(s) in ('road', 'building') or not free(s, 12, 'street'):
                continue
            z = ground(*s) + 0.15
            post(s, 0.18, z, z + 8.0, (120, 124, 128))
            tip = (s[0] - n[0] * 1.8, s[1] - n[1] * 1.8)
            beam(s, tip, 0.1, z + 7.8, z + 7.95, (120, 124, 128))
            m = chunks[chunk_of(*tip)]
            hz = z + 7.75
            hp = [(tip[0] + d[0] * dx - n[0] * dy, tip[1] + d[1] * dx - n[1] * dy) for dx, dy in ((-0.3, -0.25), (0.3, -0.25), (0.3, 0.25), (-0.3, 0.25))]
            hv = [m.vert((x, y, hz), (0.5, 0.5), (230, 225, 200), (255, 240, 200)) for x, y in hp]
            m.tri(hv[0], hv[2], hv[1], MAT_PLAIN)
            m.tri(hv[0], hv[3], hv[2], MAT_PLAIN)
            streetlights += 1

# Walls and fences mapped in OSM.
for ns, t in ways.values():
    kind = t.get('barrier')
    if kind not in ('wall', 'fence', 'retaining_wall'):
        continue
    p = [nodes[x] for x in ns if x in nodes]
    if len(p) < 2 or not all(inside(q, 1) for q in p):
        continue
    for a, b in zip(p, p[1:]):
        z = min(ground(*a), ground(*b))
        if kind == 'fence':
            for c, _ in along([a, b], 2.5, 2.5):
                post(c, 0.06, z, z + 1.8, FENCE)
            for h in (0.1, 0.9, 1.75):
                beam(a, b, 0.04, z + h, z + h + 0.05, FENCE)
        else:
            beam(a, b, 0.3, z - 0.3, z + float(t.get('height', '2').split()[0]), (196, 188, 172))



def slab(p, q, w, h0, h1, mat, rgb=(235, 235, 235)):
    """A textured box along p->q, w wide, from h0 to h1 above the ground at each end."""
    dx, dy = q[0] - p[0], q[1] - p[1]
    L = math.hypot(dx, dy) or 1
    nx, ny = -dy / L * w / 2, dx / L * w / 2
    T = TEX_M[mat]
    m = chunks[chunk_of(*p)]
    zp, zq = ground(*p), ground(*q)
    pts = [(p[0] - nx, p[1] - ny, zp), (q[0] - nx, q[1] - ny, zq), (q[0] + nx, q[1] + ny, zq), (p[0] + nx, p[1] + ny, zp)]
    span = [L, w, L, w]
    for i in range(4):
        a, b = pts[i], pts[(i + 1) % 4]
        ex, ey = b[0] - a[0], b[1] - a[1]
        el = math.hypot(ex, ey) or 1
        c = shade(rgb, ey / el, -ex / el)
        v = [m.vert((a[0], a[1], a[2] + h0), (0, (h1 - h0) / T), c), m.vert((b[0], b[1], b[2] + h0), (span[i] / T, (h1 - h0) / T), c),
             m.vert((b[0], b[1], b[2] + h1), (span[i] / T, 0), c), m.vert((a[0], a[1], a[2] + h1), (0, 0), c)]
        m.tri(v[0], v[1], v[2], mat)
        m.tri(v[0], v[2], v[3], mat)
    v = [m.vert((x, y, z + h1), (x / T, y / T), rgb) for x, y, z in pts]
    m.tri(v[0], v[1], v[2], mat)
    m.tri(v[0], v[2], v[3], mat)


def pieces(pts, step):
    """Splits a polyline into segments of at most `step` metres."""
    out = []
    for p, q in zip(pts, pts[1:]):
        n = max(1, math.ceil(math.dist(p, q) / step))
        out += [((p[0] + (q[0] - p[0]) * i / n, p[1] + (q[1] - p[1]) * i / n),
                 (p[0] + (q[0] - p[0]) * (i + 1) / n, p[1] + (q[1] - p[1]) * (i + 1) / n)) for i in range(n)]
    return out


bushes = []

# Clipped box hedges framing the lawns inside the complex.
hedges = 0
for poly in cover_polys[cover.LAWN]:
    if poly.area < 12 or not complex_area.contains(poly.centroid):
        continue
    for inner in cover.parts(poly.buffer(-0.3, join_style='mitre')):
        for r in cover.rings(inner):
            for a, b in pieces(r, 3.0):
                if math.dist(a, b) > 0.05:
                    slab(a, b, 0.45, 0.15, 0.75, MAT_HEDGE, (210, 225, 205))
                    hedges += 1


def lantern_post(p):
    """Yellow lamp post with a black lantern head, as along the complex's walks."""
    z = ground(*p) + 0.15
    post(p, 0.22, z, z + 0.6, YELLOW)
    post(p, 0.11, z, z + 3.9, YELLOW)
    m = chunks[chunk_of(*p)]
    lit = (255, 236, 190)
    prism([(p[0] - 0.2, p[1] - 0.2), (p[0] + 0.2, p[1] - 0.2), (p[0] + 0.2, p[1] + 0.2), (p[0] - 0.2, p[1] + 0.2)], z + 3.9, z + 4.0, (25, 25, 25))
    glass = [(p[0] - 0.15, p[1] - 0.15), (p[0] + 0.15, p[1] - 0.15), (p[0] + 0.15, p[1] + 0.15), (p[0] - 0.15, p[1] + 0.15)]
    for a, b in zip(glass, glass[1:] + glass[:1]):
        v = [m.vert((a[0], a[1], z + 4.0), (0.5, 0.5), (240, 225, 180), lit), m.vert((b[0], b[1], z + 4.0), (0.5, 0.5), (240, 225, 180), lit),
             m.vert((b[0], b[1], z + 4.45), (0.5, 0.5), (240, 225, 180), lit), m.vert((a[0], a[1], z + 4.45), (0.5, 0.5), (240, 225, 180), lit)]
        m.tri(v[0], v[1], v[2], MAT_PLAIN)
        m.tri(v[0], v[2], v[3], MAT_PLAIN)
    prism(arc(p, 0.24, 45, 405, 4)[:-1], z + 4.45, z + 4.6, (25, 25, 25))


# The complex boundary: a low rough-stone wall with a black bar fence on it, open where roads come in. Each opening
# gets a stone-clad gatehouse, a yellow lift barrier, red and white bollards and yellow planters on the kerb.
BLACK = (28, 28, 30)
edge = shapely.union_all([g.exterior for g in cover.parts(complex_area)])
walls_m = lanterns = gates = 0
for line in (getattr(edge.difference(road_geom.buffer(0.5)), 'geoms', None) or [edge.difference(road_geom.buffer(0.5))]):
    pts = list(line.coords)
    for a, b in pieces(pts, 2.5):
        mid = ((a[0] + b[0]) / 2, (a[1] + b[1]) / 2)
        if not inside(mid, 2) or class_at(mid) == 'building' or math.dist(a, b) < 0.05:
            continue
        slab(a, b, 0.35, -0.3, 0.9, MAT_WALL)
        for c, _ in along([a, b], 0.3):
            post(c, 0.03, ground(*c) + 0.9, ground(*c) + 2.1, BLACK)
        za, zb = ground(*a), ground(*b)
        for h in (1.0, 2.05):
            beam(a, b, 0.04, min(za, zb) + h, min(za, zb) + h + 0.05, BLACK)
        walls_m += math.dist(a, b)
    for c, d in along(pts, 22.0, 11.0):
        for sgn in (1, -1):
            s_ = (c[0] - d[1] * 1.4 * sgn, c[1] + d[0] * 1.4 * sgn)
            if complex_area.contains(Point(s_)) and class_at(s_) not in ('road', 'building'):
                lantern_post(s_)
                lanterns += 1
                break

for gap in getattr(edge.intersection(road_geom.buffer(0.5)), 'geoms', []):
    if gap.geom_type != 'LineString' or not 3 < gap.length < 20:
        continue
    a, b = gap.coords[0], gap.coords[-1]
    L = math.dist(a, b)
    d = ((b[0] - a[0]) / L, (b[1] - a[1]) / L)
    n = (-d[1], d[0])
    mid = ((a[0] + b[0]) / 2, (a[1] + b[1]) / 2)
    if not complex_area.contains(Point(mid[0] + n[0] * 4, mid[1] + n[1] * 4)):
        n = (-n[0], -n[1])
    if not inside(mid, 10):
        continue
    gates += 1
    # Gatehouse beside the entrance, just inside.
    g = (b[0] + d[0] * 2.2 + n[0] * 2.5, b[1] + d[1] * 2.2 + n[1] * 2.5)
    if class_at(g) not in ('road', 'building'):
        z = ground(*g)
        box = [(g[0] + d[0] * x + n[0] * y, g[1] + d[1] * x + n[1] * y) for x, y in ((-1.3, -1.1), (1.3, -1.1), (1.3, 1.1), (-1.3, 1.1))]
        if area2(box) < 0:
            box.reverse()
        prism(box, z - 0.3, z + 0.35, (205, 200, 188))
        prism(box, z + 0.35, z + 2.5, (226, 218, 198))
        win = (g[0] - n[0] * 1.12, g[1] - n[1] * 1.12)
        beam((win[0] - d[0] * 0.9, win[1] - d[1] * 0.9), (win[0] + d[0] * 0.9, win[1] + d[1] * 0.9), 0.04, z + 1.1, z + 1.9, (40, 52, 60))
        eave = [(g[0] + d[0] * x + n[0] * y, g[1] + d[1] * x + n[1] * y) for x, y in ((-1.6, -1.4), (1.6, -1.4), (1.6, 1.4), (-1.6, 1.4))]
        m = chunks[chunk_of(*g)]
        ridge = [(g[0] - d[0] * 1.6, g[1] - d[1] * 1.6), (g[0] + d[0] * 1.6, g[1] + d[1] * 1.6)]
        for side_pts in ((eave[0], eave[1], ridge[1], ridge[0]), (eave[2], eave[3], ridge[0], ridge[1])):
            zs = (z + 2.5, z + 2.5, z + 3.3, z + 3.3)
            v = [m.vert((x, y, zz), (0.5, 0.5), (70, 74, 80)) for (x, y), zz in zip(side_pts, zs)]
            for t in ((0, 1, 2), (0, 2, 3)):
                m.tri(v[t[0]], v[t[1]], v[t[2]], MAT_PLAIN, 4)
                m.tri(v[t[0]], v[t[2]], v[t[1]], MAT_PLAIN)
        for gable, top in (((eave[0], eave[3]), ridge[0]), ((eave[1], eave[2]), ridge[1])):
            v = [m.vert((x, y, z + 2.5), (0.5, 0.5), (236, 236, 232)) for x, y in gable] + [m.vert((top[0], top[1], z + 3.3), (0.5, 0.5), (236, 236, 232))]
            m.tri(v[0], v[1], v[2], MAT_PLAIN)
            m.tri(v[0], v[2], v[1], MAT_PLAIN)
    # Lift barrier across the entrance, pivot by the gatehouse.
    piv = (b[0] + n[0] * 1.0, b[1] + n[1] * 1.0)
    z = ground(*piv)
    prism([(piv[0] - 0.2, piv[1] - 0.2), (piv[0] + 0.2, piv[1] - 0.2), (piv[0] + 0.2, piv[1] + 0.2), (piv[0] - 0.2, piv[1] + 0.2)], z, z + 1.0, YELLOW)
    tip = (piv[0] - d[0] * (L - 0.6), piv[1] - d[1] * (L - 0.6))
    beam(piv, tip, 0.08, z + 0.9, z + 0.98, YELLOW)
    # Bollards and planters on the street side.
    for k, e in enumerate((a, b)):
        out_ = (-n[0], -n[1])
        away = (-d[0], -d[1]) if k == 0 else d
        for j in range(3):
            bo = (e[0] + out_[0] * (0.8 + j * 1.2) + away[0] * 0.6, e[1] + out_[1] * (0.8 + j * 1.2) + away[1] * 0.6)
            if class_at(bo) == 'road':
                continue
            zb = ground(*bo) + 0.15
            post(bo, 0.12, zb, zb + 0.45, (200, 30, 30))
            post(bo, 0.12, zb + 0.45, zb + 0.6, (240, 240, 240))
            post(bo, 0.12, zb + 0.6, zb + 0.8, (200, 30, 30))
        pl = (e[0] + away[0] * 2.4 + out_[0] * 0.8, e[1] + away[1] * 2.4 + out_[1] * 0.8)
        if class_at(pl) not in ('road', 'building'):
            zp = ground(*pl) + 0.15
            prism([(pl[0] - 0.4, pl[1] - 0.4), (pl[0] + 0.4, pl[1] - 0.4), (pl[0] + 0.4, pl[1] + 0.4), (pl[0] - 0.4, pl[1] + 0.4)], zp, zp + 0.5,
                  (226, 180, 30), top=(70, 55, 40))
            bushes.append(pl)

# Deciduous street trees in the sidewalks of Hormozan Street.
STREET_TREES = [(767, 'Elmtreegrn_hi'), (768, 'Elmtreegrn2_hi'), (763, 'Ash1_hi'), (769, 'Locust_hi')]
street_trees = []
for t, p in road_ways:
    if t.get('name:en') != 'Hormozan Street':
        continue
    w = ROAD_W[t['highway']]
    for side in (1, -1):
        for c, d in along(p, 9.0, 4.5):
            s_ = (c[0] - d[1] * side * (w / 2 + 1.3), c[1] + d[0] * side * (w / 2 + 1.3))
            if not inside(s_, 3) or class_at(s_) in ('road', 'building') or any(math.dist(s_, x) < 6 for x in crossings):
                continue
            if any(math.dist(s_, tr) < 5 for i in (-1, 0, 1) for j in (-1, 0, 1)
                   for tr in near.get((int(s_[0] // 7) + i, int(s_[1] // 7) + j), ())):
                continue
            street_trees.append(s_)
print('hedge pieces', hedges, 'boundary wall %.0f m' % walls_m, 'lanterns', lanterns, 'gates', gates, 'street trees', len(street_trees))

# Futsal goals at both ends of the court, in front of the hoops.
for p, q in ((court[0], court[1]), (court[2], court[3])):
    mid = ((p[0] + q[0]) / 2, (p[1] + q[1]) / 2)
    d = ((cen[0] - mid[0]) / math.dist(mid, cen), (cen[1] - mid[1]) / math.dist(mid, cen))
    g = (mid[0] + d[0] * 0.4, mid[1] + d[1] * 0.4)
    side = (-d[1], d[0])
    l, r = (g[0] - side[0] * 1.5, g[1] - side[1] * 1.5), (g[0] + side[0] * 1.5, g[1] + side[1] * 1.5)
    z = ground(*cen) + 0.15
    for e in (l, r):
        post(e, 0.08, z, z + 2.0, (240, 240, 240))
        post((e[0] - d[0] * 0.9, e[1] - d[1] * 0.9), 0.05, z, z + 1.2, (240, 240, 240))
    beam(l, r, 0.08, z + 1.92, z + 2.0, (240, 240, 240))

# Sand in the playground pit.
surface(shapely.Polygon(arc((112.0, -33.5), 7.8, 0, 360, 36, (1, 0.74))), 0.17, MAT_SAND, False)

# Bushes scattered through planted beds inside the complex, away from tree trunks.
BUSHES = [(647, 'new_bushsm'), (762, 'new_bushtest'), (800, 'genVEG_bush07'), (803, 'genVEG_bush09'), (805, 'genVEG_bush11')]
for poly in cover_polys[cover.BED]:
    if poly.area < 4 or not complex_area.contains(poly.centroid):
        continue
    shapely.prepare(poly)
    x0, y0, x1, y1 = poly.bounds
    for x in np.arange(x0 + 1.5, x1, 3.5):
        for y in np.arange(y0 + 1.5, y1, 3.5):
            pt = (x + rnd.uniform(-1, 1), y + rnd.uniform(-1, 1))
            if poly.contains(Point(pt)) and free(pt, 2.8, 'bush') and all(math.dist(pt, tr) > 2.5 for tr in near.get((int(pt[0] // 7), int(pt[1] // 7)), ())):
                bushes.append(pt)

# Parked cars along both kerbs of the larger roads (IPL car generators), clear of crossings and junctions.
CARS = [445, 445, 445, 420, 420, 405, 410, 426, 436, 466, 507, 516, 529, 540, 546, 547, 550, 551, 585]
junction = [nodes[n] for n, cnt in __import__('collections').Counter(
    n for ns, t in ways.values() if t.get('highway') in ROAD_W for n in set(ns)).items() if cnt > 1 and n in nodes]
parked = []
for t, p in road_ways:
    w = ROAD_W[t['highway']]
    if w < 8:
        continue
    for side in (1, -1):
        for c, d in along(p, 5.5, 2.0):
            if rnd.random() > 0.55:
                continue
            n = (-d[1] * side, d[0] * side)
            s = (c[0] + n[0] * (w / 2 - 1.2), c[1] + n[1] * (w / 2 - 1.2))
            if not inside(s, 6) or any(math.dist(s, j) < 14 for j in junction) or any(math.dist(s, x) < 8 for x in crossings):
                continue
            head = math.degrees(math.atan2(d[0] * side, -d[1] * side))  # traffic keeps right
            parked.append((s, head))
print('lamps', lamps, 'benches', benches, 'streetlights', streetlights, 'bushes', len(bushes), 'parked cars', len(parked))

# Causeway from Santa Maria Beach to the island's low south edge, split into models of at most ~180 m.
causeway = []
path = [(150, -1950), (150, -2830), (450, -2830), (450, GAME_Y - HY + 12)]
end_z = ground(path[-1][0] - GAME_X, path[-1][1] - GAME_Y) + 0.3
for i, (p, q) in enumerate(zip(path, path[1:])):
    k = max(1, int(math.dist(p, q) / 180) + 1)
    for j in range(k):
        a = (p[0] + (q[0] - p[0]) * j / k, p[1] + (q[1] - p[1]) * j / k)
        b = (p[0] + (q[0] - p[0]) * (j + 1) / k, p[1] + (q[1] - p[1]) * (j + 1) / k)
        last = i == len(path) - 2
        za = 3.0 + (end_z - 3.0) * j / k if last else 3.0
        zb = 3.0 + (end_z - 3.0) * (j + 1) / k if last else 3.0
        m = Mesh()
        o = ((a[0] + b[0]) / 2, (a[1] + b[1]) / 2)
        dx, dy = b[0] - a[0], b[1] - a[1]
        L = math.hypot(dx, dy)
        nx, ny, ex, ey = -dy / L * 6, dx / L * 6, dx / L * 6, dy / L * 6
        a2, b2 = (a[0] - ex - o[0], a[1] - ey - o[1]), (b[0] + ex - o[0], b[1] + ey - o[1])
        top = [(a2[0] + nx, a2[1] + ny, za), (a2[0] - nx, a2[1] - ny, za), (b2[0] - nx, b2[1] - ny, zb),
               (b2[0] + nx, b2[1] + ny, zb)]
        tv = [m.vert(v, (v[0] / 4, v[1] / 4), (200, 200, 200)) for v in top]
        m.tri(tv[0], tv[1], tv[2], MAT_ASPHALT, 1)
        m.tri(tv[0], tv[2], tv[3], MAT_ASPHALT, 1)
        for u, v in ((0, 3), (2, 1)):
            pu, pv = top[u], top[v]
            ids = [m.vert(pu, (0, 0), (150, 140, 125)), m.vert(pv, (L, 0), (150, 140, 125)),
                   m.vert((pv[0], pv[1], -4), (L, 7), (90, 85, 75)), m.vert((pu[0], pu[1], -4), (0, 7), (90, 85, 75))]
            m.tri(ids[0], ids[2], ids[1], MAT_CURB, 7)
            m.tri(ids[0], ids[3], ids[2], MAT_CURB, 7)
        causeway.append((o, m))

os.makedirs(OUT, exist_ok=True)
entries, ide, ipl, cols = [], ['objs'], ['inst'], b''
TEXNAMES = [n for n, _ in MAT_TEX]
MATS = [(255, 255, 255, 255)] * len(MAT_TEX)
entries.append(('hmz_mat.txd', txd_mips(MAT_TEX)))
MAX_V = 60000


def split(faces, verts):
    """Groups faces so each group references at most MAX_V vertices and has at most MAX_V faces."""
    groups, cur, seen = [], [], set()
    for f in faces:
        new = {i for i in f[:3] if i not in seen}
        if cur and (len(seen) + len(new) > MAX_V or len(cur) >= MAX_V):
            groups.append(cur)
            cur, seen, new = [], set(), set(f[:3])
        cur.append(f)
        seen |= new
    return groups + [cur] if cur else groups


def compact(faces, verts):
    used = sorted({i for f in faces for i in f[:3]})
    remap = {i: j for j, i in enumerate(used)}
    return used, [(remap[f[0]], remap[f[1]], remap[f[2]], f[3]) for f in faces]


def add_model(k, name, m, gx, gy):
    global cols
    tg, cg = split(m.t, m.v), split(m.col, m.v)
    for part in range(max(len(tg), len(cg))):
        pname = name if part == 0 else '%s_%d' % (name, part)
        used, t = compact(tg[part] if part < len(tg) else m.t[:1], m.v)
        entries.append((pname + '.dff', dff([m.v[i] for i in used], [m.uv[i] for i in used], [m.day[i] for i in used],
                                            [m.night[i] for i in used], t, MATS, TEXNAMES, filt=0x1106)))
        used, c = compact(cg[part] if part < len(cg) else [], m.v)
        cols += col3(pname, [m.v[i] for i in used], c)
        ide.append('%d, %s, hmz_mat, 299, 0' % (BASE_ID + k, pname))
        ipl.append('%d, %s, 0, %.3f, %.3f, 0.0, 0, 0, 0, 1, -1' % (BASE_ID + k, pname, gx, gy))
        print(pname, 'verts', len(used), 'tris', len(t), 'col faces', len(c))
        k += 1
    return k


k = 0
for c, m in sorted(chunks.items()):
    ox, oy = chunk_origin(c)
    m.v = [(x - ox, y - oy, z) for x, y, z in m.v]
    k = add_model(k, 'hmz_%d%d' % c, m, GAME_X + ox, GAME_Y + oy)
for i, (o, m) in enumerate(causeway):
    k = add_model(k, 'hmz_cw%d' % i, m, o[0], o[1])


def place(mid, mname, x, y, z):
    a = rnd.uniform(0, math.pi)
    ipl.append('%d, %s, 0, %.3f, %.3f, %.3f, 0, 0, %.4f, %.4f, -1' % (mid, mname, GAME_X + x, GAME_Y + y, z, math.sin(a), math.cos(a)))


for x, y in trees:
    place(*rnd.choice(TREES), x, y, ground(x, y) - 0.2)
for x, y in street_trees:
    place(*rnd.choice(STREET_TREES), x, y, ground(x, y))
for x, y in bushes:
    place(*rnd.choice(BUSHES), x, y, ground(x, y) + 0.25)
cars = []
for (x, y), h in parked:
    col = rnd.choice((1, 1, 1, 1, 0, -1, -1))  # mostly white, as in the street photos
    cars.append('%.3f, %.3f, %.3f, %.1f, %d, %d, %d, 1, 0, 0, 0, 10000' % (GAME_X + x, GAME_Y + y, ground(x, y) + 0.6, h, rnd.choice(CARS), col, col))
entries.append(('hmz_col.col', cols))
open(os.path.join(OUT, 'tehran.img'), 'wb').write(img(entries))
open(os.path.join(OUT, 'tehran.ide'), 'w').write('\r\n'.join(ide + ['end', '']))
open(os.path.join(OUT, 'tehran.ipl'), 'w').write('\r\n'.join(ipl + ['end', 'cars'] + cars + ['end', '']))
print('buildings', nb, 'trees', len(trees), 'models', k, 'island', '%.0f x %.0f m' % (2 * HX, 2 * HY))
