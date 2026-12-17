import os, struct, sys

# Replaces existing entries of an SA IMG v2 archive in place: new data is appended at the end
# and the directory entry is pointed at it. Usage: imgpatch.py <img> <file>... (entry = basename)
SECTOR = 2048


def main(img, files):
    with open(img, 'r+b') as f:
        magic, count = struct.unpack('<4sI', f.read(8))
        assert magic == b'VER2'
        dir_ = bytearray(f.read(count * 32))
        index = {}
        for i in range(count):
            name = dir_[i * 32 + 8:i * 32 + 32].split(b'\0')[0].decode('latin1').lower()
            index[name] = i
        f.seek(0, 2)
        end = (f.tell() + SECTOR - 1) // SECTOR
        for path in files:
            name = os.path.basename(path).lower()
            i = index[name]
            data = open(path, 'rb').read()
            sectors = (len(data) + SECTOR - 1) // SECTOR
            assert sectors < 0x10000, name
            f.seek(end * SECTOR)
            f.write(data + b'\0' * (sectors * SECTOR - len(data)))
            struct.pack_into('<IHH', dir_, i * 32, end, sectors, 0)
            print(f'{name}: {len(data)} bytes at sector {end}')
            end += sectors
        f.seek(8)
        f.write(dir_)


main(sys.argv[1], sys.argv[2:])
