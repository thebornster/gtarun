import glob,math,sys,xml.etree.ElementTree as ET
import matplotlib; matplotlib.use('Agg'); import matplotlib.pyplot as plt
lat0,lon0=35.759,51.374
L=lambda la,lo:((lo-lon0)*111320*math.cos(math.radians(lat0)),(la-lat0)*110574)
nodes={};ways=[]
for f in sorted(glob.glob('data/osm/*.osm')):
    for e in ET.parse(f).getroot():
        if e.tag=='node': nodes[e.get('id')]=L(float(e.get('lat')),float(e.get('lon')))
        elif e.tag=='way': ways.append((e.get('id'),[n.get('ref') for n in e.findall('nd')],{k.get('k'):k.get('v') for k in e.findall('tag')}))
X0,X1,Y0,Y1=map(float,sys.argv[2:6])
fig,ax=plt.subplots(figsize=(13,9))
for wid,nds,t in ways:
    p=[nodes[n] for n in nds if n in nodes]
    if not p or not any(X0<x<X1 and Y0<y<Y1 for x,y in p): continue
    xs,ys=zip(*p)
    if 'building' in t:
        ax.fill(xs,ys,color='#d9c7a0' if t.get('building')=='apartments' else '#cccccc',ec='k',lw=.6)
        cx,cy=sum(xs)/len(xs),sum(ys)/len(ys)
        lab=t.get('name','').translate(str.maketrans('۰۱۲۳۴۵۶۷۸۹','0123456789'))+(f"\n{t['height']}m" if 'height' in t else '')+(f" {t['building:levels']}L" if 'building:levels' in t else '')
        ax.text(cx,cy,lab or wid[-4:],ha='center',va='center',fontsize=8,clip_on=True)
    elif 'highway' in t:
        major=t['highway'] in('secondary','tertiary','primary','trunk','secondary_link')
        ax.plot(xs,ys,color='#666' if major else '#bbb',lw=2.5 if major else 1)
        if t.get('name:en') and major: ax.text(xs[len(xs)//2],ys[len(ys)//2],t['name:en'],fontsize=6,color='b',clip_on=True)
    elif t.get('leisure') or t.get('landuse') in('grass','forest','residential') or t.get('natural') or t.get('amenity'):
        ax.fill(xs,ys,color='#bfe3b0',alpha=.35,ec='g',lw=.4)
        ax.text(sum(xs)/len(xs),sum(ys)/len(ys),t.get('leisure',t.get('landuse',t.get('amenity',''))),fontsize=5,color='g',clip_on=True)
ax.set_xlim(X0,X1); ax.set_ylim(Y0,Y1); ax.set_aspect('equal'); ax.grid(alpha=.3)
plt.savefig(sys.argv[1],dpi=100)
