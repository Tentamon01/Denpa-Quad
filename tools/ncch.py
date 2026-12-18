"""Inspect a 3DS CXI (NCCH) or cartridge image (NCSD).
usage: python ncch.py <file.cxi|file.3ds> [outdir] [partition-index]
Never commit outputs: they contain the game."""
import struct, sys, os

SECTOR = 0x200

def read_at(f, off, size):
    f.seek(off)
    b = f.read(size)
    if len(b) != size:
        raise ValueError(f"short read at {off:#x}: wanted {size:#x}, got {len(b):#x}")
    return b

def main(path, out=None):
    f = open(path, 'rb')
    f.seek(0, os.SEEK_END); file_size = f.tell()
    h = read_at(f, 0, 0x200)
    base = 0
    partition = None
    if h[0x100:0x104] == b'NCSD':
        requested = int(sys.argv[3], 0) if len(sys.argv) > 3 else None
        entries = [struct.unpack_from('<II', h, 0x120 + i * 8) for i in range(8)]
        candidates = [(i, off * SECTOR, size * SECTOR) for i, (off, size) in enumerate(entries)
                      if off and size and (requested is None or i == requested)]
        for i, off, size in candidates:
            if off + size > file_size or size < 0x200:
                continue
            ph = read_at(f, off, 0x200)
            if ph[0x100:0x104] == b'NCCH':
                base, partition, partition_size, h = off, i, size, ph
                break
        if partition is None:
            raise ValueError('no valid NCCH partition found (or requested partition is absent)')
    elif h[0x100:0x104] != b'NCCH':
        raise ValueError('not an NCCH/CXI or NCSD/3DS image')

    size, = struct.unpack('<I', h[0x104:0x108]);
    flags = h[0x188:0x190]
    noncrypto = bool(flags[7] & 4)
    fixed = bool(flags[7] & 1)
    ex_size, = struct.unpack('<I', h[0x180:0x184])
    exefs_off, exefs_sz = struct.unpack('<II', h[0x1A0:0x1A8])
    romfs_off, romfs_sz = struct.unpack('<II', h[0x1B0:0x1B8])
    ncch_size = size * SECTOR
    if base + ncch_size > file_size:
        raise ValueError(f'NCCH size {ncch_size:#x} exceeds image bounds')
    print(path, f'(partition {partition})' if partition is not None else '')
    print(' product:', h[0x150:0x160].rstrip(b'\0').decode(), ' flags:', flags.hex(),
          ' NoCrypto:', noncrypto, ' FixedKey:', fixed)
    print(' exheader size', hex(ex_size), 'exefs @', hex(exefs_off*0x200), hex(exefs_sz*0x200),
          'romfs @', hex(romfs_off*0x200), hex(romfs_sz*0x200))
    ex = read_at(f, base + 0x200, 0x400)
    print(' exheader name:', ex[:8], ' (readable => decrypted)' if ex[:8].isascii() and ex[0] else ' (garbled => encrypted)')
    eh = read_at(f, base + exefs_off*SECTOR, 0x200)
    files = []
    for i in range(10):
        n = eh[i*16:i*16+8].rstrip(b'\0')
        if not n: continue
        o, s = struct.unpack('<II', eh[i*16+8:i*16+16]); files.append((n.decode(errors='replace'), o, s))
    print(' exefs files:', files)
    rom_magic = read_at(f, base + romfs_off*SECTOR, 4) if romfs_sz else b''
    print(' romfs magic:', rom_magic)
    if out:
        os.makedirs(out, exist_ok=True)
        open(os.path.join(out, 'exheader.bin'), 'wb').write(ex)
        for n, o, s in files:
            if exefs_off*SECTOR + 0x200 + o + s > ncch_size:
                raise ValueError(f'ExeFS entry {n!r} exceeds NCCH bounds')
            data = read_at(f, base + exefs_off*SECTOR + 0x200 + o, s)
            open(os.path.join(out, 'exefs_' + n.strip('.')), 'wb').write(data)

if __name__ == '__main__':
    main(*sys.argv[1:3])
