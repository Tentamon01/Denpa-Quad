"""Disassemble whole functions: python tools/fn.py <game> <hex addr> [<hex addr> ...]
Ends each function at its last return before the next call target (using build/g1ins.pkl, made by tools/mkins.py)."""
import sys, pickle, bisect, re, struct
ins = pickle.load(open('build/g1ins.pkl', 'rb')); addr = [a for a, _, _ in ins]
starts = sorted({int(o[1:], 16) for a, m, o in ins if (m=='bl' or (len(m)==4 and m.startswith('bl'))) and o.startswith('#')})
d = open(f'extracted/{sys.argv[1]}/code.bin', 'rb').read(); base = 0x100000
def note(a, m, o):
    mm = re.match(r'(r\d+|sb|sl|fp|ip), \[pc, #(-?0x[0-9a-f]+)\]$', o)
    if m.startswith('ldr') and mm:
        t = a + 8 + int(mm.group(2), 16); return f'   ; =0x{struct.unpack_from("<I", d, t - base)[0]:x}'
    return ''
for h in sys.argv[2:]:
    f = int(h, 16); i = bisect.bisect_left(addr, f); n = bisect.bisect_right(starts, f)
    end = starts[n] if n < len(starts) else f + 400
    print(f'--- {f:06x}')
    for a, m, o in ins[i:bisect.bisect_left(addr, end)]: print(f'{a:06x} {m} {o}{note(a, m, o)}')
