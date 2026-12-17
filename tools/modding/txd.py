import struct, sys
# Lists textures in an SA (D3D9 native) TXD: name, size, format, mip count, bytes.
def textures(d):
    off = 12  # TexDictionary header
    stype, ssize, _ = struct.unpack_from('<III', d, off); off += 12 + ssize  # struct
    out = []
    while off < len(d):
        t, size, ver = struct.unpack_from('<III', d, off)
        if t != 0x15: break
        body = off + 12
        st, ss, _ = struct.unpack_from('<III', d, body)
        s = body + 12
        platform, filt = struct.unpack_from('<II', d, s)
        name = d[s+8:s+40].split(b'\0')[0].decode('latin1')
        rfmt, d3dfmt, w, h, depth, mips, rtype, flags = struct.unpack_from('<IIHHBBBB', d, s+72)
        out.append((name, w, h, d3dfmt, mips, ss, off, size))
        off = body + size
    return out
if __name__ == '__main__':
    d = open(sys.argv[1], 'rb').read()
    tot = 0
    for name, w, h, fmt, mips, ss, off, size in textures(d):
        f = struct.pack('<I', fmt) if fmt > 0xff else str(fmt)
        print(f'{name:24} {w:5}x{h:<5} fmt={f} mips={mips} bytes={ss}')
        tot += ss
    print('total', tot)
