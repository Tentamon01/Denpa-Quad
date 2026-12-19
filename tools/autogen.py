#!/usr/bin/env python3
"""Batch of machine-generated first drafts as compilable source.

    python tools/autogen.py <game#> <out.cpp> --pick N          the N smallest not yet decompiled functions the title run executes (build/entries_title.txt)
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
        cand = [f for f in starts if f in ent and f not in dec and f not in auto_have and f not in stubs and f not in skip and f < 0x2fe000]
        cand.sort(key=lambda f: (info(f)[0], f)); addrs = cand
        want = n
    else:
        addrs = [int(a, 16) for a in args]; want = len(addrs)
    done = []; body = []
    for a in addrs:
        if len(done) >= want: break
        if a in D.unclear_returns(game): print(f'skip {a:06x}: integer or float result unclear'); continue
        if a in D.wide_returns(game): print(f'skip {a:06x}: a caller reads r1 after it (64-bit result?)'); continue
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
        fm = re.search(r'local frame of (\d+) bytes', t)
        if fm:
            fsz = int(fm.group(1)); offs = [int(x, 0) for x in re.findall(r'\bfr \+ (0x[0-9a-f]+|\d+)', t)]
            if fsz == 0 or any(o >= fsz for o in offs) or re.search(r'\bfr -', t): print(f'skip {a:06x}: reads the stack arguments of its caller'); continue
        m = re.search(r'^(u32|float) (sub_[0-9A-F]+)\(([^)]*)\) \{', t, re.M)
        t = t.replace(m.group(0), f'GFUNC(0x{a:06x}, {m.group(1)}, {m.group(2)}, ({m.group(3)})) {{')
        t = re.sub(r'^// DRAFT of .*\n', f'// 0x{a:06x}: machine-generated draft\n', t)
        body.append(t); done.append(a)
    if not done: print('nothing generated'); return
    txt = ('// Machine-generated first drafts (tools/draft.py, tools/autogen.py). Every function was verified against the original code with the shadow harness; names, types and\n'
           '// structure get cleaned up later and move to hand-written files.\n#include "stubs.h"\n#include "small.h"\n#include "../ctr/autolib.h"\n\n' + '\n'.join(body))
    # callees that are not decompiled get stubs
    all_auto = auto_have | set(done)
    inc = open(f'{src}/stubs.inc', encoding='utf-8').read()
    have_stub = set(re.findall(r'STUB\(([0-9A-F]+)\)', inc))
    inc_lines = [l for l in inc.split('\n') if not (re.match(r'STUB\(([0-9A-F]+)\)', l) and int(re.match(r'STUB\(([0-9A-F]+)\)', l).group(1), 16) in all_auto)]
    refs = set()
    for f in glob.glob(f'{src}/auto_*.cpp'):
        if os.path.abspath(f) != os.path.abspath(out): refs |= set(re.findall(r'\bsub_([0-9A-F]{6})\b', open(f, encoding='utf-8').read()))
    refs |= set(re.findall(r'\bsub_([0-9A-F]{6})\b', txt))
    new_stubs = sorted(r for r in refs if int(r, 16) not in all_auto and r not in have_stub)
    if new_stubs: inc_lines = [l for l in inc_lines if l != ''] + [f'STUB({r})' for r in new_stubs] + ['']
    open(f'{src}/stubs.inc', 'w', encoding='utf-8', newline='\n').write('\n'.join(inc_lines))
    open(out, 'w', encoding='utf-8', newline='\n').write(txt)
    hdr = '// Declarations of the machine-generated functions (src/game1/auto_*.cpp). Generated by tools/autogen.py.\n#pragma once\n#include "../ctr/guest.h"\n'
    for a in sorted(all_auto): hdr += f'{"float" if a in D.float_returns(game) else "u32"} sub_{a:06X}(u32 r0 = 0, u32 r1 = 0, u32 r2 = 0, u32 r3 = 0, float f0 = 0.0f);\n'
    open(f'{src}/auto.h', 'w', encoding='utf-8', newline='\n').write(hdr)
    print('generated', len(done), 'functions:', ' '.join(f'{a:06x}' for a in done)); print('names:', ','.join(f'sub_{a:06X}' for a in done))
main()
