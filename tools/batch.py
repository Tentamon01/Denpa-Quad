#!/usr/bin/env python3
"""One unattended cycle of machine-generated drafts:  python tools/batch.py <NNN> <count> [--skip hex,hex]
(count "redo": generate and check the functions already in the file again, after a generator change)
pick the smallest undecompiled functions the title run executes -> tools/autogen.py -> build decomp + recomp -> shadow-run them in the title run ->
keep only the functions with 0 mismatches over >= 1 call (regenerate the file with exactly those) -> rebuild. Report in build/batch_<NNN>.txt."""
import sys, os, re, subprocess, glob
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import limit; limit.apply()
nnn = sys.argv[1]; redo = sys.argv[2] == 'redo'; count = 0 if redo else int(sys.argv[2]); skip = ''
if '--skip' in sys.argv: skip = sys.argv[sys.argv.index('--skip') + 1]
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__))); os.chdir(root)
out = f'decomp/src/game1/auto_{nnn}.cpp'; rep = open(f'build/batch_{nnn}.txt', 'w', encoding='utf-8')
def log(*a):
    s = ' '.join(str(x) for x in a); print(s, flush=True); rep.write(s + '\n'); rep.flush()
def run(cmd, **k): return subprocess.run(cmd, capture_output=True, text=True, encoding='utf-8', errors='replace', **k)
def build():
    for f in glob.glob('build/obj1/auto_*.obj'): os.remove(f)
    r1 = run(['powershell', '-NoProfile', '-File', 'build.ps1', '-Game', '1'])
    errs = [l for l in (r1.stdout + r1.stderr).split('\n') if re.search(r'error|LNK', l)]
    r2 = run(['powershell', '-NoProfile', '-File', 'build.ps1'], cwd='decomp')
    errs2 = [l for l in (r2.stdout + r2.stderr).split('\n') if re.search(r' error |LNK', l)]
    return errs + errs2
sk = 'build/batch_skip.txt'
old = open(sk).read().split() if os.path.exists(sk) else []
env = dict(os.environ); env['SKIP'] = ','.join([x for x in [skip] + old if x])
what = re.findall(r'^GFUNC\(0x([0-9a-f]+)', open(out, encoding='utf-8').read(), re.M) if redo else ['--pick', str(count)]
if os.path.exists(out): os.remove(out)
r = run([sys.executable, '-I', 'tools/autogen.py', '1', out] + what, env=env); log(r.stdout.strip().split('\n')[-2] if r.stdout.strip() else r.stderr[-500:])
errs = build()
for _ in range(8):                                             # functions that do not compile are dropped
    lines = open(out, encoding='utf-8').read().split('\n'); nope = set()
    for e in errs:
        m = re.search(r'auto_%s\.cpp\((\d+)\)' % nnn, e)
        if not m: continue
        for k in range(int(m.group(1)) - 1, -1, -1):
            g = re.match(r'GFUNC\(0x([0-9a-f]+)', lines[k])
            if g: nope.add(g.group(1)); break
    if not nope: break
    log('does not compile:', *sorted(nope), '|', errs[0][-160:]); old += [x.upper() for x in nope]; open(sk, 'w').write(' '.join(sorted(set(old))))
    rest = [a for a in re.findall(r'(?m)^GFUNC\(0x([0-9a-f]+)', '\n'.join(lines)) if a not in nope]
    os.remove(out); run([sys.executable, '-I', 'tools/autogen.py', '1', out] + rest, env=env); errs = build()
if errs: log('BUILD ERRORS', *errs[:8]); sys.exit(1)
names = re.findall(r'GFUNC\(0x([0-9a-f]+), (?:u32|float), (sub_[0-9A-F]+)', open(out, encoding='utf-8').read())
crashed = []
while True:                                                    # a function that kills the run is dropped and the run repeated
    act = [n for _, n in names if n not in crashed]
    if not act or len(crashed) > 40: log('too many crashes', crashed); sys.exit(1)
    run(['powershell', '-NoProfile', '-Command', f'$env:LIMIT="420"; $env:ONLY="{",".join(act)}"; & .\\build\\ab3.ps1 b{nnn} 2'], timeout=1500)
    txt = open(f'build/b{nnn}.log', encoding='utf-8', errors='replace').read(); m = re.search(r'stopped at emulated [\d.]+s, (\d+) vblanks', txt)
    if m and int(m.group(1)) >= 600 and 'ACCESS VIOLATION' not in txt: break
    last = re.findall(r'check (sub_\w+)', open(f'build/b{nnn}.err', encoding='utf-8', errors='replace').read())
    if not last or last[-1] in crashed: log('run ended early, no culprit:', m.group(0) if m else 'no report'); sys.exit(1)
    crashed.append(last[-1]); log('kills the run:', last[-1], m.group(0) if m else '')
names = [(a, n) for a, n in names if n not in crashed]; total = len(names) + len(crashed)
open(sk, 'w').write(' '.join(sorted(set(old) | {n[4:] for n in crashed}))); old = open(sk).read().split()
seen = {}
for l in open(f'build/b{nnn}.log', encoding='utf-8', errors='replace'):
    m = re.match(r'shadow (sub_\w+)\s+(\d+) calls, (\d+) checked, (\d+) memory mismatches, (\d+) register mismatches, (\d+) call mismatches, (\d+) r0 differences, (\d+) blocked', l)
    if m: seen[m.group(1)] = tuple(map(int, m.groups()[1:]))
sys.path.insert(0, 'tools'); import draft as D
void = {f'sub_{a:06X}' for a in D.void_functions(1)}           # nobody reads the result: whatever is left in r0 does not matter
seen = {n: (v[:5] + (0,) + v[6:] if n in void else v) for n, v in seen.items()}
sites = {m.group(1): [int(x, 16) for x in m.group(2).split()] for m in re.finditer(r'(?m)^returns (sub_\w+):((?: [0-9a-f]+)*)', txt)}
isf = D.float_returns(1); wrong = {}
for a, n in names:
    b = set().union(*[D.results_read_at(1, int(a, 16), lr, int(a, 16) in isf) for lr in sites.get(n, [])] or [set()])
    if b: wrong[n] = sorted(b)
log('a caller reads another result register:', wrong)
good = [a for a, n in names if n in seen and seen[n][1] > 0 and not any(seen[n][2:]) and n not in wrong]
bad = [(n, seen[n]) for a, n in names if n in seen and (any(seen[n][2:]) or n in wrong)]
never = [n for a, n in names if n not in seen or seen[n][1] == 0]
open(sk, 'w').write(' '.join(sorted(set(old) | {n[4:] for n in never} | {n[4:] for n, _ in bad})))
m = re.search(r'stopped at .*', open(f'build/b{nnn}.log', encoding='utf-8', errors='replace').read()); log('run:', m.group(0) if m else 'CRASHED (no end report)')
log(f'clean {len(good)} of {total}; mismatching {bad}; never called {never}')
if len(good) != total:
    if os.path.exists(out): os.remove(out)
    if good:
        r = run([sys.executable, '-I', 'tools/autogen.py', '1', out] + good, env=env)
        errs = build()
        if errs: log('REBUILD ERRORS', *errs[:8]); sys.exit(1)
    else:
        sys.exit(0)
# everything active at once, unchecked: the game must still run (tools/integrate.py drops what breaks it)
r = run([sys.executable, 'tools/integrate.py']); log(r.stdout.strip() or r.stderr[-400:])
m = re.search(r'^bad: (\S+)', r.stdout, re.M); broke = [] if not m or m.group(1) == 'none' else m.group(1).split(',')
if 'long run: ok' not in r.stdout: log('INTEGRATION FAILS: not usable as it is'); sys.exit(1)
mine = [a for a in good if a.upper().zfill(6) not in broke]
if broke and len(mine) == len(good): log('an older file holds the broken function'); sys.exit(1)
if len(mine) != len(good):
    open(sk, 'a').write(' ' + ' '.join(broke)); good = mine; os.remove(out)
    run([sys.executable, '-I', 'tools/autogen.py', '1', out] + good, env=env); errs = build()
    if errs: log('REBUILD ERRORS', *errs[:8]); sys.exit(1)
log('kept', len(good), 'functions in', out)
tot = sum(seen[n][0] for a, n in names if a in good); log('verified calls in total:', tot)
chk = sum(seen[n][1] for a, n in names if a in good); thin = sum(seen[n][1] < 3 for a, n in names if a in good)
frames = re.search(r'stopped at emulated [\d.]+s, (\d+) vblanks', txt).group(1)
p = 'decomp/PLAN.md'; t = open(p, encoding='utf-8', newline='').read(); head = '| auto_' ; k = t.rindex(head); k = t.index('\n', k) + 1
row = f'| auto_{nnn}.cpp | {len(good)} | {int(frames):,} frames, {tot:,} calls, {chk:,} of them checked ({thin} functions with fewer than 3 checks) | 0 differences; integration ok |'
if f'| auto_{nnn}.cpp' in t: t = re.sub(r'(?m)^\| auto_%s\.cpp [^\r\n]*' % nnn, lambda m: row, t)
else: t = t[:k] + row + ('\r\n' if '\r\n' in t else '\n') + t[k:]
open(p, 'w', encoding='utf-8', newline='').write(t)
log(row)
