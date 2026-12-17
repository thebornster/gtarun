import struct, sys

# Shrinks uncompressed 32-bit textures (D3DFMT_A8R8G8B8 / X8R8G8B8) in an SA TXD to at most MAX pixels per side,
# box filtering, and rebuilds their mip chains. Other textures are copied as they are.
MAX = int(sys.argv[3]) if len(sys.argv) > 3 else 512


def resize(px, w, h, nw, nh):
    out = bytearray(nw * nh * 4)
    for y in range(nh):
        y0, y1 = y * h // nh, max(y * h // nh + 1, (y + 1) * h // nh)
        for x in range(nw):
            x0, x1 = x * w // nw, max(x * w // nw + 1, (x + 1) * w // nw)
            acc = [0, 0, 0, 0]
            for sy in range(y0, y1):
                row = (sy * w + x0) * 4
                for i in range(row, row + (x1 - x0) * 4, 4):
                    acc[0] += px[i]; acc[1] += px[i + 1]; acc[2] += px[i + 2]; acc[3] += px[i + 3]
            n = (y1 - y0) * (x1 - x0)
            o = (y * nw + x) * 4
            out[o:o + 4] = bytes(a // n for a in acc)
    return out


def shrink_native(body):
    # body: the struct chunk payload of a Texture Native.
    rfmt, fmt, w, h, depth, levels, rtype, flags = struct.unpack_from('<IIHHBBBB', body, 72)
    if fmt not in (21, 22) or max(w, h) <= MAX:
        return None
    first = struct.unpack_from('<I', body, 88)[0]
    px = body[92:92 + first]
    assert first == w * h * 4, (w, h, first)
    nw, nh = min(w, MAX), min(h, MAX)
    lvl = resize(px, w, h, nw, nh)
    chain = [lvl]
    if levels > 1:
        cw, ch = nw, nh
        while cw > 1 or ch > 1:
            mw, mh = max(1, cw // 2), max(1, ch // 2)
            lvl = resize(lvl, cw, ch, mw, mh)
            chain.append(lvl)
            cw, ch = mw, mh
    head = bytearray(body[:88])
    struct.pack_into('<HHBBBB', head, 80, nw, nh, depth, len(chain), rtype, flags)
    out = bytes(head) + b''.join(struct.pack('<I', len(l)) + bytes(l) for l in chain)
    print(f'  {body[8:40].split(b"\\0")[0].decode("latin1")}: {w}x{h} -> {nw}x{nh}, {len(chain)} levels')
    return out


def main(src, dst):
    d = open(src, 'rb').read()
    t, size, ver = struct.unpack_from('<III', d, 0)
    assert t == 0x16
    off = 12
    st, ss, sv = struct.unpack_from('<III', d, off)
    out = [d[off:off + 12 + ss]]
    off += 12 + ss
    while off < 12 + size:
        ct, csize, cver = struct.unpack_from('<III', d, off)
        chunk = d[off:off + 12 + csize]
        if ct == 0x15:
            bt, bsize, bver = struct.unpack_from('<III', chunk, 12)
            body = chunk[24:24 + bsize]
            rest = chunk[24 + bsize:]
            new = shrink_native(body)
            if new is not None:
                inner = struct.pack('<III', bt, len(new), bver) + new + rest
                chunk = struct.pack('<III', ct, len(inner), cver) + inner
        out.append(chunk)
        off += 12 + csize
    tail = d[off:]
    payload = b''.join(out)
    open(dst, 'wb').write(struct.pack('<III', t, len(payload), ver) + payload + tail)


main(sys.argv[1], sys.argv[2])
