import struct, sys

# Builds StreamMemory.asi: a minimal PE32 DLL whose DllMain raises the 50 MB streaming budget that
# CStreaming::Init2 (mov [0x8A5A80], 0x3200000 at 0x5B8E64) sets, to 256 MB.
code = bytes.fromhex('837c240801' '750a' 'c7056a8e5b0000000010' 'b801000000' 'c20c00')
dos = b'MZ' + b'\0' * 58 + struct.pack('<I', 0x40)
coff = struct.pack('<HHIIIHH', 0x14c, 1, 0, 0, 0, 0xE0, 0x2102)
opt = struct.pack('<HBBIIIIIIIIIHHHHHHIIIIHHIIIIII', 0x10b, 6, 0, 0x200, 0, 0, 0x1000, 0x1000, 0x2000,
                  0x10000000, 0x1000, 0x200, 4, 0, 0, 0, 4, 0, 0, 0x2000, 0x200, 0, 2, 0,
                  0x100000, 0x1000, 0x100000, 0x1000, 0, 16) + b'\0' * 40 + struct.pack('<II', 0x1100, 8) + b'\0' * 80
sec = b'.text\0\0\0' + struct.pack('<IIIIIIHHI', 0x1000, 0x1000, 0x200, 0x200, 0, 0, 0, 0, 0x60000020)
hdr = dos + b'PE\0\0' + coff + opt + sec
open(sys.argv[1], 'wb').write(hdr.ljust(0x200, b'\0') + (code.ljust(0x100, b'\0') + struct.pack('<II', 0x1000, 8)).ljust(0x200, b'\0'))
