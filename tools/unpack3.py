"""Unpack game 3's RomFS containers (version 7): 12-byte header (ver, id, count) then count*28-byte entries
(hash, type, size, offset, 6, 1, x); each blob is LZ10/LZ11 data (usually BCH models/textures).
usage: python unpack3.py <romfs dir> <out dir>   Never commit outputs: they contain the game."""
import sys, os, struct
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from unpack1 import lz_decode

def main(src, dst):
    os.makedirs(dst, exist_ok=True); total = 0
    for f in sorted(os.listdir(src)):
        if not os.path.isfile(os.path.join(src, f)): continue
        d = open(os.path.join(src, f), 'rb').read()
        if len(d) < 12 or struct.unpack_from('<I', d, 0)[0] != 7: continue
        n = struct.unpack_from('<I', d, 8)[0]
        od = os.path.join(dst, f); os.makedirs(od, exist_ok=True)
        for i in range(n):
            h, t, size, off, a, b, x = struct.unpack_from('<7I', d, 12 + i * 28)
            blob = d[off:off + size]
            try:
                if blob[:1] in (b'\x10', b'\x11'): blob = lz_decode(blob)
            except Exception: pass
            ext = {b'BCH\0': 'bch', b'CGFX': 'cgfx'}.get(blob[:4], 'bin')
            open(os.path.join(od, f'{i:03d}_{h:08x}.{ext}'), 'wb').write(blob); total += 1
    print('entries', total)
main(*sys.argv[1:3])
