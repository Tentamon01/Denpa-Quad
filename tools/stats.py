"""Instruction histogram of game text. usage: python stats.py <game#>"""
import sys, struct, collections
from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM
g = sys.argv[1]
ex = open(f'extracted/{g}/exheader.bin', 'rb').read()
taddr, tpages, tsize = struct.unpack('<III', ex[0x10:0x1C])
raddr, rpages, rsize = struct.unpack('<III', ex[0x20:0x2C])
daddr, dpages, dsize = struct.unpack('<III', ex[0x30:0x3C])
bss, = struct.unpack('<I', ex[0x3C:0x40])
print('text', hex(taddr), hex(tsize), 'ro', hex(raddr), hex(rsize), 'data', hex(daddr), hex(dsize), 'bss', hex(bss))
c = open(f'extracted/{g}/code.bin', 'rb').read()
md = Cs(CS_ARCH_ARM, CS_MODE_ARM); md.detail = False
h = collections.Counter(); bad = 0; n = tsize // 4
for k in range(n):
    w = c[k*4:k*4+4]
    ins = list(md.disasm(w, taddr + k*4))
    if not ins: bad += 1; continue
    m = ins[0].mnemonic
    h[m] += 1
print('words', n, 'undecoded', bad)
print(h.most_common(80))
print('vfp/neon-ish:', sum(v for k, v in h.items() if k.startswith(('v', 'f'))))
