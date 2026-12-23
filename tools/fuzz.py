#!/usr/bin/env python3
"""Differential test of the machine-generated functions on made-up inputs (no game run): python -I tools/fuzz.py [trials] [auto file ...]
                                                                              python -I tools/fuzz.py show <name> <seed>      (after a run: one trial in detail)
                                                                              python -I tools/fuzz.py hand [trials]        the hand-written functions instead (report build/fuzz_hand.txt)
The original instructions (each function translated on its own) and the C++ run from the same made-up registers and memory; calls to other functions are recorded and answered by
a common stand-in (tools/fuzz_main.cpp). Report: build/fuzz.txt with, per function, ok/BAD, the number of trials and how many of its blocks the trials reached. Test tool only."""
import sys, os, re, glob, subprocess, struct, pickle
os.chdir(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))); sys.path[:0] = ['tools', 'translator']
import limit; limit.apply()
import draft as D, lift
G = 1; SRC = 'decomp/src/game1'; OUT = 'build/fuzz'

def shared_endings(addrs):
    """the generator includes pieces that lie outside a function and are jumped to with its stack frame in place (a shared ending); the original must consist of the same instructions"""
    ins = {x: (m, o) for x, m, o in pickle.load(open(f'build/g{G}ins.pkl', 'rb'))}
    def ending(t):                                                         # takes values from the stack before it puts any there
        for x in range(t, t + 0x400, 4):
            m, o = ins.get(x, ('', ''))
            if m.startswith(('pop', 'vpop')) or m == 'add' and o.startswith('sp, sp'): return True
            if not m or m.startswith(('push', 'vpush')) or m == 'sub' and o.startswith('sp, sp') or m == 'bx': return False
        return False
    for a in addrs:
        fn = D.Func(G, a); out = {D.branch_target(i) for i in fn.insns.values() if not D._is_call(i.mnemonic) and not i.mnemonic.startswith('blx')} - {None} - set(fn.insns)
        if any(ending(t) for t in out): D.draft(G, a, full=True)                 # (fills D.Func.absorb)

def original(a, name, gen, code, covn):
    """C++ text of the original instructions of one function; every call leaves it with g_call set"""
    fn = D.Func(G, a); ins = fn.insns; lead = {a}; after = set(); consts = set()
    for x, i in ins.items():
        t = D.branch_target(i); call = D._is_call(i.mnemonic) or i.mnemonic.startswith('blx')
        if call: after.add(x + 4)
        elif t is not None:
            if t in ins: lead.add(t)
            lead.add(x + 4)
        elif D.is_return(i): lead.add(x + 4)
        if D.jump_table(code, i) is not None:
            n = D.table_size(ins, x) or 8; lead |= {D.word(code, x + 8 + 4 * k) for k in range(n)} | {x + 4}
        if i.mnemonic[:3] in ('cmp', 'cmn', 'sub', 'teq', 'tst'):
            m = re.search(r'#(-?(?:0x)?[0-9a-f]+)$', i.op_str)
            if m: consts |= {int(m.group(1), 0) & 0xffffffff, -int(m.group(1), 0) & 0xffffffff}
        m = re.search(r'\[pc, #(-?(?:0x)?[0-9a-f]+)\]$', i.op_str)
        if m and i.mnemonic.startswith('ldr'): consts.add(D.word(code, x + 8 + int(m.group(1), 0)))
    lead = {x for x in lead if x in ins}; after = {x for x in after if x in ins}; body = []; cov = {x: k for k, x in enumerate(sorted(lead))}
    gen.inchunk = lambda A, t: t in ins
    for x in sorted(ins):
        w = D.word(code, x); link = (w >> 24) & 15 == 11 and w >> 28 != 15 or (w & 0x0FFFFFF0) == 0x012FFF30 or w >> 25 == 0x7d
        if link: gen.inchunk = lambda A, t: False
        t, key = gen.insn(x, w); gen.inchunk = lambda A, t: t in ins
        if t is None: t = f'unimpl(c,{x}u,0x{w:08x}u);'
        if ins[x].mnemonic == 'push' and D.padding_push('push', ins[x].op_str): t += ' ST32(c.r[13], g_poison);'      # the slot of the padding register is unset stack memory
        if ins[x].mnemonic == 'pop' and D.padding_push('pop', ins[x].op_str): t = f'{t.split("c.pc=")[0]} c.r[3]=g_poison; {t[len(t.split("c.pc=")[0]):]}'      # and what is popped from it is not a value
        if link: t = t.replace('c.r[14]=', 'g_call=1; c.r[14]=', 1)
        tgt = D.branch_target(ins[x])
        if not link and tgt is not None and tgt in ins and tgt <= x: t = t.replace(f'c.pc={tgt}u; return;', f'if(++g_bk>20000||g_over){{g_over=1;return;}} goto L_{tgt:x};')
        body.append((f'L_{x:x}: ' if x in lead or x in after else '') + (f'g_cov[{covn + cov[x]}]=1; ' if x in cov else '') + t)
        if x + 4 not in ins: body.append(f'c.pc={x + 4}u; return;')
    txt = f'void o_{a:x}(CPU& c) {{ switch (c.pc) {{\n' + '\n'.join(f'case 0x{x:x}u: goto L_{x:x};' for x in sorted(lead | after)) + '\ndefault: g_wild = 1; return; }\n' + '\n'.join(body) + '\n}\n'
    return txt, len(cov), sorted(consts)

def hand_stubs(autos):
    """hand-decompiled functions the generated code calls directly: answered by the stand-in too; returns (C++ text, callee rows)"""
    names = {n for n in re.findall(r'\b([A-Z]\w+)\(', autos) if n not in ('GFUNC', 'HAND', 'Frame', 'L')}; txt = []; rows = {}
    for f in glob.glob(f'{SRC}/*.cpp'):
        if os.path.basename(f).startswith('auto_'): continue
        for m in re.finditer(r'^GFUNC(?:_R5)?\((0x\w+), ([\w *]+), (\w+), \((.*?)\)\) ', open(f, encoding='utf-8').read(), re.M):
            ad, rt, n, ps = int(m.group(1), 16), m.group(2), m.group(3), [p.strip() for p in re.sub(r'/\*.*?\*/', '', m.group(4)).split(',') if p.strip()]
            fl = [p.startswith('float') for p in ps]; ni = fl.count(False); nf = fl.count(True)
            rows[ad] = ((1 << min(ni, 4)) - 1, (1 << nf) - 1, max(0, ni - 4), 1 if rt == 'float' else 2 if rt == 'void' else 0, {'bool': 1, 'u8': 0xff, 'u16': 0xffff}.get(rt, 0xffffffff), 0, 0, 0x3fffff)
            if n not in names: continue
            I = [f'addr_of(p{k})' if '*' in ps[k] else f'(u32)p{k}' for k in range(len(ps)) if not fl[k]]; Fl = [f'p{k}' for k in range(len(ps)) if fl[k]]
            arg = {f'a{k}': v for k, v in enumerate(I)}; arg.update({f'f{k}': v for k, v in enumerate(Fl)})
            order = 'a0 a1 a2 a3 f0 f1 a4 a5 f2 f3 a6 a7 f4 f5 a8 a9 f6 f7 a10 a11'.split()
            call = f'{"guest_callf" if rt == "float" else "guest_call"}(0x{ad:x}, ' + ', '.join(arg.get(o, '0.0f' if o[0] == 'f' else '0') for o in order) + ')'
            par = ', '.join(('float' if fl[k] else re.match(r'(?:const )?\w+(?:\s*\*)?', p).group(0)) + f' p{k}' for k, p in enumerate(ps)); names.discard(n)
            txt.append(f'{rt} {n}({par}) {{ ' + (f'return G<{rt[:-1].strip()}>(' + call + ')' if '*' in rt else f'return ({rt})' + call if rt != 'void' else call) + '; }')
    return '#include "stubs.h"\n#include "small.h"\n#include "engine.h"\n#include "title.h"\n' + '\n'.join(txt) + '\n', rows

HELPERS = (0x13f378, 0x13f394, 0x20bde8, 0x1fb178)          # small functions the hand-written code contains instead of calling them: the original's run too
def cm(a): return sum(1 << k for k, x in enumerate(['r0', 'r1', 'r2', 'r3', 'r12', 'r14'] + [f's{n}' for n in range(16)]) if x in D.clobbers(G, a))      # registers it can change
def xm(a): return sum(1 << k for k, x in enumerate(D.XREGS) if x in D.extra_results(G, a))
def hand_rows():
    """signature of every hand-written function: address -> (name, result type)"""
    return [(ad, n, rt) for ad, (n, ps, rt) in sorted(D.load_known(G).items()) if not n.startswith('sub_')]

def build(files, hand=False):
    os.makedirs(OUT, exist_ok=True); code = D.read_code(G); gen = lift.Gen(0x100000, len(code), None)
    autos = ''.join(open(f, encoding='utf-8').read() for f in files)
    fns = [(int(m.group(1), 16), m.group(2)) for m in re.finditer(r'^GFUNC\((0x\w+), \w+, (\w+),', autos, re.M)] if not hand else sorted([(a, n) for a, n, _ in hand_rows()] + [(a, f'helper_{a:x}') for a in HELPERS])
    rtype = {a: rt for a, _, rt in hand_rows()} if hand else {}
    if not hand: shared_endings([a for a, _ in fns])
    parts = []; rows = []; cov = 0; ks = []; retf = D.float_returns(G); void = D.void_functions(G)
    for a, n in fns:
        t, nc, cs = original(a, n, gen, code, cov); parts.append(t); fl, ns, _ = D.inputs(G, a); cs = cs[:60]
        if cs: ks.append(f'static const uint32_t k_{a:x}[] = {{' + ','.join(f'{c}u' for c in cs) + '};')
        ii = sum(1 << k for k in D.int_inputs(G, a))
        rows.append(f'{{0x{a:x}u, o_{a:x}, "{n}", {ii}u, {sum(1 << k for k in fl)}u, {ns}u, {(1 if rtype.get(a) == 'float' else 2 if rtype.get(a) == 'void' else 0) if hand else 1 if a in retf else 2 if a in void else 0}, {0xff if rtype.get(a) == 'bool' else 0xffffffff}u, {0 if hand else xm(a)}u, {cov}, {nc}, {f"k_{a:x}" if cs else "nullptr"}, {len(cs)}}}'); cov += nc
    handtxt, hrows = hand_stubs(autos); calls = {}
    for t in D._inputs[G] if hasattr(D, '_inputs') else []:
        fl, ns, esc = D.inputs(G, t); calls[t] = (sum(1 << k for k in D.int_inputs(G, t)), sum(1 << k for k in fl), min(ns, 8), 1 if t in retf else 0, 0xffffffff, 0 if hand else xm(t), int(esc), 0x3fffff if hand else cm(t))
    calls.update(hrows)
    W = lift.write_if_changed; head = '#include "rt.h"\nextern uint8_t g_cov[]; extern int g_call, g_over, g_bk, g_wild; extern uint32_t g_poison;\n'
    # a misaligned word or halfword access means the made-up data was not a valid object: such a trial does not count
    head += ('template <class T> inline T& al(uint32_t a) { if (a & (sizeof(T) - 1)) g_wild = 1; return *(T*)(M + a); }\n#undef LD16\n#undef LD32\n#undef ST16\n#undef ST32\n'
             '#define LD16(a) al<uint16_t>((uint32_t)(a))\n#define LD32(a) al<uint32_t>((uint32_t)(a))\n#define ST16(a,v) (al<uint16_t>((uint32_t)(a)) = (uint16_t)(v))\n#define ST32(a,v) (al<uint32_t>((uint32_t)(a)) = (uint32_t)(v))\n')
    NP = 6; proto = ''.join(f'void o_{a:x}(CPU&);\n' for a, _ in fns)
    for k in range(NP): W(f'{OUT}/orig{k}.cpp', head + ''.join(parts[k::NP]))
    W(f'{OUT}/table.cpp', '#include "rt.h"\nstruct OrigFn { uint32_t addr; void (*run)(CPU&); const char* name; unsigned ints, floats, nstk; int ret; uint32_t mask; unsigned extra; int cov0, ncov; const uint32_t* consts; int nconst; };\n'
      'struct Callee { uint32_t addr; unsigned ints, floats, nstk; int ret; uint32_t mask; unsigned extra; int esc; unsigned clob; };\nextern const bool DEEP; extern const OrigFn ORIG[]; extern const int NORIG; extern const Callee CALLEES[]; extern const int NCALLEES;\n'
      + proto + '\n'.join(ks) + '\nconst OrigFn ORIG[] = {\n' + ',\n'.join(rows) + f'}};\nconst int NORIG = {len(rows)};\nconst Callee CALLEES[] = {{\n'
      + ',\n'.join(f'{{0x{a:x}u, {i}u, {f}u, {s}u, {r}, {m}u, {x}u, {e}, {q}u}}' for a, (i, f, s, r, m, x, e, q) in sorted(calls.items())) + f'}};\nconst int NCALLEES = {len(calls)};\nconst bool DEEP = {str(hand).lower()};\n')
    W(f'{OUT}/hand.cpp', handtxt)
    src = [f'{OUT}/orig{k}.cpp' for k in range(NP)] + [f'{OUT}/table.cpp'] + ([] if hand else [f'{OUT}/hand.cpp']) + ['tools/fuzz_main.cpp', f'{SRC}/stubs.cpp'] + list(files)
    obj = lambda f: f'{OUT}/' + os.path.basename(f)[:-4] + '.obj'                                      # compiled again only when it or a header changed
    hdr = max(os.path.getmtime(h) for h in glob.glob('decomp/src/**/*.h', recursive=True) + glob.glob('runtime/*.h') + [f'{SRC}/stubs.inc'])
    old = [f for f in src if not os.path.exists(obj(f)) or os.path.getmtime(obj(f)) <= max(os.path.getmtime(f), 0 if '/orig' in f or 'table' in f else hdr)]
    if os.path.exists('build/fuzz.exe'): os.remove('build/fuzz.exe')
    bat = '@for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\\Microsoft Visual Studio\\Installer\\vswhere.exe" -latest -property installationPath`) do @call "%%i\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul\n'
    if old: bat += '@cl /nologo /c /MP4 /O1 /bigobj /std:c++17 /EHsc /wd4102 /D_CRT_SECURE_NO_WARNINGS /DDENPA_ORACLE /DDENPA_FUZZ /Iruntime /Idecomp\\src /Idecomp\\src\\game1 /Fobuild\\fuzz\\ ' + ' '.join(old).replace('/', '\\') + ' || exit /b 1\n'
    open('build/fuzz.bat', 'w').write(bat + '@link /nologo /out:build\\fuzz.exe ' + ' '.join(map(obj, src)).replace('/', '\\') + '\n')
    r = subprocess.run(['cmd', '/c', 'build\\fuzz.bat'], capture_output=True, text=True, errors='replace')
    if r.returncode: print('\n'.join(l for l in r.stdout.split('\n') if 'error' in l)[:4000]); sys.exit(1)
    return len(rows)

def run(n, trials, procs=6):
    """the functions in slices, several test programs side by side (each uses about 100 MB; the 3 GB budget covers all of them)"""
    from concurrent.futures import ThreadPoolExecutor
    step = max(1, min(40, n // (procs * 4) + 1))
    with ThreadPoolExecutor(procs) as ex: return [l for part in ex.map(lambda i: run_slice(i, min(n, i + step), trials), range(0, n, step)) for l in part]

def run_slice(i, n, trials):
    res = []
    while i < n:
        out = subprocess.run([os.path.abspath('build/fuzz.exe'), f'extracted/{G}/code.bin', str(trials), str(i)], capture_output=True, text=True, errors='replace', env=dict(os.environ, FUZZ_TO=str(n)))
        L = [l for l in out.stdout.split('\n') if l.startswith('FN ')]; res += L; i += len(L)
        if i >= n: break
        d = [l for l in out.stdout.split('\n') if l and not l.startswith('FN ')]; res.append('FN ' + (d[-1][5:].replace(' ', ' BAD ', 1) if d and d[-1].startswith('DIED') else f'#{i} BAD exit {out.returncode} {d[-1:]}')); i += 1
    return res

if __name__ == '__main__':
    if sys.argv[1:2] == ['show']: print(subprocess.run([os.path.abspath('build/fuzz.exe'), f'extracted/{G}/code.bin', '1', '0', sys.argv[2], sys.argv[3]], capture_output=True, text=True).stdout); sys.exit()
    hand = sys.argv[1:2] == ['hand']
    if hand: del sys.argv[1]
    trials = int(sys.argv[1]) if len(sys.argv) > 1 else 400; files = sys.argv[2:] or sorted(f for f in glob.glob(f'{SRC}/*.cpp') if (hand and not os.path.basename(f).startswith(('auto_', 'stubs'))) or (not hand and os.path.basename(f).startswith('auto_')))
    res = run(build(files, hand), trials); open('build/fuzz_hand.txt' if hand else 'build/fuzz.txt', 'w').write('\n'.join(res) + '\n')
    bad = [l for l in res if ' BAD ' in l]; cv = [re.search(r'blocks (\d+)/(\d+)', l) for l in res]; cv = [(int(m.group(1)), int(m.group(2))) for m in cv if m]
    print(f'{len(res)} functions, {len(bad)} differ; blocks reached {sum(a for a, _ in cv)} of {sum(b for _, b in cv)}; every block reached in {sum(a == b for a, b in cv)} functions')
    print('\n'.join(l[:230] for l in bad[:60]))
