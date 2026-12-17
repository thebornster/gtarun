import struct, sys

# mkpatch.py <out.asi> <addr>=<u32>...: a minimal PE32 DLL whose DllMain (on process attach) writes each
# u32 into the exe before WinMain runs, like StreamMemory.asi.
patches = [tuple(int(x, 0) for x in a.split('=')) for a in sys.argv[2:]]
body = b''.join(b'\xc7\x05' + struct.pack('<II', addr, val) for addr, val in patches)
code = bytes.fromhex('837c240801') + b'\x75' + bytes([len(body)]) + body + bytes.fromhex('b801000000' 'c20c00')
assert len(code) <= 0x100
dos = b'MZ' + b'\0' * 58 + struct.pack('<I', 0x40)
coff = struct.pack('<HHIIIHH', 0x14c, 1, 0, 0, 0, 0xE0, 0x2102)
opt = struct.pack('<HBBIIIIIIIIIHHHHHHIIIIHHIIIIII', 0x10b, 6, 0, 0x200, 0, 0, 0x1000, 0x1000, 0x2000,
                  0x10000000, 0x1000, 0x200, 4, 0, 0, 0, 4, 0, 0, 0x2000, 0x200, 0, 2, 0,
                  0x100000, 0x1000, 0x100000, 0x1000, 0, 16) + b'\0' * 40 + struct.pack('<II', 0x1100, 8) + b'\0' * 80
sec = b'.text\0\0\0' + struct.pack('<IIIIIIHHI', 0x1000, 0x1000, 0x200, 0x200, 0, 0, 0, 0, 0x60000020)
hdr = dos + b'PE\0\0' + coff + opt + sec
open(sys.argv[1], 'wb').write(hdr.ljust(0x200, b'\0') + (code.ljust(0x100, b'\0') + struct.pack('<II', 0x1000, 8)).ljust(0x200, b'\0'))
