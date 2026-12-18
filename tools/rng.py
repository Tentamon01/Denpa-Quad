"""Disassemble an address range: python tools/rng.py <hex start> <hex end>  (uses build/g1ins.pkl; literal-pool values annotated)"""
import sys, pickle, struct, re
ins = pickle.load(open('build/g1ins.pkl', 'rb')); d = open('extracted/1/code.bin', 'rb').read(); base = 0x100000
lo, hi = int(sys.argv[1], 16), int(sys.argv[2], 16)
for a, m, o in ins:
    if lo <= a < hi:
        mm = re.match(r'(r\d+|sb|sl|fp|ip), \[pc, #(-?0x[0-9a-f]+)\]$', o); n = ''
        if m.startswith('ldr') and mm: n = f'   ; =0x{struct.unpack_from("<I", d, a + 8 + int(mm.group(2), 16) - base)[0]:x}'
        print(f'{a:06x} {m} {o}{n}')
