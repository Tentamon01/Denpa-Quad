#!/usr/bin/env python3
"""Integration test of the generated functions: all active at once, no shadow check (hidden register conventions between translated callers and C++ callees only show here).
python tools/integrate.py [seconds] [min vblanks]   finds the functions that break the run one after the other (shortest failing prefix of the list) and prints them."""
import re, subprocess, sys, glob, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import limit; limit.apply()
os.chdir(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
newest = max(glob.glob('decomp/src/**/*.*', recursive=True) + glob.glob('runtime/*.*'), key=os.path.getmtime)
if not os.path.exists('build/denpa1.exe') or os.path.getmtime('build/denpa1.exe') < os.path.getmtime(newest): sys.exit(f'build/denpa1.exe is older than {newest}: build first (a failed build leaves the old program)')
limit = sys.argv[1] if len(sys.argv) > 1 else '6'; need = int(sys.argv[2]) if len(sys.argv) > 2 else 60
names = [n for f in sorted(glob.glob('decomp/src/game1/auto_*.cpp')) for n in re.findall(r'GFUNC\(0x[0-9a-f]+, \w+, (sub_[0-9A-F]+)', open(f, encoding='utf-8').read())]
def ok(sel):
    if not sel: return True
    subprocess.run(['powershell', '-NoProfile', '-Command', f'$env:LIMIT="{limit}"; $env:ONLY="{",".join(sel)}"; & .\\build\\ab3.ps1 bis 0'], capture_output=True)
    t = open('build/bis.log', encoding='utf-8', errors='replace').read(); m = re.search(r'stopped at emulated [\d.]+s, (\d+) vblanks', t)
    return bool(m) and int(m.group(1)) >= need and 'ACCESS VIOLATION' not in t and 'did not' not in t
# the picture must be one the original draws: frame 420 equals one of the original's frames 412..428 byte for byte (C++ code takes no emulated time, so the game can be a frame ahead)
def ref(v):
    f = f'build/fo_{v}'
    if not os.path.exists(f): subprocess.run(['powershell', '-NoProfile', '-Command', f'$env:LIMIT="12"; $env:VB="{v}"; $env:ONLY=""; & .\\build\\ab3v.ps1 fo_{v} 1'], capture_output=True)
    return open(f, 'rb').read()
def picture():
    if not os.path.exists('build/bis'): return []
    pic = open('build/bis', 'rb').read(); return [v for v in range(412, 429) if ref(v) == pic]
bad = []; want_picture = False
def ok(sel, run=ok):
    if want_picture and os.path.exists('build/bis'): os.remove('build/bis')
    return run(sel) and (not want_picture or not sel or bool(picture()))
def hunt():
    """drop functions until the run passes at the current length"""
    while len(bad) <= 25:
        sel = [n for n in names if n not in bad]
        if ok(sel): return True
        lo, hi = 0, len(sel)                   # sel[:lo] works, sel[:hi] fails
        while hi - lo > 1:
            mid = (lo + hi) // 2
            if ok(sel[:mid]): lo = mid
            else: hi = mid
        bad.append(sel[hi - 1]); print('breaks the run:', sel[hi - 1], f'(run of {limit} s)', flush=True)
    return False
good = hunt()                                  # short runs first (boot), then the long one: title and menu
if good: limit, need, want_picture = '12', 600, True; good = hunt(); print('frame 420 equals original frame:', picture() or 'NONE')
if good: limit, need = '60', 2000; good = hunt()
print('long run:', 'ok' if good else 'FAILS')
print('bad:', ','.join(b[4:] for b in bad) or 'none', 'of', len(names))
