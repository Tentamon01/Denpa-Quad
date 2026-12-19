#!/usr/bin/env python3
"""One unattended cycle of machine-generated drafts:  python tools/batch.py <NNN> <count> [--skip hex,hex]
pick the smallest undecompiled functions the title run executes -> tools/autogen.py -> build decomp + recomp -> shadow-run them in the title run ->
keep only the functions with 0 mismatches over >= 1 call (regenerate the file with exactly those) -> rebuild. Report in build/batch_<NNN>.txt."""
import sys, os, re, subprocess, glob
nnn, count = sys.argv[1], int(sys.argv[2]); skip = ''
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
if os.path.exists(out): os.remove(out)
r = run([sys.executable, '-I', 'tools/autogen.py', '1', out, '--pick', str(count)], env=env); log(r.stdout.strip().split('\n')[-2] if r.stdout.strip() else r.stderr[-500:])
errs = build()
if errs: log('BUILD ERRORS', *errs[:8]); sys.exit(1)
names = re.findall(r'GFUNC\(0x([0-9a-f]+), (?:u32|float), (sub_[0-9A-F]+)', open(out, encoding='utf-8').read())
run(['powershell', '-NoProfile', '-Command', f'$env:LIMIT="420"; $env:ONLY="{",".join(n for _, n in names)}"; & .\\build\\ab3.ps1 b{nnn} 2'], timeout=1500)
seen = {}
for l in open(f'build/b{nnn}.log', encoding='utf-8', errors='replace'):
    m = re.match(r'shadow (sub_\w+)\s+(\d+) calls, (\d+) checked, (\d+) memory mismatches, (\d+) register mismatches, (\d+) call mismatches, (\d+) r0 differences, (\d+) blocked', l)
    if m: seen[m.group(1)] = tuple(map(int, m.groups()[1:]))
good = [a for a, n in names if n in seen and seen[n][1] > 0 and not any(seen[n][2:])]
bad = [(n, seen[n]) for a, n in names if n in seen and any(seen[n][2:])]
never = [n for a, n in names if n not in seen or seen[n][1] == 0]
open(sk, 'w').write(' '.join(sorted(set(old) | {n[4:] for n in never} | {n[4:] for n, _ in bad})))
m = re.search(r'stopped at .*', open(f'build/b{nnn}.log', encoding='utf-8', errors='replace').read()); log('run:', m.group(0) if m else 'CRASHED (no end report)')
log(f'clean {len(good)} of {len(names)}; mismatching {bad}; never called {never}')
if len(good) != len(names):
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
