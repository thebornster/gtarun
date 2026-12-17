import glob, math, sys, xml.etree.ElementTree as ET
from collections import Counter
nodes, ways, rels = {}, {}, {}
for f in sorted(glob.glob(sys.argv[1] + '/*.osm')):
    for e in ET.parse(f).getroot():
        t = {k.get('k'): k.get('v') for k in e.findall('tag')}
        if e.tag == 'node': nodes[e.get('id')] = (float(e.get('lat')), float(e.get('lon')), t)
        elif e.tag == 'way': ways[e.get('id')] = ([n.get('ref') for n in e.findall('nd')], t)
        elif e.tag == 'relation': rels[e.get('id')] = ([(m.get('type'), m.get('ref'), m.get('role')) for m in e.findall('member')], t)
lat0 = 35.76
def xy(n):
    la, lo, _ = nodes[n]; return ((lo - 51.375) * 111320 * math.cos(math.radians(lat0)), (la - lat0) * 110574)
def length(ns):
    p = [xy(n) for n in ns if n in nodes]; return sum(math.dist(a, b) for a, b in zip(p, p[1:]))
def area(ns):
    p = [xy(n) for n in ns if n in nodes]; return abs(sum(a[0]*b[1]-b[0]*a[1] for a, b in zip(p, p[1:]+p[:1]))) / 2
print('nodes', len(nodes), 'ways', len(ways), 'rels', len(rels))
for rid, (m, t) in rels.items():
    if t.get('boundary') or t.get('place'):
        print('rel', rid, t.get('admin_level'), t.get('name'), '|', t.get('name:en'))
for nid, (la, lo, t) in nodes.items():
    if t.get('place'): print('place', t.get('place'), t.get('name'), '|', t.get('name:en'), la, lo)
road = Counter(); bld = 0; lv = Counter(); barea = 0; parks = 0; parea = 0; hts = 0
for wid, (ns, t) in ways.items():
    if 'highway' in t: road[t['highway']] += length(ns)
    if 'building' in t:
        bld += 1; barea += area(ns)
        lv[t.get('building:levels', '?')] += 1; hts += 'height' in t
    if t.get('leisure') == 'park' or t.get('landuse') in ('grass', 'forest'):
        parks += 1; parea += area(ns)
print('roads (km):', {k: round(v/1000, 1) for k, v in road.most_common()})
print('buildings', bld, 'footprint km2', round(barea/1e6, 2), 'with height', hts)
print('levels', lv.most_common(15))
print('parks', parks, 'km2', round(parea/1e6, 2))
def ring(rid):
    segs = [ways[r][0] for ty, r, role in rels[rid][0] if ty == 'way' and role == 'outer' and r in ways]
    missing = sum(1 for ty, r, role in rels[rid][0] if ty == 'way' and r not in ways)
    pts = [n for s in segs for n in s if n in nodes]
    return pts, missing
def inside(p, poly):
    x, y = p; c = False
    for (x1, y1), (x2, y2) in zip(poly, poly[1:] + poly[:1]):
        if (y1 > y) != (y2 > y) and x < (x2 - x1) * (y - y1) / (y2 - y1) + x1: c = not c
    return c
for name in sys.argv[2:]:
    rid = next(r for r, (m, t) in rels.items() if t.get('name:en') == name)
    pts, missing = ring(rid)
    la = [nodes[n][0] for n in pts]; lo = [nodes[n][1] for n in pts]
    print(name, 'missing members', missing, 'bbox lat', min(la), max(la), 'lon', min(lo), max(lo))
    xs = [xy(n) for n in pts]
    print('  extent m', round(max(p[0] for p in xs) - min(p[0] for p in xs)), 'x', round(max(p[1] for p in xs) - min(p[1] for p in xs)))
rid = next(r for r, (m, t) in rels.items() if t.get('name:en') == 'Shahrak-e Ghods')
segs = [list(ways[r][0]) for ty, r, role in rels[rid][0] if ty == 'way' and role == 'outer']
chain = segs.pop(0)
while segs:
    for s in segs:
        if s[0] == chain[-1]: chain += s[1:]; break
        if s[-1] == chain[-1]: chain += s[::-1][1:]; break
    else: break
    segs.remove(s)
poly = [xy(n) for n in chain]
print('ring closed', chain[0] == chain[-1], 'leftover segs', len(segs), 'area km2', round(area(chain)/1e6, 2))
cen = lambda ns: (sum(xy(n)[0] for n in ns)/len(ns), sum(xy(n)[1] for n in ns)/len(ns))
road = Counter(); b = 0; bn = Counter(); named = set()
for wid, (ns, t) in ways.items():
    ns = [n for n in ns if n in nodes]
    if not ns or not inside(cen(ns), poly): continue
    if 'highway' in t:
        road[t['highway']] += length(ns)
        if t['highway'] in ('trunk', 'primary', 'secondary', 'tertiary') and t.get('name:en'): named.add(t['name:en'])
    if 'building' in t: b += 1; bn[t['building']] += 1
print('inside: buildings', b, bn.most_common(6))
print('roads km', {k: round(v/1000, 1) for k, v in road.most_common(10)})
print('major roads', sorted(named))
