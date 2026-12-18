"""Heuristic: find LZ10 blocks inside game-1 containers, decode, report magics.
usage: python scan1.py <romfs dir> <out dir>"""
import sys, os, collections
sys.path.insert(0, os.path.dirname(__file__))
from unpack1 import lz_decode

src, dst = sys.argv[1:3]
magics = collections.Counter()
for n in sorted(os.listdir(src)):
    p = os.path.join(src, n)
    if not os.path.isfile(p) or len(n) != 8: continue
    b = open(p, 'rb').read(); i = 0x28; k = 0; used = 0
    while i < len(b) - 8:
        if b[i] == 0x10 and b[i+4] == 0x00:
            size = b[i+1] | b[i+2] << 8 | b[i+3] << 16
            if 32 <= size < 64 * 1024 * 1024:
                try:
                    d = lz_decode(b[i:])
                    if len(d) == size and d[:4].isascii() and (d[:4].isalpha() or d[:4] in (b'\x89PNG',)):
                        o = os.path.join(dst, n); os.makedirs(o, exist_ok=True)
                        open(os.path.join(o, f'{k:02d}_{i:x}.{d[:4].decode().lower()}'), 'wb').write(d)
                        magics[d[:4]] += 1; k += 1; used += 1
                except Exception: pass
        i += 1
    print(n, 'blocks', k)
print(magics.most_common())
