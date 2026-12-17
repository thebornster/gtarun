import struct

VER = 0x1803FFFF  # RW 3.6.0.3, as SA's own files


def chunk(t, data):
    return struct.pack('<III', t, len(data), VER) + data


def ext(data=b''):
    return chunk(0x03, data)


def dff(verts, uvs, day, night, tris, mats, texname, filt=0x1102):
    """verts: [(x,y,z)], uvs: [(u,v)], day/night: [(r,g,b,a)], tris: [(a,b,c,mat)], mats: [(r,g,b,a)].
    texname is one name for all materials or a list with one per material."""
    names = [texname] * len(mats) if isinstance(texname, str) else texname
    flags = 0x02 | 0x04 | 0x08 | 0x40  # positions, textured, prelit, modulate material colour
    g = struct.pack('<IIII', flags | (1 << 16), len(tris), len(verts), 1)
    g += b''.join(struct.pack('<4B', *c) for c in day)
    g += b''.join(struct.pack('<2f', *t) for t in uvs)
    g += b''.join(struct.pack('<4H', b, a, m, c) for a, b, c, m in tris)
    xs, ys, zs = zip(*verts)
    cx, cy, cz = (max(xs) + min(xs)) / 2, (max(ys) + min(ys)) / 2, (max(zs) + min(zs)) / 2
    r = max(((x - cx) ** 2 + (y - cy) ** 2 + (z - cz) ** 2) ** 0.5 for x, y, z in verts)
    g += struct.pack('<4fII', cx, cy, cz, r, 1, 0)
    g += b''.join(struct.pack('<3f', *v) for v in verts)
    ml = struct.pack('<I', len(mats)) + struct.pack('<i', -1) * len(mats)
    mlist = chunk(0x01, ml)
    for col, name in zip(mats, names):
        tex = chunk(0x06, chunk(0x01, struct.pack('<I', filt)) + chunk(0x02, pad_str(name)) + chunk(0x02, pad_str('')) + ext())
        mlist += chunk(0x07, chunk(0x01, struct.pack('<I4BIIfff', 0, *col, 0, 1, 1.0, 1.0, 1.0)) + tex + ext())
    by_mat = {}
    for a, b, c, m in tris:
        by_mat.setdefault(m, []).extend((a, b, c))
    binmesh = struct.pack('<III', 0, len(by_mat), 3 * len(tris))
    for m, idx in sorted(by_mat.items()):
        binmesh += struct.pack('<II', len(idx), m) + struct.pack('<%dI' % len(idx), *idx)
    nightcols = struct.pack('<I', 1) + b''.join(struct.pack('<4B', *c) for c in night)
    geo = chunk(0x0F, chunk(0x01, g) + chunk(0x08, mlist) + ext(chunk(0x50E, binmesh) + chunk(0x253F2F9, nightcols)))
    frames = chunk(0x01, struct.pack('<I', 1) + struct.pack('<12fiI', 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, -1, 0)) + ext()
    clump = chunk(0x01, struct.pack('<III', 1, 0, 0))
    clump += chunk(0x0E, frames)
    clump += chunk(0x1A, chunk(0x01, struct.pack('<I', 1)) + geo)
    clump += chunk(0x14, chunk(0x01, struct.pack('<IIII', 0, 0, 5, 0)) + ext())
    clump += ext()
    return chunk(0x10, clump)


def pad_str(s):
    b = s.encode() + b'\0'
    return b + b'\0' * (-len(b) % 4)


def txd(name, w, h, bgra):
    tex = struct.pack('<II', 9, 0x1102) + name.encode().ljust(32, b'\0') + b''.ljust(32, b'\0')
    tex += struct.pack('<IIHHBBBB', 0x0500, 21, w, h, 32, 1, 4, 0)
    tex += struct.pack('<I', len(bgra)) + bgra
    native = chunk(0x15, chunk(0x01, tex) + ext())
    return chunk(0x16, chunk(0x01, struct.pack('<HH', 1, 2)) + native + ext())


def txd_mips(textures):
    """textures: [(name, [(w, h, bgra), ...])], mip levels largest first -> TXD with linear mipmapped filtering."""
    natives = b''
    for name, levels in textures:
        w, h, _ = levels[0]
        fmt = 0x0500 | (0x8000 if len(levels) > 1 else 0)
        tex = struct.pack('<II', 9, 0x1106) + name.encode().ljust(32, b'\0') + b''.ljust(32, b'\0')
        tex += struct.pack('<IIHHBBBB', fmt, 21, w, h, 32, len(levels), 4, 0)
        tex += b''.join(struct.pack('<I', len(d)) + d for _, _, d in levels)
        natives += chunk(0x15, chunk(0x01, tex) + ext())
    return chunk(0x16, chunk(0x01, struct.pack('<HH', len(textures), 2)) + natives + ext())


def col3(name, verts, faces):
    """verts: [(x,y,z)] within +-256 m of the origin, faces: [(a,b,c,surface)]."""
    xs, ys, zs = zip(*verts)
    lo, hi = (min(xs), min(ys), min(zs)), (max(xs), max(ys), max(zs))
    cen = tuple((a + b) / 2 for a, b in zip(lo, hi))
    rad = max(((x - cen[0]) ** 2 + (y - cen[1]) ** 2 + (z - cen[2]) ** 2) ** 0.5 for x, y, z in verts)
    vdata = b''.join(struct.pack('<3h', *(max(-32768, min(32767, round(c * 128))) for c in v)) for v in verts)
    vdata += b'\0' * (-len(vdata) % 4)
    fdata = b''.join(struct.pack('<3HBB', a, b, c, s, 0) for a, b, c, s in faces)
    head = 120
    off_v = head
    off_f = off_v + len(vdata)
    body = name.encode()[:21].ljust(22, b'\0') + struct.pack('<H', 0)
    body += struct.pack('<10f', *lo, *hi, *cen, rad)
    body += struct.pack('<HHHBBI', 0, 0, len(faces), 0, 0, 0x02)
    # offsets count from the size field, so they are 4 less than file positions
    body += struct.pack('<6I', 0, 0, 0, off_v - 4, off_f - 4, 0)
    body += struct.pack('<3I', 0, 0, 0)
    rec = body + vdata + fdata
    return b'COL3' + struct.pack('<I', len(rec)) + rec


def img(entries):
    """entries: [(name, bytes)] -> IMG v2 archive bytes."""
    SECTOR = 2048
    dir_sectors = (8 + 32 * len(entries) + SECTOR - 1) // SECTOR
    pos = dir_sectors
    head = b'VER2' + struct.pack('<I', len(entries))
    blobs = b''
    for name, data in entries:
        n = (len(data) + SECTOR - 1) // SECTOR
        head += struct.pack('<IHH', pos, n, 0) + name.encode().ljust(24, b'\0')
        blobs += data + b'\0' * (n * SECTOR - len(data))
        pos += n
    return head.ljust(dir_sectors * SECTOR, b'\0') + blobs
