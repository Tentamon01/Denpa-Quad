#!/usr/bin/env python3
"""Batch of machine-generated first drafts as compilable source.

    python tools/autogen.py <game#> <out.cpp> --pick N          the N smallest not yet decompiled functions the title run executes (build/entries_title.txt); with ALLFN=1 of the whole program
    python tools/autogen.py <game#> <out.cpp> <hex addr> ...     those functions

Each function becomes GFUNC(addr, u32, sub_XXXXXX, (u32 r0, u32 r1, u32 r2, u32 r3, float f0)) with the body from tools/draft.py. They are verified against the
original with the shadow harness before they are kept, and cleaned up (names, types, structure) later. Also rewrites decomp/src/game1/auto.h and stubs.inc."""
import sys, re, glob, os, pickle, bisect
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import draft as D

def main():
    game = int(sys.argv[1]); out = sys.argv[2]; args = sys.argv[3:]
    src = f'decomp/src/game{game}'
    auto_have = set()
    for p in glob.glob(f'{src}/auto_*.cpp'):
        if os.path.abspath(p) == os.path.abspath(out): continue
        for m in re.finditer(r'GFUNC\(0x([0-9a-f]+), (?:u32|float), sub_', open(p, encoding='utf-8').read()): auto_have.add(int(m.group(1), 16))
    known = D.load_known(game)
    if args and args[0] == '--pick':
        n = int(args[1]); excl = set()
        sys.argv = ['x']
        exec(open('tools/closure.py', encoding='utf-8').read().split("if __name__")[0], globals())
        ent = {int(l.split()[0], 16) for l in open('build/entries_title.txt')}
        stubs = {int(x, 16) for x in re.findall(r'STUB\(([0-9A-F]+)\)', open(f'{src}/stubs.inc').read())}
        skip = {int(x, 16) for x in os.environ.get('SKIP', '').split(',') if x}
        cand = [f for f in starts if (f in ent or os.environ.get('ALLFN')) and f not in dec and f not in auto_have and f not in stubs and f not in skip and f < 0x2fe000]
        cand.sort(key=lambda f: (info(f)[0], f)); addrs = cand
        want = n
    else:
        addrs = [int(a, 16) for a in args]; want = len(addrs)
    done = []; body = []
    for a in addrs:
        if len(done) >= want: break
        if a in D.unclear_returns(game): print(f'skip {a:06x}: integer or float result unclear'); continue
        try: D.sig_names(*D.inputs(game, a)[:2])
        except ValueError: print(f'skip {a:06x}: too many arguments'); continue
        if D.extra_results(game, a): print(f'skip {a:06x}: a caller reads another result register', *sorted(D.extra_results(game, a))); continue
        try:
            t = D.draft(game, a, f'sub_{a:06X}', full=True)
        except Exception as e:
            print(f'skip {a:06x}: {e}'); continue
        if any(x in t for x in ('unsupported', 'guest_jump', 'svc(', 'does not start', 'WARNING', 'clobbered', 'unsupported')):
            print(f'skip {a:06x}: unsupported construct'); continue
        if set(re.findall(r'goto (L_[0-9a-f]+);', t)) - set(re.findall(r'^\s*(L_[0-9a-f]+):', t, re.M)):
            print(f'skip {a:06x}: jumps outside the function'); continue
        if re.search(r'\bcarry\b', t): print(f'skip {a:06x}: carry'); continue
        if re.search(r'\br1[45]\b', t): print(f'skip {a:06x}: uses lr/pc as data'); continue
        if re.search(r'\bfr -', t): print(f'skip {a:06x}: frame offset below the frame'); continue
        m = re.search(r'^(u32|float) (sub_[0-9A-F]+)\(([^)]*)\) \{', t, re.M)
        t = t.replace(m.group(0), f'GFUNC(0x{a:06x}, {m.group(1)}, {m.group(2)}, ({m.group(3)})) {{')
        t = re.sub(r'^// DRAFT of .*\n', f'// 0x{a:06x}: machine-generated draft\n', t)
        body.append(t); done.append(a)
    if not done: print('nothing generated'); return
    txt = ('// Machine-generated first drafts (tools/draft.py, tools/autogen.py). Every function was verified against the original code with the shadow harness; names, types and\n'
           '// structure get cleaned up later and move to hand-written files.\n#include "stubs.h"\n#include "small.h"\n#include "../ctr/autolib.h"\n#undef GFUNC\n#define GFUNC GFUNC_AUTO\n\n' + '\n'.join(body))
    # callees that are not decompiled get stubs
    all_auto = auto_have | set(done); retf = D.float_returns(game)
    inc = open(f'{src}/stubs.inc', encoding='utf-8').read()
    have_stub = set(re.findall(r'STUBF?\(([0-9A-F]+)\)', inc))
    inc_lines = [l for l in inc.split('\n') if not (re.match(r'STUBF?\(([0-9A-F]+)\)', l) and int(re.match(r'STUBF?\(([0-9A-F]+)\)', l).group(1), 16) in all_auto)]
    refs = set()
    for f in glob.glob(f'{src}/auto_*.cpp'):
        if os.path.abspath(f) != os.path.abspath(out): refs |= set(re.findall(r'\bsubf?_([0-9A-F]{6})\b', open(f, encoding='utf-8').read()))
    refs |= set(re.findall(r'\bsubf?_([0-9A-F]{6})\b', txt))
    new_stubs = sorted(r for r in refs if int(r, 16) not in all_auto and r not in have_stub)
    if new_stubs: inc_lines = [l for l in inc_lines if l != ''] + [f'STUB{"F" if int(r, 16) in retf else ""}({r})' for r in new_stubs] + ['']
    open(f'{src}/stubs.inc', 'w', encoding='utf-8', newline='\n').write('\n'.join(inc_lines))
    open(out, 'w', encoding='utf-8', newline='\n').write(txt)
    hdr = '// Declarations of the machine-generated functions (src/game1/auto_*.cpp). Generated by tools/autogen.py.\n#pragma once\n#include "../ctr/guest.h"\n'
    hdr += ('#ifdef DENPA_ORACLE      // calls go through the guest dispatcher (see GFUNC_AUTO)\n'
            '  inline u32 auto_call(u32 (*)(...), u32);\n'
            '  template <class R, class... A> inline R auto_go(u32 fn, A... a) { if constexpr (std::is_floating_point_v<R>) return guest_callf(fn, a...); else return guest_call(fn, a...); }\n'
            '  #define AUTO_UNPACK(...) __VA_ARGS__\n'
            '  #define AUTO_FN(ret, name, addr, params, names) inline ret name params { return auto_go<ret>(addr, AUTO_UNPACK names); }\n'
            '#else\n  #define AUTO_FN(ret, name, addr, params, names) ret name params;\n#endif\n').replace('  inline u32 auto_call(u32 (*)(...), u32);\n', '')
    for a in sorted(all_auto):
        fl, ns, _ = D.inputs(game, a); ps = ', '.join(f'float {n} = 0.0f' if n[0] == 'f' else f'u32 {n} = 0' for n in D.sig_names(fl, ns))
        rt = 'float' if a in retf else 'u32'; un = ', '.join(D.sig_names(fl, ns))
        hdr += f'AUTO_FN({rt}, sub_{a:06X}, 0x{a:06x}, ({ps}), ({un}))\n'
        if a in retf: hdr += f'#define subf_{a:06X} sub_{a:06X}\n'
    open(f'{src}/auto.h', 'w', encoding='utf-8', newline='\n').write(hdr)
    print('generated', len(done), 'functions:', ' '.join(f'{a:06x}' for a in done)); print('names:', ','.join(f'sub_{a:06X}' for a in done))
main()
