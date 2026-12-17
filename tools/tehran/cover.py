# Ground cover: classifies the satellite mosaic into surface classes and vectorises them into shapely polygons
# in local metres. Needs numpy, opencv (cv2) and shapely >= 2.1.
import math
import cv2
import numpy as np
import shapely
from shapely.geometry import Polygon, LineString, MultiPolygon
from shapely.geometry.polygon import orient

PAVING, BRICK, LAWN, BED = range(4)
UNKNOWN = 255


def pixel_affine(sat_px):
    """Local metres <-> mosaic pixels is affine to well under a pixel over the island; returns both maps."""
    (u0, v0), (u1, _), (_, v2) = sat_px(0, 0), sat_px(100, 0), sat_px(0, 100)
    sx, sy = (u1 - u0) / 100, (v2 - v0) / 100
    return (lambda x, y: (u0 + x * sx, v0 + y * sy)), (lambda u, v: ((u - u0) / sx, (v - v0) / sy))


def classify(rgb19, rgbnow, lean_mask, footprint_mask, canopy_mask, min_px=40):
    """Per-pixel class from the 2019 capture, falling back to the current one in 2019's tower shadows. Classes are
    decided by their share of a ~1.7 m window; specks and pixels hidden by leaning towers take the nearest class."""
    a = cv2.blur(rgb19.astype(np.float32), (3, 3))
    b = cv2.blur(rgbnow.astype(np.float32), (3, 3))
    lum_a, lum_b = a.mean(-1), b.mean(-1)
    src = np.where(((lum_a < 45) & (lum_b > lum_a + 15))[..., None], b, a)
    r, g, bl = src[..., 0], src[..., 1], src[..., 2]
    exg = 2 * g - r - bl
    tex = cv2.blur(exg * exg, (11, 11)) - cv2.blur(exg, (11, 11)) ** 2
    green = cv2.blur(((g - r >= 2) & (g - bl >= 9)).astype(np.float32), (7, 7)) > 0.4
    red = cv2.blur(((r - g >= 6) & (r - bl >= 8) & (src.mean(-1) > 70)).astype(np.float32), (7, 7)) > 0.55
    cls = np.full(r.shape, PAVING, np.uint8)
    cls[red] = BRICK
    cls[green | canopy_mask] = BED
    cls[green & (tex < 12) & ~canopy_mask] = LAWN
    cls[np.minimum(lum_a, lum_b) < 22] = UNKNOWN
    cls[lean_mask & ~footprint_mask] = UNKNOWN
    for c in range(4):
        n, lab, st, _ = cv2.connectedComponentsWithStats((cls == c).astype(np.uint8), connectivity=4)
        small = st[:, cv2.CC_STAT_AREA] < min_px
        small[0] = False
        cls[small[lab] & (cls == c)] = UNKNOWN
    hole = (cls == UNKNOWN).astype(np.uint8)
    if hole.any():
        _, labels = cv2.distanceTransformWithLabels(hole, cv2.DIST_L2, 5, labelType=cv2.DIST_LABEL_PIXEL)
        ys, xs = np.nonzero(hole == 0)
        lut = np.zeros(labels.max() + 1, np.uint8)
        lut[labels[ys, xs]] = cls[ys, xs]
        cls = np.where(hole == 1, lut[labels], cls)
    return cls


def vectorise(cls, c, to_local, min_area=1.0, eps=1.0, grow=0.15):
    """Polygons (local metres) of class c, simplified by eps pixels and grown slightly so neighbours overlap."""
    mask = (cls == c).astype(np.uint8)
    mask = cv2.morphologyEx(mask, cv2.MORPH_OPEN, np.ones((3, 3), np.uint8))
    cs, hier = cv2.findContours(mask, cv2.RETR_CCOMP, cv2.CHAIN_APPROX_SIMPLE)
    polys = []
    if hier is None:
        return polys
    ring = lambda k: [to_local(float(p[0][0]), float(p[0][1])) for p in cv2.approxPolyDP(cs[k], eps, True)]
    for k, h in enumerate(hier[0]):
        if h[3] != -1:
            continue
        shell = ring(k)
        if len(shell) < 3:
            continue
        holes, j = [], h[2]
        while j != -1:
            hr = ring(j)
            if len(hr) >= 3 and abs(Polygon(hr).area) >= min_area:
                holes.append(hr)
            j = hier[0][j][0]
        p = Polygon(shell, holes).buffer(0)
        if p.area >= min_area:
            polys += parts(p.buffer(grow, join_style='mitre'))
    return polys


def parts(geom):
    if geom.is_empty:
        return []
    if isinstance(geom, Polygon):
        return [geom]
    return [g for g in getattr(geom, 'geoms', []) if isinstance(g, Polygon) and not g.is_empty]


def tiles(poly, cell=8.0):
    """Cuts a polygon on a cell grid so draped surfaces follow the terrain; yields CCW pieces."""
    x0, y0, x1, y1 = poly.bounds
    for i in range(int(math.floor(x0 / cell)), int(math.ceil(x1 / cell))):
        for j in range(int(math.floor(y0 / cell)), int(math.ceil(y1 / cell))):
            box = shapely.box(i * cell, j * cell, (i + 1) * cell, (j + 1) * cell)
            for p in parts(poly.intersection(box)):
                if p.area > 0.01:
                    yield orient(p, 1.0)


def triangles(poly):
    out = []
    for t in parts(shapely.constrained_delaunay_triangles(poly)):
        t = orient(t, 1.0)
        out.append(list(t.exterior.coords)[:3])
    return out


def rings(poly):
    """Boundary rings of an oriented polygon, each with the polygon's material on its left."""
    poly = orient(poly, 1.0)
    return [list(poly.exterior.coords)] + [list(r.coords) for r in poly.interiors]
