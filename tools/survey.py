"""Disassemble .code, check sanity, count SVCs. usage: python survey.py <game#>"""
import sys, struct, collections
from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM
g = sys.argv[1]
c = open(f'extracted/{g}/code.bin', 'rb').read()
base = 0x100000
md = Cs(CS_ARCH_ARM, CS_MODE_ARM); md.detail = False
print('first insns:')
for i in list(md.disasm(c[:48], base)):
    print(f'  {i.address:08x} {i.mnemonic} {i.op_str}')
# whole-text linear sweep of words: count svc and undefined
svc = collections.Counter(); bad = 0; total = 0
n = len(c) // 4
for k in range(n):
    w = struct.unpack_from('<I', c, k*4)[0]
    if (w >> 24) & 0xF == 0xF and (w >> 28) == 0xE:
        svc[w & 0xFFFFFF] += 1
print('svc immediates:', {hex(k): v for k, v in sorted(svc.items())})
# TLS-based IPC pattern: mrc p15,0,rX,c13,c0,3 = 0xEE1D?F70
ipc = sum(1 for k in range(n) if (struct.unpack_from('<I', c, k*4)[0] & 0xFFFF0FFF) == 0xEE1D0F70)
print('TLS reads (IPC sites):', ipc)
# ASCII strings of interest
import re
for m in re.finditer(rb'(?:[ -~]{6,})', c):
    s = m.group().decode()
    if any(t in s for t in ('.bcres', '.bcfnt', 'rom:/', 'romfs:', '.cgfx', 'ctr', 'srv:')):
        print(' str', hex(base + m.start()), s[:80])
        if sum(1 for _ in [0]) and False: break
