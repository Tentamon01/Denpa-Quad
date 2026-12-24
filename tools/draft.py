#!/usr/bin/env python3
"""First-draft C++ for one function of a game's code.bin, to be cleaned up by hand and then shadow-verified.

    python tools/draft.py <game#> <hex addr> [--name Foo] [--goto]

The draft is straight-line C++ built from the ARM disassembly: registers become variables, instructions inside a block are folded into expressions,
flags become conditions, branches become if/else, loops and gotos. It is NOT final decompiled source: argument counts and types are guesses, names are
r0..r12 / t1.., and the structure is whatever the branches give. The cleaned-up result is what goes into decomp/src.
Reads extracted/<game#>/code.bin (never committed) and decomp/src/game1/*.cpp for the names of functions already decompiled."""
import sys, struct, re, glob, collections, os, bisect, functools, pickle
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import limit; limit.apply()
from capstone import *
from capstone.arm import *

BASE = 0x100000
md = Cs(CS_ARCH_ARM, CS_MODE_ARM); md.detail = True

REGN = {ARM_REG_R0: 0, ARM_REG_R1: 1, ARM_REG_R2: 2, ARM_REG_R3: 3, ARM_REG_R4: 4, ARM_REG_R5: 5, ARM_REG_R6: 6, ARM_REG_R7: 7, ARM_REG_R8: 8,
        ARM_REG_R9: 9, ARM_REG_R10: 10, ARM_REG_R11: 11, ARM_REG_R12: 12, ARM_REG_SP: 13, ARM_REG_LR: 14, ARM_REG_PC: 15}
SREG = {getattr(__import__('capstone.arm', fromlist=['x']), f'ARM_REG_S{i}'): i for i in range(32)}
DREG = {getattr(__import__('capstone.arm', fromlist=['x']), f'ARM_REG_D{i}'): i for i in range(16)}

# ------------------------------------------------------------------ expressions
class E:
    """expression; render() gives C++ text. kinds: c (int const), f (float const), r (entry register), s (entry float register), t (temp name), op (operator)"""
    __slots__ = ('k', 'a', 'args', 'ty', 'n')
    def __init__(s, k, a, args=(), ty='u'):
        s.k, s.a, s.args, s.ty = k, a, tuple(args), ty
        s.n = (1 + len(a) // 12 if k == 'raw' and isinstance(a, str) else 1) + sum(x.n for x in s.args)       # size of the text
    def entry_regs(s, out):
        if s.k in ('r', 's'): out.add((s.k, s.a))
        if s.k == 'raw': out.update(('r' if k == 'r' else 's', int(n)) for k, n in re.findall(r'\b([rf])(\d+)\b', s.a))      # text made from registers
        for x in s.args: x.entry_regs(out)
        return out
    def render(s, top=True):
        k = s.k
        if k == 'c':
            v = s.a & 0xffffffff
            return f'{v}' if v < 10 else f'0x{v:x}'
        if k == 'f': return repr(float(s.a)) + 'f'
        if k in ('r', 's'): return ('r%d' if k == 'r' else 'f%d') % s.a
        if k == 't': return s.a
        if k == 'raw': return s.a
        if k == 'op':
            op = s.a; x = [y.render(False) for y in s.args]
            if op == '/' and x[1] == '0.0f': x[1] = 'u2f(0)'              # (a constant division by zero does not compile)
            if op in ('+', '-', '*', '&', '|', '^', '<<', '>>', '/', '%', '==', '!=', '<', '>', '<=', '>=', '&&', '||'):
                t = f'{x[0]} {op} {x[1]}'; return t if top else f'({t})'
            if op == 'sar': return f'(u32)((s32){x[0]} >> {x[1]})'
            if op in ('lslr', 'lsrr', 'asrr'): return f'{op}({x[0]}, {x[1]})'
            if op == 'not': return f'~{x[0]}'
            if op in ('neg', 'fneg') and x[0][0] == '-': return f'-({x[0]})'
            if op == 'neg': return f'-{x[0]}'
            if op == '!': return f'!{x[0]}'
            if op == 'ror': return f'ror32({x[0]}, {x[1]})'
            if op == 'sx8': return f'(u32)(s32)(s8){x[0]}'
            if op == 'sx16': return f'(u32)(s32)(s16){x[0]}'
            if op == 'u8': return f'(u8){x[0]}'
            if op == 'u16': return f'(u16){x[0]}'
            if op == 'slt': return f'((s32){x[0]} < (s32){x[1]})' if not top else f'(s32){x[0]} < (s32){x[1]}'
            if op == 'sle': return f'((s32){x[0]} <= (s32){x[1]})' if not top else f'(s32){x[0]} <= (s32){x[1]}'
            if op == 'sgt': return f'((s32){x[0]} > (s32){x[1]})' if not top else f'(s32){x[0]} > (s32){x[1]}'
            if op == 'sge': return f'((s32){x[0]} >= (s32){x[1]})' if not top else f'(s32){x[0]} >= (s32){x[1]}'
            if op == 'sneg': return f'((s32){x[0]} < 0)'
            if op == 'sdiv': return f'(u32)((s32){x[0]} / (s32){x[1]})'
            if op == 'sel':
                c = s.args[0]; c = c.args[0] if c.k == 'op' and c.a == '!' else c
                if c.k == 'op' and c.ty == 'fc' and {y.render() for y in c.args} == {y.render() for y in s.args[1:]}: return f'fselect({x[0]}, {x[1]}, {x[2]})'      # a minimum or maximum
                return f'({x[0]} ? {x[1]} : {x[2]})'
            if op == 'f2u': return f'f2u({x[0]})'
            if op == 'u2f': return f'u2f({x[0]})'
            if op == 'cvt_f_s': return f'(float)(s32){x[0]}'
            if op == 'cvt_f_u': return f'(float){x[0]}'
            if op == 'cvt_s_f': return f'ftos({x[0]})'
            if op == 'cvt_u_f': return f'ftou({x[0]})'
            if op == 'fsqrt': return f'sqrtf({x[0]})'
            if op == 'fabs': return f'fabsf({x[0]})'
            if op == 'fneg': return f'-{x[0]}'
            if op == 'fma': return f'{x[0]} + {x[1]} * {x[2]}' if top else f'({x[0]} + {x[1]} * {x[2]})'
            if op == 'fms': return f'{x[0]} - {x[1]} * {x[2]}' if top else f'({x[0]} - {x[1]} * {x[2]})'
            if op == 'fnma': return f'-{x[0]} - {x[1]} * {x[2]}' if top else f'(-{x[0]} - {x[1]} * {x[2]})'
            if op == 'fnms': return f'{x[1]} * {x[2]} - {x[0]}' if top else f'({x[1]} * {x[2]} - {x[0]})'
            if op == 'fcast': return f'{x[0]}'
            if op in ('lo32', 'hi32', 'mkd', 'dcmp', 'dtos', 'dtou'): return f'{op}({", ".join(y.render() for y in s.args)})'      # double precision, see St.rfd
            if op == 'dabs': return f'fabs({s.args[0].render()})'
            if op == 'dsqrt': return f'sqrt({s.args[0].render()})'
            if op == 'd_f': return f'(double){"(float)" if s.args[0].k == "op" else ""}{x[0]}'      # (without the inner cast the compiler may work out the operand in double precision)
            if op == 'f_d': return f'(float){x[0]}'
            if op == 'd_s': return f'(double)(s32){x[0]}'
            if op == 'd_u': return f'(double){x[0]}'
            if op == 'umulh': return f'(u32)(((u64){x[0]} * {x[1]}) >> 32)'
            if op == 'smulh': return f'(u32)(((s64)(s32){x[0]} * (s32){x[1]}) >> 32)'
            if op == 'clz': return f'clz32({x[0]})'
            raise Exception('render op ' + op)
        raise Exception('render ' + k)

def C(v): return E('c', v & 0xffffffff)
def F(v): return E('f', v, ty='f')
def O(op, *a, ty='u'): return E('op', op, a, ty)
def T(name, ty='u'): return E('t', name, (), ty)

def C_fr(off): return simp('+', T('fr'), C(off))

def simp(op, a, b):
    """small constant folding so the output reads well"""
    if a.k == 'c' and b.k == 'c':
        x, y = a.a, b.a
        r = {'+': x + y, '-': x - y, '*': x * y, '&': x & y, '|': x | y, '^': x ^ y, '<<': x << (y & 31) if y < 32 else 0, '>>': x >> y if y < 32 else 0}.get(op)
        if r is not None: return C(r)
    if op == '+' and b.k == 'c' and b.a == 0: return a
    if op == '+' and a.k == 'c' and a.a == 0: return b
    if op == '-' and b.k == 'c' and b.a == 0: return a
    if op in ('+', '-') and a.k == 'op' and a.a in ('+', '-') and a.args[1].k == 'c' and b.k == 'c':       # (x + c1) + c2
        c1 = a.args[1].a if a.a == '+' else -a.args[1].a; c2 = b.a if op == '+' else -b.a; t = (c1 + c2) & 0xffffffff
        return a.args[0] if t == 0 else (O('+', a.args[0], C(t)) if t < 0x80000000 else O('-', a.args[0], C(-t)))
    if op == '+' and b.k == 'c' and (b.a & 0x80000000):
        return O('-', a, C(-b.a))
    if op in ('|', '+') and b.k == 'c' and b.a == 0: return a
    if op == '&' and b.k == 'c' and b.a == 0xffffffff: return a
    return O(op, a, b)

# ------------------------------------------------------------------ guest knowledge
_known = {}
def load_known(game):
    if game not in _known: _known[game] = _load_known(game)
    return _known[game]
def _load_known(game):
    """function names already decompiled by hand: addr -> (name, nparams, retty, params)"""
    known = {}
    for p in glob.glob(f'decomp/src/game{game}/*.cpp'):
        txt = open(p, encoding='utf-8').read()
        for m in re.finditer(r'GFUNC(?:_R5)?\(0x([0-9a-fA-F]+),\s*([^,]+),\s*(\w+),\s*\(([^)]*)\)\)', txt):
            params = [x.strip() for x in re.sub(r'/\*.*?\*/', '', m.group(4)).split(',') if x.strip()]
            known[int(m.group(1), 16)] = (m.group(3), params, m.group(2).strip())
    return known

class Func:
    pass

def read_code(game):
    c = bytearray(open(f'extracted/{game}/code.bin', 'rb').read())
    # `add lr, pc, #N` ... `mov pc, rX`, returning to the next instruction: the C library's way to call through a register. Read as `blx rX`.
    for o in range(40, len(c) - 3, 4):
        if c[o + 1] == 0xf0 and c[o + 2] == 0xa0 and c[o + 3] == 0xe1 and c[o] < 14:
            for k in range(4, 44, 4):
                y = struct.unpack_from('<I', c, o - k)[0]; n = y & 255 if y & 0xffffff00 == 0xe28fe000 else 0 if y == 0xe1a0e00f else None
                if n is not None:
                    if n == k - 4: struct.pack_into('<I', c, o - k, 0xe1a00000); struct.pack_into('<I', c, o, 0xe12fff30 | c[o])
                    break
    return bytes(c)

def word(code, a): return struct.unpack_from('<I', code, a - BASE)[0]

def _conditional(m):
    b = m.split('.')[0]; return b[-2:] in ('eq', 'ne', 'hs', 'lo', 'mi', 'pl', 'vs', 'vc', 'hi', 'ls', 'ge', 'lt', 'gt', 'le') and b not in ('teq', 'movs', 'muls', 'mls', 'smlals', 'umlals', 'vmls', 'vnmls', 'bics', 'vcvt', 'svc', 'lsls')
def _reg_list(t):
    """registers named in an operand text, ranges and d registers spelled out"""
    out = []
    for x, y in re.findall(r'\b([rsd]\d+|sb|sl|fp|ip|sp|lr|pc)\b(?:\s*-\s*([rsd]\d+))?', t):
        rs = [x] if not y else [f'{x[0]}{k}' for k in range(int(x[1:]), int(y[1:]) + 1)]
        for r in rs: out += [f's{2 * int(r[1:])}', f's{2 * int(r[1:]) + 1}'] if r[0] == 'd' and r[1:].isdigit() else [r]
    return out
@functools.lru_cache(200000)
def _operand_regs(m, o):
    """(registers read, registers written) of one instruction, from its text"""
    if m.startswith(('pop', 'vpop')): return set(), set(_reg_list(o)) - ({'r3'} if padding_push(m, o) else set())
    if padding_push(m, o): return set(_reg_list(o)) - {'r3'}, set()
    if m.startswith(('push', 'vpush', 'str', 'stm', 'pld', 'vstr', 'vstm', 'cmp', 'cmn', 'tst', 'teq', 'vcmp')): return set(_reg_list(o)), set()
    if m.startswith(('ldm', 'vldm')): b, l = o.split('{', 1); return set(_reg_list(b)), set(_reg_list(l))
    p = o.split(','); n = 2 if m.startswith(('ldrd', 'umull', 'smull', 'umlal', 'smlal')) and not m.startswith(('smlalbb', 'smullbb')) else 1
    if m.startswith('vmov') and len(p) == 3 and p[0].strip()[0] == 'r' : n = 2
    w = set(_reg_list(','.join(p[:n]))); r = set(_reg_list(','.join(p[n:])))
    if m.startswith(('umlal', 'smlal', 'vmla', 'vmls', 'vnml', 'bfi', 'bfc', 'movt')): r |= w
    return r, w
def padding_push(m, o):
    """`push {r3, r4, ..., lr}`: r3 is only there to keep the stack aligned (varargs functions push r2 too)"""
    return m in ('push', 'pop') and re.search(r'\br3\b', o) and not re.search(r'\br2\b', o)
def _is_call(m): return m == 'bl' or (len(m) == 4 and m.startswith('bl'))
_retf = {}; _void = {}; _scan = {}; _writes = {}; _extra = {}; _readers = {}; _void0 = {}
_outs = {}
def outputs(game, f):
    """registers (r0 r1 s0..s3) the function leaves a value in that it never reads itself: a compiler writes nothing for no reason, so these are its results"""
    if game not in _outs:
        import pickle
        path = f'build/g{game}outputs.pkl'
        _outs[game] = pickle.load(open(path, 'rb')) if os.path.exists(path) else _all_outputs(game)
        if not os.path.exists(path): pickle.dump(_outs[game], open(path, 'wb'))
    return _outs[game].get(f, frozenset())
_OPPOSITE = {a: b for x, y in ((ARM_CC_EQ, ARM_CC_NE), (ARM_CC_HS, ARM_CC_LO), (ARM_CC_MI, ARM_CC_PL), (ARM_CC_VS, ARM_CC_VC), (ARM_CC_HI, ARM_CC_LS), (ARM_CC_GE, ARM_CC_LT), (ARM_CC_GT, ARM_CC_LE)) for a, b in ((x, y), (y, x))}
def _all_outputs(game):
    code = read_code(game); probe = Func.__new__(Func); probe.game = game; starts = sorted(set(probe.starts()) | pointer_targets(game)); res = {}
    words = struct.unpack(f'<{len(code) // 4}I', code[:len(code) // 4 * 4]); todo = sorted(set(starts) | {w for w in words if BASE <= w < BASE + len(code) and not w & 3})
    REGS = ('r0', 'r1', 's0', 's1', 's2', 's3')
    seen_t = set(todo)
    for t in todo:         # (grows: functions only reached by a jump from another one)
        if not (BASE <= t < BASE + len(code) - 4): continue
        try: insns, _ = discover(code, t, starts)
        except Exception: continue
        if not insns: continue
        rows = {}; cond = {}
        for a, i in insns.items():
            m, o = i.mnemonic, i.op_str; c = i.cc != ARM_CC_AL; tgt = branch_target(i); kind = ''; suc = [a + 4]
            cond[a] = (i.cc if c else None, i.update_flags or m.startswith(('cmp', 'cmn', 'tst', 'teq', 'vmrs')) or i.id in (ARM_INS_BL, ARM_INS_BLX), tgt if tgt in insns else None)
            if i.id in (ARM_INS_BL, ARM_INS_BLX): kind = 'call'
            elif tgt is not None:
                if tgt in insns: suc = [tgt] + ([a + 4] if c else [])
                else: kind = 'call'; suc = [a + 4] if c else []
                if tgt not in insns and tgt not in seen_t: seen_t.add(tgt); todo.append(tgt)
            elif is_return(i): kind = 'ret'; suc = [a + 4] if c else []
            elif i.id == ARM_INS_BX or jump_table(code, i) is not None: kind = 'call'; suc = [a + 4] if c else []        # (a computed jump: assume it reads everything)
            R, W = (set(), set()) if kind else _operand_regs(m, o)
            multi = m.startswith(('umull', 'smull', 'ldm', 'ldrd', 'pop', 'vldm', 'vpop'))
            rows[a] = (R, W, kind, suc, c, multi)
        out = set()
        for a, (R, W, kind, suc, c, multi) in rows.items():
            if kind or multi: continue
            for reg in W & set(REGS):
                st = [(x, cond[a][0]) for x in suc]; seen = set(); ret = read = False        # (address, the condition known to hold there: a conditional write is followed only along the paths on which it happens)
                while st and not read:
                    x, k = st.pop()
                    if (x, k) in seen or x not in rows: continue
                    seen.add((x, k)); r = rows[x]; xc, setsf, xt = cond[x]
                    if k is not None and xc is not None and xc in (k, _OPPOSITE[k]):
                        if xc != k: st.append((x + 4, k)); continue              # not carried out
                        if xt is not None: st.append((xt, k)); continue          # always taken
                        if r[2] == 'ret': ret = True; continue
                    if r[2] == 'call' or reg in r[0]: read = True; break
                    if r[2] == 'ret': ret = True
                    if reg in r[1] and (not r[4] or xc == k): continue
                    st += [(y, None if setsf else k) for y in r[3]]
                if ret and not read: out.add(reg)
        if out: res[t] = frozenset(out)
    return res
_clob = {}
def clobbers(game, f):
    """registers r0-r3 r12 r14 s0-s15 that calling f can change (its own writes and those of everything it calls): the compiler keeps values in the others across the call"""
    if game not in _clob:
        path = f'build/g{game}clob.pkl'
        if os.path.exists(path): _clob[game] = pickle.load(open(path, 'rb'))
        else: _clob[game] = _all_clobbers(game); pickle.dump(_clob[game], open(path, 'wb'))
    return _clob[game].get(f, ALLCLOB)
ALLCLOB = frozenset([f'r{n}' for n in (0, 1, 2, 3, 12, 14)] + [f's{n}' for n in range(16)])
def _all_clobbers(game):
    code = read_code(game); probe = Func.__new__(Func); probe.game = game; starts = sorted(set(probe.starts()) | pointer_targets(game)); todo = list(starts); own = {}; calls = {}
    while todo:
        t = todo.pop()
        if t in own or not (BASE <= t < BASE + len(code) - 4): continue
        try: insns, _ = discover(code, t, starts)
        except Exception: own[t] = ALLCLOB; calls[t] = set(); continue
        w = {'r14'}; cs = set()
        for a, i in insns.items():
            tgt = branch_target(i)
            if i.id == ARM_INS_BL or i.id == ARM_INS_BLX and i.operands[0].type == ARM_OP_IMM: cs.add(i.operands[0].imm); continue
            if tgt is not None:
                if tgt not in insns: cs.add(tgt)
                continue
            if is_return(i): continue
            if i.id in (ARM_INS_BLX, ARM_INS_BX, ARM_INS_SVC) or jump_table(code, i) is None and i.operands and i.operands[0].type == ARM_OP_REG and i.operands[0].reg == ARM_REG_PC: w |= ALLCLOB; continue
            m, o = i.mnemonic, i.op_str; R, W = _operand_regs(m, o); w |= W
            if (i.writeback or i.post_index): w |= {re.sub(r'\W.*', '', x) for x in re.findall(r'\[(\w+)', o)} | ({o.split('!')[0].strip()} if m.startswith(('ldm', 'stm', 'vldm', 'vstm')) else set())
        own[t] = frozenset(_NAMES.get(x, x) for x in w) & ALLCLOB; calls[t] = cs; todo += [c for c in cs if c not in own]
    ch = True
    while ch:
        ch = False
        for t, cs in calls.items():
            n = own[t].union(*[own.get(c, ALLCLOB) for c in cs]) if cs else own[t]
            if n != own[t]: own[t] = n; ch = True
    return own
def floats_at(fn, at):
    """s0-s7 that hold a value of this function (or one of its own arguments) at the call through a pointer at `at`: on every path that leads there (an argument is defined on all of them)"""
    if not hasattr(fn, '_fl_pred'):
        fn._fl_pred = collections.defaultdict(set); fn._fl_w = {}; fn._fl_in = set(inputs(fn.game, fn.start)[0]); code = read_code(fn.game)
        for a, i in fn.insns.items():
            t = branch_target(i); m = i.mnemonic; tab = jump_table(code, i) is not None
            if t is not None and t in fn.insns: fn._fl_pred[t].add(a)
            if tab:
                for x in fn.jt[a][1] if a in getattr(fn, 'jt', {}) else (): fn._fl_pred[x].add(a)
            call = _is_call(m) or m.startswith('blx')
            if not (i.cc == ARM_CC_AL and ((t is not None and not call) or tab or is_return(i) or i.id == ARM_INS_BX)): fn._fl_pred[a + 4].add(a)
            fn._fl_w[a] = _operand_regs(m, i.op_str)[1] if not call else None
            to = i.operands[0].imm if call and i.operands[0].type == ARM_OP_IMM else None
            if to is not None: fn._fl_w[a] = ('call', {x for x in extra_results(fn.game, to) if x[0] == 's'} | ({'s0'} if to in float_returns(fn.game) else set()))      # its results are values, the rest is gone
    out = set()
    for n in range(8):
        reg = f's{n}'; seen = set(); todo = list(fn._fl_pred[at]) or [None]; hit = miss = False
        if at == fn.start: todo = [None]
        while todo:
            a = todo.pop()
            if a in seen: continue
            seen.add(a)
            if a is None:
                if n in fn._fl_in: hit = True
                else: miss = True
                continue
            w = fn._fl_w.get(a)
            if w is None: miss = True; continue
            if w.__class__ is tuple:
                if reg in w[1] and fn.start not in Func.no_results: hit = True
                else: miss = True
                continue
            if reg in w: hit = True; continue
            if a == fn.start: todo.append(None)
            todo += fn._fl_pred[a]
        if hit and not miss: out.add(n)
    return out
_NAMES = {'ip': 'r12', 'lr': 'r14'}
XREGS = ('r0', 'r1', 's0', 's1', 's2', 's3')
_xcache = {}
def extra_results(game, f):
    if (game, f) not in _xcache: _xcache[game, f] = frozenset(_extra_results(game, f))
    return _xcache[game, f]
def stored_addresses(game):
    """functions whose address is stored somewhere (called through a pointer)"""
    if game not in _stored: code = read_code(game); _stored[game] = frozenset(struct.unpack(f'<{len(code) // 4}I', code[:len(code) // 4 * 4]))
    return _stored[game]
_stored = {}
def _extra_results(game, f):
    """registers besides the declared result that a caller reads after calling f (a second float, the upper half of a 64-bit value, ...)"""
    _result_regs(game); o = outputs(game, f) - {'r0'}
    if f in float_returns(game): o = outputs(game, f) - {'s0'} - ({'r0'} if f in _void0[game] else set())
    return _extra[game].get(f, set()) | o | TWO_RESULTS.get((game, f), set())
TWO_RESULTS = {(1, 0x1fdf88): {'r1'}, (1, 0x11a3a0): {'r1'}, (1, 0x11a3ac): {'r1'}, (1, 0x205e34): {'r1'}, **{(1, a): {'s0'} for a in (0x1bba5c, 0x1f8c30, 0x26e980, 0x269554, 0x269f70)}}      # division: remainder; 64-bit numbers; result kind unknown to the callers
def results_read_at(game, f, lr, is_float):
    """the same for one real return address (found by the shadow run: also covers virtual calls)"""
    _result_regs(game); bad = set()
    for reg in ('s0', 's1', 's2', 's3', 'r1'):
        if reg not in _writes[game][f] or (reg == 's0' and is_float): continue
        r = _scan[game](lr, reg)
        if r == 'read' or (r and r & _readers[game][reg]): bad.add(reg)
    if is_float and _scan[game](lr, 'r0') == 'read': bad.add('r0')
    return bad
def void_functions(game):
    """functions whose result no caller reads (and whose address is stored nowhere)"""
    _result_regs(game); return _void[game]
def float_returns(game):
    """functions whose s0 is read by a caller after the call"""
    return _result_regs(game)[0]
def wide_returns(game):
    """functions whose r1 is read by a caller after the call (64-bit results)"""
    return _result_regs(game)[1]
def _result_regs(game):
    if game in _retf: return _retf[game]
    import pickle, bisect
    ins = pickle.load(open(f'build/g{game}ins.pkl', 'rb')); at = {a: (m, o) for a, m, o in ins}
    starts = sorted({int(o[1:], 16) for a, m, o in ins if _is_call(m) and o.startswith('#')}); ss = set(starts)
    owner = lambda a: starts[bisect.bisect_right(starts, a) - 1]
    def toks(t): return re.findall(r'[a-z]+\d*', t)
    def scan(a0, reg):
        """'read' / None / set of functions whose own callers decide"""
        dep = set(); todo = [(a0, 0)]; seen = set()
        while todo:
            a, d = todo.pop()
            while d < 40 and a in at and a not in seen:
                seen.add(a); m, o = at[a]; d += 1
                if m.startswith('b') and not m.startswith(('bic', 'bfi', 'bfc', 'bkpt')):
                    if _is_call(m) or m.startswith('blx'): break
                    if m.startswith('bx'):
                        dep.add(owner(a0 - 4))
                        if m == 'bx': break
                        a += 4; continue
                    if not o.startswith('#'): break
                    t = int(o[1:], 16)
                    if t in ss and m == 'b': break
                    if m == 'b': a = t; continue
                    todo.append((t, d)); a += 4; continue
                if m.startswith(('pop', 'ldm')) and 'pc' in o:
                    dep.add(owner(a0 - 4))
                    if m in ('pop', 'ldm'): break
                    a += 4; continue
                R, W = _operand_regs(m, o)
                if reg in R: return 'read'
                if reg in W: break               # (also a conditional write: they come in pairs, moveq + movne)
                a += 4
        return dep
    _scan[game] = scan; out = []
    reading = {}
    for reg in ('s0', 'r1', 'r0', 's1', 's2', 's3'):
        votes = collections.defaultdict(lambda: [0, 0]); deps = collections.defaultdict(set)      # per function: call sites that read the register / that do not; callers that just return it
        for a, m, o in ins:
            if not o.startswith('#'): continue
            if _is_call(m):
                f = int(o[1:], 16); r = scan(a + 4, reg)
                if r == 'read': votes[f][0] += 1
                elif r: deps[f] |= r
                else: votes[f][1] += 1
            elif m == 'b' and int(o[1:], 16) in ss and owner(a) != int(o[1:], 16): deps[int(o[1:], 16)].add(owner(a))
        read = {f for f, (y, n) in votes.items() if y and y >= n}                                # (a stray read after a call that does not return has no majority)
        changed = True
        while changed:                                                                           # no site decides: the callers that pass the value on do
            changed = False
            for f, qs in deps.items():
                if f not in read and f not in votes and any(q in read for q in qs): read.add(f); changed = True
        out.append(read); reading[reg] = ({f for f, (y, n) in votes.items() if y}, {f for f in votes}, deps)
    # a float result needs code that produces s0 (or a float-returning callee), and no caller that takes the result from r0
    sets0 = set(); calls = collections.defaultdict(set)
    for a, m, o in ins:
        if m.startswith('v') and not m.startswith(('vstr', 'vstm', 'vpush', 'vcmp', 'vmrs')) and re.match(r'\{?s0\b|\{?d0\b|[a-z]\w*!?, \{s0\b', o): sets0.add(owner(a))
        elif o.startswith('#') and (_is_call(m) or m == 'b') and int(o[1:], 16) in ss: calls[owner(a)].add(int(o[1:], 16))
    s0read, r1read, r0read = out[:3]; good = {f for f in s0read if f in sets0}; changed = True
    while changed:
        changed = False
        for f in s0read:
            if f not in good and calls[f] & good: good.add(f); changed = True
    for f in ss:
        if 's0' in outputs(game, f) and 'r0' not in outputs(game, f) and f not in r0read: good.add(f)
    # a float result that comes from a function which is only ever jumped to, not called: both return it
    tails = [(owner(a), int(o[1:], 16)) for a, m, o in ins if m == 'b' and o.startswith('#') and int(o[1:], 16) not in ss]; changed = True
    while changed:
        changed = False
        for f, t in tails:
            if f in s0read and f not in good and 's0' in outputs(game, t) and 'r0' not in outputs(game, t): good |= {f, t}; changed = True
        for f in s0read:
            if f not in good and calls[f] & good: good.add(f); changed = True
    _void0[game] = {f for f in ss if f not in r0read}
    # no caller reads r0: a void function. Only decided when every use is a direct call (the address is not stored in a table)
    some, called, dp = reading['r0']; code = read_code(game); stored = set(struct.unpack(f'<{len(code) // 4}I', code[:len(code) // 4 * 4]))
    nv = set(some) | {f for f in ss if f in stored or f not in called}; changed = True
    while changed:
        changed = False
        for f, qs in dp.items():
            if f not in nv and any(q in nv for q in qs): nv.add(f); changed = True
    _void[game] = ss - nv
    # results besides the declared one: registers some caller reads after the call although the function (or something it calls) changes them
    wr = collections.defaultdict(set); cl = collections.defaultdict(set); REGS = ('s0', 's1', 's2', 's3', 'r1')
    for a, m, o in ins:
        w = owner(a) if a >= starts[0] else None
        if w is None: continue
        if o.startswith('#') and (_is_call(m) or m == 'b') and int(o[1:], 16) in ss: cl[w].add(int(o[1:], 16)); continue
        if m.startswith('blx') or (m.startswith('bx') and o != 'lr'): wr[w] |= set(REGS); continue
        if m.startswith('b') and not m.startswith(('bic', 'bf')): continue
        wr[w] |= _operand_regs(m, o)[1] & set(REGS)
    own = {f: set(v) for f, v in wr.items()}; changed = True
    while changed:
        changed = False
        for f, gs in cl.items():
            n = set().union(*[wr[g] for g in gs if g in wr]) if gs else set()
            if not n <= wr[f]: wr[f] |= n; changed = True
    own = {f: set(v) for f, v in own.items()}; _writes[game] = wr; extra = collections.defaultdict(set)
    for reg in REGS:
        some, _, dp = reading[reg]; rd = set(some); changed = True
        while changed:
            changed = False
            for f, qs in dp.items():
                if f not in rd and qs & rd: rd.add(f); changed = True
        for f in rd:
            if reg in (wr[f] if f in some else own.get(f, ())) and not (reg == 's0' and f in good - r0read): extra[f].add(reg)
    _extra[game] = extra; _readers[game] = {reg: set(reading[reg][0]) for reg in REGS}
    _retf[game] = (good - r0read, r1read, (s0read - good) | (good & r0read)); return _retf[game]
def unclear_returns(game):
    """functions where the callers do not settle whether the result is in r0 or s0"""
    return {a for a in _result_regs(game)[2] if (game, a) not in TWO_RESULTS}

# The signature of every machine-generated function and stub is a prefix of one fixed order, so a call written against a stub still fits when the function is generated:
#   r0 r1 r2 r3  f0 f1 a4 a5  f2 f3 a6 a7  f4 f5 a8 a9  f6 f7 a10 a11
SIG_ORDER = ['r0', 'r1', 'r2', 'r3', 'f0', 'f1', 'a4', 'a5', 'f2', 'f3', 'a6', 'a7', 'f4', 'f5', 'a8', 'a9', 'f6', 'f7', 'a10', 'a11', 'a12']
def sig_names(floats, nstack, least=5):
    """the parameters needed for the float registers in `floats` and `nstack` stack arguments"""
    want = {f'f{n}' for n in floats} | {f'a{4 + k}' for k in range(nstack)}
    if want - set(SIG_ORDER): raise ValueError('too many arguments')
    return SIG_ORDER[:max([least] + [SIG_ORDER.index(w) + 1 for w in want])]

def pointer_targets(game):
    """functions that are only reached through a pointer (tables, constructors), hexadecimal addresses in build/g<game>pointers.txt"""
    path = f'build/g{game}pointers.txt'
    return {int(x, 16) for x in open(path).read().split()} if os.path.exists(path) else set()

_inputs = {}
def inputs(game, t):
    """(float registers s0..s15 the function at t reads before writing them, number of stack arguments, True if the address of a stack argument is taken)"""
    if game not in _inputs: _inputs[game] = _all_inputs(game)
    return _inputs[game].get(t, (frozenset(), 0, False, frozenset(range(4))))[:3]
def int_inputs(game, t):
    """which of r0..r3 the function at t reads before writing them"""
    inputs(game, t); return _inputs[game].get(t, (0, 0, 0, frozenset(range(4))))[3]

SVC_READS = {0x09: (), 0x28: (), 0x14: (100,), 0x18: (100,), 0x19: (100,), 0x1C: (100,), 0x1D: (100,), 0x23: (100,), 0x2D: (100, 101), 0x32: (100,), 0x35: (101,), 0x37: (101,)}
def _all_inputs(game):
    import pickle
    path = f'build/g{game}inputs.pkl'
    if os.path.exists(path): return pickle.load(open(path, 'rb'))
    code = read_code(game); probe = Func.__new__(Func); probe.game = game; starts = sorted(set(probe.starts()) | pointer_targets(game)); todo = list(starts); info = {}; seen = set(todo)
    retf = float_returns(game)
    NUM = {**{f's{n}': n for n in range(16)}, **{f'r{n}': 100 + n for n in range(4)}}                      # s0..s15 = 0..15, r0..r3 = 100..103
    def sregs(i):
        if i.id == ARM_INS_SVC: return set(SVC_READS.get(i.operands[0].imm, (100, 101, 102, 103))), set()         # a system call takes its arguments from the registers
        if i.id in (ARM_INS_B, ARM_INS_BL, ARM_INS_BX, ARM_INS_BLX) or is_return(i): return {NUM[x] for x in _reg_list(i.op_str) if x in NUM} if i.id in (ARM_INS_BX, ARM_INS_BLX) else set(), set()
        R, W = _operand_regs(i.mnemonic, i.op_str); return {NUM[x] for x in R if x in NUM}, {NUM[x] for x in W if x in NUM}
    while todo:
        t = todo.pop(); fn = Func.__new__(Func); fn.game = game; fn.start = t; fn.code = code
        if not (BASE <= t < BASE + len(code) - 4) or t & 3: continue
        try: fn.insns, fn.end = discover(code, t, starts); fn.scan_sp()
        except Exception: continue
        rows = {}; nst = 0; esc = False
        for a, i in fn.insns.items():
            rd, wr = sregs(i); d = fn.spd.get(a); tgt = branch_target(i); call = None; suc = [a + 4]; c = i.cc != ARM_CC_AL
            if i.id in (ARM_INS_BL, ARM_INS_BLX):
                call = i.operands[0].imm if i.operands[0].type == ARM_OP_IMM else -1
            elif tgt is not None:
                if tgt in fn.insns: suc = [tgt] + ([a + 4] if c else [])
                else: call = tgt; suc = [a + 4] if c else []
            elif is_return(i):
                rd = {0} if t in retf else {100}
                suc = [a + 4] if c else []
            elif i.id == ARM_INS_BX: call = -1; suc = [a + 4] if c else []
            else:
                jt = jump_table(code, i)
                if jt is not None:
                    n = (table_size(fn.insns, a) or 8) - 1
                    suc = [word(code, a + 8 + 4 * k) for k in range(n + 1)] + [a + 4]
            if call is not None and call > 0 and tgt is not None and call not in seen: seen.add(call); todo.append(call)
            rows[a] = (frozenset(rd), frozenset(wr) if not c else frozenset(), call, tgt is not None and call is not None and not d, suc, c)
            if d is None: continue
            for o in i.operands:
                if o.type == ARM_OP_MEM and o.mem.base == ARM_REG_SP and not o.mem.index and i.id != ARM_INS_PUSH:
                    off = d + o.mem.disp
                    if off >= 0 and not i.writeback and not i.post_index:
                        dbl = i.id in (ARM_INS_LDRD, ARM_INS_STRD) or (i.operands[0].type == ARM_OP_REG and i.operands[0].reg in DREG); nst = max(nst, off // 4 + (2 if dbl else 1))
            if i.id in (ARM_INS_LDM, ARM_INS_LDMIB) and i.operands[0].reg == ARM_REG_SP and not i.writeback: nst = max(nst, d // 4 + len(i.operands) - 1 + (i.id == ARM_INS_LDMIB))
            if i.id in (ARM_INS_ADD, ARM_INS_MOV, ARM_INS_SUB) and len(i.operands) > 1 and i.operands[1].type == ARM_OP_REG and i.operands[1].reg == ARM_REG_SP and i.operands[0].reg != ARM_REG_SP:
                k = i.operands[2].imm if len(i.operands) > 2 and i.operands[2].type == ARM_OP_IMM else 0
                if d + (k if i.id != ARM_INS_SUB else -k) >= 0: esc = True
        info[t] = [rows, nst, esc]
    # a structure (or a variable argument list) on the stack, reached through its address: its size is not known, all eight words the calls can pass are taken
    clobn = functools.lru_cache(None)(lambda t: frozenset(int(x[1:]) + (100 if x[0] == 'r' else 0) for x in clobbers(game, t)))
    live = {t: frozenset() for t in info}; nstk = {t: max(9 if t == 0x1d7114 else 8, v[1]) if v[2] else v[1] for t, v in info.items()}; users = collections.defaultdict(set)
    for t, (rows, _, _) in info.items():
        for r in rows.values():
            if r[2] in info: users[r[2]].add(t)
    # A call through a pointer may read floats that this function was given and never touched. Which ones: s0-s3 for a function that ends in such a jump, s0 and s1 for one that is itself
    # reached through a pointer, and otherwise those that some caller sets up right before calling it (or was given itself)
    stored = set(struct.unpack(f'<{len(code) // 4}I', code[:len(code) // 4 * 4])); forward = {}; callees = collections.defaultdict(set); F4 = frozenset(range(4))
    for t, (rows, _, _) in info.items():
        forward.setdefault(t, set()); forward[t] |= {0, 1} if t in stored else {0}
        if any(r[2] == -1 and not r[3] and r[4] != [a + 4] for a, r in rows.items()): forward[t] |= {0, 1, 2, 3}
        kept = {t: F4}; ws = [t]                                                                   # which of s0-s3 can still hold what the function was given, before each instruction
        while ws:
            a = ws.pop(); r = rows.get(a)
            if r is None: continue
            o = kept[a] - r[1] if r[2] is None else kept[a] if r[5] else kept[a] - clobn(r[2])
            for x in r[4]:
                if x in rows and not o <= kept.get(x, frozenset()) or x in rows and x not in kept: kept[x] = kept.get(x, frozenset()) | o; ws.append(x)
        for a, r in rows.items():
            if r[2] in info:
                callees[t].add((r[2], kept.get(a, frozenset()))); q = a - 4
                while q in rows and rows[q][2] is None and q + 4 in rows[q][4]: forward.setdefault(r[2], set()).update(x for x in rows[q][1] if x < 4); q -= 4
    todo = list(forward)
    while todo:
        t = todo.pop()
        for c, k in callees[t]:
            if not forward[t] & k <= forward[c]: forward[c] |= forward[t] & k; todo.append(c)
    forward = {t: frozenset(v) for t, v in forward.items()}
    work = list(info); inq = set(work)
    while work:
        t = work.pop(); inq.discard(t); rows = info[t][0]; lin = {a: frozenset() for a in rows}; ch = True; order = sorted(rows, reverse=True)
        while ch:
            ch = False
            for a in order:
                rd, wr, call, tail, suc, c = rows[a]; o = frozenset().union(*[lin.get(x, frozenset()) for x in suc]) if suc else frozenset()
                if call is not None:
                    inn = live.get(call, frozenset({100, 101, 102, 103}) | (forward[t] if call == -1 else frozenset())) | (o if tail or c else o - clobn(call))
                else: inn = rd | (o - wr)
                if inn != lin[a]: lin[a] = inn; ch = True
        ns = max([nstk[t]] + [nstk[r[2]] for r in rows.values() if r[3] and r[2] in nstk])
        if lin.get(t, frozenset()) != live[t] or ns != nstk[t]:
            live[t] = lin[t]; nstk[t] = ns
            for u in users[t]:
                if u not in inq: work.append(u); inq.add(u)
    esc = {t for t, v in info.items() if v[2]}; ch = True                                         # a function that jumps on into such a function takes the structure too
    while ch:
        ch = False
        for t, v in info.items():
            if t not in esc and any(r[3] and r[2] in esc for r in v[0].values()): esc.add(t); ch = True
    out = {t: (frozenset(x for x in live[t] if x < 16), nstk[t], t in esc, frozenset(x - 100 for x in live[t] if x >= 100)) for t in info}
    pickle.dump(out, open(path, 'wb')); return out

# ------------------------------------------------------------------ discovery
RET_MNEM = ('pop', 'ldm', 'ldmia', 'ldmib', 'ldmda', 'ldmdb')

def sp_step(i):
    """`str rX, [sp, #-4]!` / `ldr rX, [sp], #4` (a push or pop of one register): the change of sp, else None"""
    if i.id not in (ARM_INS_STR, ARM_INS_LDR, ARM_INS_STRD, ARM_INS_LDRD) or not (i.writeback or i.post_index): return None
    m = next((o for o in i.operands if o.type == ARM_OP_MEM), None); l = i.operands[-1]
    if m is None or m.mem.base != ARM_REG_SP or m.mem.index: return None
    if l.type == ARM_OP_IMM: return -l.imm if l.subtracted else l.imm
    return m.mem.disp if l is m or l.type == ARM_OP_MEM else None

def is_return(i):
    if i.id == ARM_INS_LDR and i.operands[0].reg == ARM_REG_PC and (sp_step(i) or 0) >= 4: return True      # (more than 4: arguments pushed at the start are dropped too)
    if i.mnemonic.startswith('bx') and i.operands and i.operands[0].type == ARM_OP_REG and i.operands[0].reg == ARM_REG_LR: return True
    if i.mnemonic.startswith(('pop', 'ldm')) and any(o.type == ARM_OP_REG and o.reg == ARM_REG_PC for o in i.operands): return True
    if i.mnemonic.startswith('mov') and i.operands and i.operands[0].type == ARM_OP_REG and i.operands[0].reg == ARM_REG_PC and i.operands[1].type == ARM_OP_REG and i.operands[1].reg == ARM_REG_LR: return True
    return False

def lr_call(insns, a):
    """`mov lr, pc` and then a jump through a register: a call"""
    p = insns.get(a - 4); return p is not None and p.id == ARM_INS_MOV and p.cc == ARM_CC_AL and p.op_str == 'lr, pc'

def branch_target(i):
    if i.id == ARM_INS_B and i.operands and i.operands[0].type == ARM_OP_IMM:
        return i.operands[0].imm
    return None

def jump_table(code, i):
    """ldr<lo> pc, [pc, rX, lsl #2] right after cmp rX, #N: returns (reg, n, [targets]) or None"""
    if not i.mnemonic.startswith('ldr') or not i.operands or i.operands[0].type != ARM_OP_REG or i.operands[0].reg != ARM_REG_PC: return None
    m = i.operands[1]
    if m.type != ARM_OP_MEM or m.mem.base != ARM_REG_PC or m.mem.index == 0: return None
    return m

def table_size(insns, a):
    """entries of the jump table read at a: from the `cmp index, #N` whose flags the conditional load uses; None if it cannot be found"""
    i = insns[a]; idx = i.operands[1].mem.index
    for k in range(1, 12):
        p = insns.get(a - 4 * k)
        if p is None or branch_target(p) is not None or is_return(p) or p.id in (ARM_INS_BL, ARM_INS_BLX): return None
        if p.mnemonic.startswith('cmp'):
            o = p.operands
            if o[0].reg != idx or o[1].type != ARM_OP_IMM or p.cc != ARM_CC_AL: return None
            return o[1].imm if i.cc == ARM_CC_LO else o[1].imm + 1 if i.cc == ARM_CC_LS else None
        if p.update_flags: return None
        if any(o.type == ARM_OP_REG and o.reg == idx and o.access & CS_AC_WRITE for o in p.operands): return None
    return None

@functools.lru_cache(60000)
def _decode(b, addr): return list(md.disasm(b, addr))

def discover(code, start, known_starts):
    insns = {}; addr = start; maxt = start; end = None
    k = bisect.bisect_right(known_starts, start); next_start = known_starts[k] if k < len(known_starts) else start + 0x4000
    while addr < start + 0x8000:
        d = _decode(code[addr - BASE:addr - BASE + 4], addr)
        if not d:                                                    # a data word (literal pool): skip it while branch targets lie further on
            if addr < maxt: addr += 4; continue
            end = addr; break
        i = d[0]; insns[addr] = i
        t = branch_target(i)
        if t is not None and True:
            if start <= t < next_start or (t > addr and t < next_start): maxt = max(maxt, t)
        jt = jump_table(code, i)
        if jt is not None:
            # table entries follow at addr + 8 until the first word that is not inside the function: bounded by the compare before it
            n = table_size(insns, addr) or 8
            for k in range(n):
                maxt = max(maxt, word(code, addr + 8 + 4 * k))
        addr += 4
        if i.cc == ARM_CC_AL and (is_return(i) or i.id == ARM_INS_BX and not lr_call(insns, addr - 4) or t is not None or jt is not None) and addr > maxt:
            end = addr; break
    return insns, end or addr


# ------------------------------------------------------------------ flags and conditions
CC_NAMES = {ARM_CC_EQ: 'eq', ARM_CC_NE: 'ne', ARM_CC_HS: 'hs', ARM_CC_LO: 'lo', ARM_CC_MI: 'mi', ARM_CC_PL: 'pl', ARM_CC_VS: 'vs', ARM_CC_VC: 'vc',
            ARM_CC_HI: 'hi', ARM_CC_LS: 'ls', ARM_CC_GE: 'ge', ARM_CC_LT: 'lt', ARM_CC_GT: 'gt', ARM_CC_LE: 'le'}

def cond_expr(cc, fl):
    """boolean expression for condition code `cc` given the flag state `fl` = (kind, a, b)"""
    if cc in (ARM_CC_AL, 0): return None
    return cond_named(CC_NAMES.get(cc), fl)

def cond_named(n, fl):
    if fl is None: return E('raw', f'/*unsupported: flags of an earlier block*/ false')
    kind, a, b = fl
    if kind == 'either':                      # a conditional compare: (condition it ran under, flags it set, flags before it)
        new, old = cond_named(n, b[0]), cond_named(n, b[1]); c = a.render(); o = old.render()
        if o == c: return O('&&', a, new)                     # not run: the old condition is the opposite of a = false
        if o == negate(a).render(): return O('||', old, new)
        return O('sel', a, new, old)
    if kind == 'named': return a(n)           # flags of an earlier block that are saved condition by condition
    if kind == 'cmp':
        d = {'eq': O('==', a, b), 'ne': O('!=', a, b), 'hs': O('>=', a, b), 'lo': O('<', a, b), 'hi': O('>', a, b), 'ls': O('<=', a, b),
             'ge': O('sge', a, b), 'lt': O('slt', a, b), 'gt': O('sgt', a, b), 'le': O('sle', a, b),
             'mi': O('sneg', O('-', a, b)), 'pl': O('!', O('sneg', O('-', a, b)))}
    elif kind == 'res' and b is not None and n in ('hs', 'lo', 'hi', 'ls'):
        c = O('!=', b, C(0)); z = O('==', a, C(0)); d = {'hs': c, 'lo': O('==', b, C(0)), 'hi': O('&&', c, negate(z)), 'ls': O('||', negate(c), z)}
    elif kind in ('res', 'tst', 'teq', 'cmn'):
        x = a if kind == 'res' else {'tst': O('&', a, b), 'teq': O('^', a, b), 'cmn': O('+', a, b)}[kind]
        d = {'eq': O('==', x, C(0)), 'ne': O('!=', x, C(0)), 'mi': O('sneg', x), 'pl': O('!', O('sneg', x)),
             'ge': O('sge', x, C(0)), 'lt': O('slt', x, C(0)), 'gt': O('sgt', x, C(0)), 'le': O('sle', x, C(0)),}            # (hs/lo/hi/ls after a logical result need the shifter carry: unsupported)
        if kind == 'cmn': cy = O('<', O('+', a, b), a); d.update({'hs': cy, 'lo': negate(cy), 'hi': O('&&', cy, negate(d['eq'])), 'ls': O('||', negate(cy), d['eq'])})
    elif kind == 'add':
        x = O('+', a, b)
        d = {'eq': O('==', x, C(0)), 'ne': O('!=', x, C(0)), 'mi': O('sneg', x), 'pl': O('!', O('sneg', x)), 'hs': O('<', x, a), 'lo': O('>=', x, a)}
    elif kind == 'fcmp':
        lt, le, ge, gt = (O(x, a, b, ty='fc') for x in ('<', '<=', '>=', '>'))          # (unordered operands: hs, pl, hi, lt, le, ne are true)
        d = {'eq': O('==', a, b, ty='fc'), 'ne': O('!=', a, b, ty='fc'), 'hs': O('!', lt), 'pl': O('!', lt), 'lo': lt, 'mi': lt,
             'hi': O('!', le), 'ls': le, 'ge': ge, 'lt': O('!', ge), 'gt': gt, 'le': O('!', gt)}
    else: d = {}
    e = d.get(n)
    return e if e is not None else E('raw', f'/*unsupported condition {n} after {kind}*/ false')

def negate(e):
    if e.k == 'op':
        inv = {'==': '!=', '!=': '==', '<': '>=', '>=': '<', '>': '<=', '<=': '>'}
        if e.a in inv and (e.ty != 'fc' or e.a in ('==', '!=')): return O(inv[e.a], *e.args)
        sinv = {'slt': 'sge', 'sge': 'slt', 'sgt': 'sle', 'sle': 'sgt'}
        if e.a in sinv: return O(sinv[e.a], *e.args)
        if e.a == '!': return e.args[0]
    return O('!', e)

# ------------------------------------------------------------------ the lifter
class Block:
    def __init__(s, start): s.start = start; s.addrs = []; s.stmts = []; s.defs = {}; s.uses = set(); s.term = None; s.succ = []; s.preds = []

class Func:
    no_results = set()                                                # functions in which a decimal a call leaves behind is not passed on to the next call through a pointer
    absorb = {}                                                       # functions to include: jumped to with a stack frame in place (a shared ending)
    def __init__(s, game, start, name=None):
        s.game = game; s.start = start; s.code = read_code(game); s.known = load_known(game)
        s.name = name or f'fn_{start:06x}'; s.ntemp = 0; s.temps = []; s.warn = []
        s.insns, s.end = discover(s.code, start, s.starts())
        for t in Func.absorb.get(start, ()): s.insns = {**discover(s.code, t, s.starts())[0], **s.insns}
        s.frame_size = 0; s.uses_frame = False; s.spd = {start: 0}; s.tdefs = {}; s.nparams = 0; s.full = False; s.stk = {}; s.retf = float_returns(game); s.extra = extra_results(game, start); s.returns_float = start in s.retf

    def starts(s):
        import pickle, bisect
        if not hasattr(Func, '_starts'):
            ins = pickle.load(open(f'build/g{s.game}ins.pkl', 'rb'))
            Func._starts = sorted({int(o[1:], 16) for a, m, o in ins if (m=='bl' or (len(m)==4 and m.startswith('bl'))) and o.startswith('#')})
        return Func._starts

    def newtemp(s, ty='u32'):
        s.ntemp += 1; n = f't{s.ntemp}'; s.temps.append((ty, n)); return n

    # ---------------- blocks
    def build_blocks(s):
        ins = s.insns; lead = {s.start}; reach = set(); work = [s.start]
        targets = {}
        def addt(a):
            if a in ins and a not in reach: work.append(a)
        while work:
            a = work.pop()
            while a in ins and a not in reach:
                reach.add(a); i = ins[a]; t = branch_target(i)
                nxt = a + 4
                if t is not None and True:
                    if t in ins:
                        lead.add(t); addt(t)
                    lead.add(nxt)
                    if i.cc == ARM_CC_AL: break
                    a = nxt; continue
                jt = jump_table(s.code, i)
                if jt is not None:
                    n = table_size(ins, a)
                    if n is None: n = 8; s.nosize = True
                    tl = [word(s.code, a + 8 + 4 * k) for k in range(n)]
                    targets[a] = (jt, tl)
                    for x in tl: lead.add(x); addt(x)
                    lead.add(nxt)
                    if i.cc == ARM_CC_AL: break
                    a = nxt; continue
                if is_return(i):
                    lead.add(nxt)
                    if i.cc == ARM_CC_AL: break
                    a = nxt; continue
                if i.mnemonic.startswith('bx') and i.operands[0].reg != ARM_REG_LR and not lr_call(ins, a):   # computed jump
                    lead.add(nxt)
                    if i.cc == ARM_CC_AL: break
                a = nxt
        s.jt = targets
        s.reach = reach
        blocks = {}; cur = None
        for a in sorted(reach):
            if a in lead or cur is None or a != cur.addrs[-1] + 4:
                cur = Block(a); blocks[a] = cur
            cur.addrs.append(a)
        s.blocks = blocks; s.order = sorted(blocks, key=lambda a: (a < s.start, a))

    # ---------------- stack frame (sp is tracked statically)
    def scan_sp(s):
        """compute the sp delta before every instruction (relative to the entry sp); pushes and pops count, sub/add sp, #imm too"""
        delta = {s.start: 0}; work = [s.start]; seen = set()
        while work:
            a = work.pop(); d = delta[a]; pend = None
            while a in s.insns and a not in seen:
                seen.add(a); i = s.insns[a]; t = branch_target(i)
                if i.cc != ARM_CC_AL and pend and pend[0] == i.cc: here = d + pend[1]                # `popeq {r4, lr}; beq other`: the pop only counts on the way out
                else: here = d
                delta[a] = here; d2 = here + s.sp_change(i)
                if i.cc != ARM_CC_AL:
                    if jump_table(s.code, i) is not None:
                        for x in [word(s.code, a + 8 + 4 * k) for k in range(table_size(s.insns, a) or 8)]:
                            if x in s.insns and x not in delta: delta[x] = d2; work.append(x)
                    if s.sp_change(i) and not is_return(i): pend = (i.cc, d2 - d)
                    if t is not None and t in s.insns and t not in delta: delta[t] = d2; work.append(t)
                    a += 4; continue
                if t is not None and t in s.insns and t not in delta: delta[t] = d2; work.append(t)
                if jump_table(s.code, i) is not None:
                    for x in [word(s.code, a + 8 + 4 * k) for k in range(table_size(s.insns, a) or 8)]:
                        if x in s.insns and x not in delta: delta[x] = d2; work.append(x)
                    if i.cc == ARM_CC_AL: break
                if i.cc == ARM_CC_AL and (t is not None or is_return(i) or i.id == ARM_INS_BX and not lr_call(s.insns, a)): break
                a += 4; d = d2
        s.spd = delta
        mn = min(delta.values()) if delta else 0
        s.frame_size = -mn

    def sp_change(s, i):
        n = i.id
        if n in (ARM_INS_PUSH,): return -4 * len(i.operands)
        if n in (ARM_INS_VPUSH,): return -sum(8 if o.reg not in SREG and not (ARM_REG_S0 <= o.reg <= ARM_REG_S31) else 4 for o in i.operands)
        if n in (ARM_INS_POP,): return 4 * len(i.operands)
        if n in (ARM_INS_VPOP,): return sum(8 if o.reg not in SREG and not (ARM_REG_S0 <= o.reg <= ARM_REG_S31) else 4 for o in i.operands)
        if n in (ARM_INS_SUB, ARM_INS_ADD) and i.operands[0].type == ARM_OP_REG and i.operands[0].reg == ARM_REG_SP and i.operands[1].type == ARM_OP_REG and i.operands[1].reg == ARM_REG_SP and i.operands[2].type == ARM_OP_IMM:
            return (-1 if n == ARM_INS_SUB else 1) * i.operands[2].imm
        k = sp_step(i)
        if k is not None: return k
        return 0

# ------------------------------------------------------------------ statements
class St:
    __slots__ = ('text', 'tdef', 'barrier')
    def __init__(s, text, tdef=None, barrier=False): s.text, s.tdef, s.barrier = text, tdef, barrier

def f2u(e):
    if e.k == 'op' and e.a == 'u2f': return e.args[0]
    return O('f2u', e)
def u2f(e):
    if e.k == 'op' and e.a == 'f2u': return e.args[0]
    return O('u2f', e, ty='f')

BIG = 16          # an expression with more parts than this is computed once and named
def hand_args(params, args):
    """arguments of a hand-decompiled function as text: an address becomes a pointer where the function takes one"""
    return ', '.join(f'G<{re.match(r"(?:const )?(?:struct )?(.*?)[ *]+", p).group(1)}>({a.render()})' if '*' in p else a.render() for p, a in zip(params, args))

class Lift:
    """lifts one block: statements in St form, registers as expressions over the block-entry values"""
    def __init__(s, fn, blk, fl_in):
        s.fn, s.b = fn, blk; s.env = {}; s.st = []; s.ffl = None; s.fl = s.fl0 = fl_in; s.fl0_used = False; s.addr = 0; s.cond = None; s.call_clobber = set(); s.reads = set(); s.writes = set(); s.entry_reads = set(); s.fwritten = set()
        s.fl0_missing = False; s.hard = set(); s.in_args = False; s.ffl_cond = None; s.defined_since_call = set(); s.lazy = {}; s.named = {}; s.ret = None; s.exit = None

    # -- registers
    def rd(s, n):
        s.reads.add(('r', n))
        if n == 15: return C(s.addr + 8)
        if n == 13: return O('+', T('fr'), C(s.fn.frame_size + s.fn.spd.get(s.addr, 0))) if s.fn.frame_size or s.fn.spd.get(s.addr, 0) else T('fr')
        if ('r', n) in s.lazy: s.materialize(('r', n))
        if ('r', n) not in s.env:
            s.entry_reads.add(('r', n))
            if not s.in_args: s.hard.add(('r', n))                     # (a leftover value that is only handed on to a callee does not matter)
        return s.env.get(('r', n), E('r', n))
    def wr(s, n, e):
        s.env[('r', n)] = e; s.defined_since_call.add(('r', n)); s.writes.add(('r', n))
    def materialize(s, key):
        """a register read after a call through a pointer: the function there returns it as an extra result"""
        at = s.lazy.pop(key); v = s.env.get(key)
        if v is None or v.k != 'raw' or 'clobbered' not in v.a: return
        f = key[0] == 's'; tn = s.temp('float' if f else 'u32'); s.st.insert(at, St(f'{tn} = xr.{key[0]}{key[1]};', tn, True)); s.env[key] = T(tn, 'f' if f else 'u')
        for k in s.lazy: s.lazy[k] += s.lazy[k] > at
    def rf(s, n):
        if ('s', n) in s.lazy: s.materialize(('s', n))
        if ('s', n) not in s.env:
            s.entry_reads.add(('s', n))
            if not s.in_args: s.hard.add(('s', n))
        s.reads.add(('s', n)); return s.env.get(('s', n), E('s', n, ty='f'))
    def wf(s, n, e): s.env[('s', n)] = e; s.defined_since_call.add(('s', n)); s.writes.add(('s', n)); s.fwritten.add(n)

    # double precision: a d register is a pair of float registers that hold the two halves; each result gets a name of type double
    def rfd(s, q):
        lo, hi = (f2u(s.rf(2 * q + k)) for k in range(2))
        if lo.k == hi.k == 'op' and lo.a == 'lo32' and hi.a == 'hi32' and lo.args[0].a == hi.args[0].a: return lo.args[0]
        w = [0 if x.k == 'op' and x.a == 'f2u' and x.args[0].k == 'f' and str(x.args[0].a) == '0.0' else x.a & 0xffffffff if x.k == 'c' else None for x in (lo, hi)]
        if None not in w:
            v = struct.unpack('<d', struct.pack('<II', *w))[0]
            if v == v and abs(v) != float('inf'): return E('raw', repr(v), ty='d')
        return O('mkd', lo, hi, ty='d')
    def wfd(s, q, e):
        if e.k != 't': tn = s.temp('double'); s.emit(f'{tn} = {e.render()};', tn, False); e = T(tn, 'd')
        s.wf(2 * q, u2f(O('lo32', e))); s.wf(2 * q + 1, u2f(O('hi32', e)))

    def emit(s, text, tdef=None, barrier=True):
        m = re.match(r'\*G<(?:u32|float)>\(fr(?: \+ (\w+))?\) = ', text) if isinstance(text, str) else None      # may be an argument passed on the stack
        if m: s.fn.stk[int(m[1] or '0', 0)] = 1
        if s.cond is not None: text = f'if ({s.cond.render()}) {{ {text} }}'
        s.st.append(St(text, tdef, barrier))

    def temp(s, ty='u32'):
        n = s.fn.newtemp(ty); return n

    def name(s, e):
        tn = s.temp('float' if e.ty == 'f' else 'u32'); s.emit(f'{tn} = {e.render()};', tn, False); return T(tn, e.ty if e.ty == 'f' else 'u')
    def small_flags(s, fl, done):
        if fl is None or fl[0] == 'named': return fl
        def small(x):
            if isinstance(x, tuple): return s.small_flags(x, done) if x and isinstance(x[0], str) else tuple(small(y) for y in x)
            if not isinstance(x, E) or x.n <= BIG or x.k != 'op': return x
            if id(x) not in done: done[id(x)] = O('!=', s.name(x), C(0)) if fl[0] == 'either' else s.name(x)
            return done[id(x)]
        new = (fl[0], small(fl[1]), small(fl[2]))
        return fl if new[1] is fl[1] and new[2] is fl[2] else new

    def reg_of(s, op): return REGN.get(op.reg)

    # -- operand 2 (shifted register or immediate)
    def opval(s, op):
        if op.type == ARM_OP_IMM: return C(op.imm)
        if op.type == ARM_OP_FP: return F(op.fp)
        n = REGN.get(op.reg); v = s.rd(n)
        st, sv = op.shift.type, op.shift.value
        if st == 0: return v
        if st == ARM_SFT_LSL: return simp('<<', v, C(sv))
        if st == ARM_SFT_LSR: return simp('>>', v, C(sv)) if sv < 32 else C(0)
        if st == ARM_SFT_ASR: return O('sar', v, C(min(sv, 31)))
        if st == ARM_SFT_ROR: return O('ror', v, C(sv))
        if st == ARM_SFT_RRX:
            c = cond_expr(ARM_CC_HS, s.fl)
            if 'unsupported' in c.render(): s.fn.warn.append(f'{s.addr:06x} unsupported rrx')
            return O('|', simp('>>', v, C(1)), O('sel', c, C(0x80000000), C(0)))
        sh = s.rd(REGN[sv])
        return {ARM_SFT_LSL_REG: O('lslr', v, sh), ARM_SFT_LSR_REG: O('lsrr', v, sh), ARM_SFT_ASR_REG: O('asrr', v, sh), ARM_SFT_ROR_REG: O('ror', v, sh)}.get(st, E('raw', '/*shift?*/0'))

    def memaddr(s, i, op):
        m = op.mem; base = s.rd(REGN[m.base]) if m.base else C(0)
        if m.index:
            ix = s.rd(REGN[m.index]); sh = op.shift
            if sh.type == ARM_SFT_LSL: ix = simp('<<', ix, C(sh.value))
            elif sh.type == ARM_SFT_LSR: ix = simp('>>', ix, C(sh.value))
            elif sh.type == ARM_SFT_ASR: ix = O('sar', ix, C(sh.value))
            neg = m.scale < 0 or op.subtracted
            return simp('-' if neg else '+', base, ix)
        if m.disp: return simp('+', base, C(m.disp))
        return base

    def carry_bit(s, v, left, k): return simp('&', simp('>>', v, C(32 - k if left else k - 1)), C(1)) if 0 < k <= 32 and (left or k < 33) else None
    def shift_carry(s, op):
        if op.type != ARM_OP_REG or op.shift.type not in (ARM_SFT_LSL, ARM_SFT_LSR, ARM_SFT_ASR) or not op.shift.value: return None
        return s.carry_bit(s.rd(REGN[op.reg]), op.shift.type == ARM_SFT_LSL, op.shift.value)
    def setflags(s, kind, a, b=None): s.fl = (kind, a, b)

    # -- calls
    def call_args(s, name_params, nint_hint):
        args = []; ri = 0
        if name_params is not None:
            fi = 0
            for p in name_params:
                if p in ('float', 'f32'):
                    args.append(s.rf(fi)); fi += 1
                else:
                    args.append(s.rd(ri)); ri += 1
            return args
        k = 0
        for n in range(4):
            v = s.env.get(('r', n))
            if v is not None and v.k == 'raw' and 'clobbered' in v.a: continue
            if ('r', n) in s.defined_since_call or (n < nint_hint and (v is None or (v.k == 'r' and v.a == n))): k = n + 1
        return [s.peek(n) for n in range(k)]
    def peek(s, n):
        v = s.env.get(('r', n), E('r', n)); return C(0) if v.k == 'raw' and 'clobbered' in v.a else v

    def fixed_args(s, t, floats=None, nstack=0):
        s.in_args = True; out = s._fixed_args(t, floats, nstack); s.in_args = False
        return [F(0.0) if e.k == 'raw' and 'clobbered' in e.a and e.ty == 'f' else e for e in out]
    def _fixed_args(s, t, floats, nstack):
        fn = s.fn; game = fn.game
        if t is not None:
            floats, nstack, esc = inputs(game, t)
        try: names = sig_names(floats, nstack, 4)
        except ValueError: fn.warn.append(f'{s.addr:06x} unsupported: too many arguments'); names = SIG_ORDER[:4]
        need = int_inputs(game, t) if t is not None else set()
        for k in need:
            if ('r', k) in s.lazy: s.materialize(('r', k))
        cur = fn.frame_size + fn.spd.get(s.addr, 0); ints = s.call_args(None, 4 if fn.full else fn.nparams) if t is None or not fn.full else [s.peek(n) for n in range(max(need, default=-1) + 1)]; out = []
        for nm in names:
            k = int(nm[1:])
            if nm[0] == 'r': out.append(ints[k] if k < len(ints) and (t is None or k in need) else C(0))
            elif nm[0] == 'f': out.append(s.rf(k) if k in floats else F(0.0))
            else: out.append(E('raw', f'*G<u32>(fr + {cur + 4 * (k - 4)})') if k - 4 < nstack and (t is None or not esc or cur + 4 * (k - 4) < fn.frame_size) else C(0))
        while len(out) > (0 if len(names) > 4 else 99) and out[-1].k == 'c' and False: out.pop()
        if len(names) == 4:
            out = out[:len(ints)]
            while out and t is not None and len(out) - 1 not in need: out.pop()
        return out

    def tail(s, t):
        """`b other_function` as the last instruction: the call as an expression"""
        fn = s.fn; known = fn.known.get(t); kret = known[2] if known else 'u32'
        if fn.spd.get(s.addr, 0) != 0: fn.shared.add(t); fn.warn.append(f'{s.addr:06x} unsupported: jump into another function with a stack frame')
        if known is not None and known[0].startswith('sub_'): name = known[0]; known = None
        elif known is not None: name = known[0]
        else: name = f'sub_{t:06X}'
        if known is None:
            args = s.fixed_args(t)
            if t in fn.retf: name = f'subf_{t:06X}'; kret = 'float'
        else: args = s.call_args(['float' if re.match(r'^\s*float\b', p) else 'u32' for p in known[1]], 4)
        text = f"{name}({hand_args(known[1], args) if known is not None else ', '.join(a.render() for a in args)})"
        if '*' in kret: text = f'addr_of({text})'; kret = 'u32'
        if known is not None and fn.full: text = f'HAND({text})'
        if kret == 'void' and not fn.returns_float:                              # a function without a result that leaves r0 alone: r0 is still this function's result
            text = f'({text}, {s.rd(0).render()})' if 'r0' not in clobbers(fn.game, t) else f'({text}, 0u)'
        elif fn.returns_float and kret != 'float': text = f'({text}, xr.s0)'
        elif not fn.returns_float and kret == 'float': text = f'(xr.s0 = {text}, 0u)'
        if fn.returns_float or kret == 'float' or kret == 'void': kret = 'u32'
        s.exit = ('ret', E('raw', text if kret in ('u32', 'float') else f'(u32){text}'), s.cond); return True

    def do_call(s, target, i, indirect=None):
        fn = s.fn; t = target
        known = fn.known.get(t) if t is not None else None
        auto = known is not None and known[0].startswith('sub_'); kret = known[2] if known else 'u32'
        if auto: known = None                                   # a machine-generated function: r0..r3, f0
        if known is not None and t in fn.retf and kret != 'float': fn.warn.append(f'{s.addr:06x} unsupported call of {t:06x}: returns a float')
        if t is not None:
            name = known[0] if known else f'sub_{t:06X}'
            params = known[1] if known else None
            if known is None:                                       # a stub or a machine-generated function: the fixed parameter order, as far as the callee needs it
                args = s.fixed_args(t)
                if t in fn.retf: name = f'subf_{t:06X}'; kret = 'float'
            else: args = s.call_args(['float' if re.match(r'^\s*float\b', p) else 'u32' for p in params], fn.nparams)      # hand-decompiled signature: parameter types as written
            ret = kret
            argtext = hand_args(params, args) if known is not None else ', '.join(a.render() for a in args)
            call = f'{name}({argtext})'
            if known is not None and fn.full: call = f'HAND({call})'
            if '*' in ret: call = f'addr_of({call})'; ret = 'u32'
            if ret in ('void',):
                s.emit(f'{call};'); res = None
            elif ret == 'float':
                tn = s.temp('float'); s.emit(f'{tn} = {call};', tn); res = ('f', T(tn, 'f'))
            else:
                tn = s.temp(); s.emit(f'{tn} = (u32){call};', tn); res = ('r', T(tn))
        else:                                              # indirect call through a register: virtual call or function pointer
            e = indirect
            vc = fn.match_vcall(e); this = s.peek(0)
            if vc is not None and this.render() != vc[0].render() and not (this.k == 'c' and this.a == 0): vc = None      # the first argument is not the object (the address of a returned structure)
            # unknown callee: pass every float that has been set up on the way here
            fl = {n for n in s.fwritten | floats_at(fn, s.addr) if n < 8 and not ('clobbered' in s.rf(n).render())}; cur = fn.frame_size + fn.spd.get(s.addr, 0); ns = 0
            while ns < 8 and cur + 4 * ns in fn.stk: ns += 1
            extra = bool(fl or ns)
            if extra: args = s.fixed_args(None, fl, ns)
            else:
                args = [s.peek(n) for n in range(4)]             # every register that still holds a value: which ones the callee reads is not known
                while args and (args[-1] is e or args[-1].k == 'c' and args[-1].a == 0 and ('r', len(args) - 1) not in s.defined_since_call): args.pop()
            X = 'x' if extra else ''
            if vc is not None:
                obj, slot = vc
                rest = ', '.join(a.render() for a in args[1:]) if len(args) > 1 else ''
                tn = s.temp(); s.emit(f'{tn} = vcall{X}({obj.render()}, {slot}' + (f', {rest}' if rest else '') + ');', tn); res = ('r', T(tn))
            else:
                tn = s.temp(); s.emit(f'{tn} = fcall{X}({e.render()}' + ''.join(', ' + a.render() for a in args) + ');', tn); res = ('r', T(tn))
        # r0 is the result, r1-r3 and r12 are scratch afterwards
        s.lazy = {}; clob = ALLCLOB if t is None else clobbers(fn.game, t)
        for n in (0, 1, 2, 3, 12, 14):
            if f'r{n}' in clob: s.env[('r', n)] = E('raw', f'/*r{n} clobbered by the call*/0'); s.writes.add(('r', n))
        if res and res[0] == 'r': s.env[('r', 0)] = res[1]
        if res and res[0] == 'f': s.env[('s', 0)] = res[1]
        s.defined_since_call = {('r', 0)}
        for n in range(16):
            if n == 0 and res and res[0] == 'f': s.writes.add(('s', 0)); continue
            if f's{n}' not in clob: continue
            if n or not (res and res[0] == 'f'): s.env[('s', n)] = E('raw', f'/*s{n} clobbered by the call*/0', ty='f')
            s.writes.add(('s', n))
        s.fwritten = set()
        if t is not None and (known is None):
            for x in XREGS:
                if x not in extra_results(fn.game, t) or x == ('s0' if ret == 'float' else 'r0'): continue
                f = x[0] == 's'; tn = s.temp('float' if f else 'u32'); s.emit(f'{tn} = xr.{x};', tn); s.env[(x[0], int(x[1:]))] = T(tn, 'f' if f else 'u')
        elif t is None and s.cond is None: s.lazy = {k: len(s.st) for k in (('r', 1), ('s', 0), ('s', 1), ('s', 2), ('s', 3))}

    def ld(s, ty, addr, signed=False):
        tn = s.temp()
        cast = {'u8': 'u8', 'u16': 'u16', 'u32': 'u32', 's8': 's8', 's16': 's16'}[ty]
        s.emit(f'{tn} = (u32)(s32)*G<{cast}>({addr.render()});' if ty in ('s8', 's16') else f'{tn} = *G<{cast}>({addr.render()});', tn)
        s.fn.tdefs[tn] = addr
        return T(tn)

    # -- one instruction
    def run(s):
        fn = s.fn
        for a in s.b.addrs:
            i = fn.insns[a]; s.addr = a; fl_before = s.fl
            s.cond = cond_expr(i.cc, s.fl)
            if s.fl is None and i.cc != ARM_CC_AL: s.fl0_missing = True
            if s.cond is not None and s.cond.n > BIG:                        # the same condition is used by several instructions: compute it once
                key = (id(s.fl), i.cc); c = s.cond; s.cond = None
                if key not in s.named: s.named[key] = (O('!=', s.name(c), C(0)), s.fl)
                s.cond = s.named[key][0]
            if s.cond is not None and s.fl0 is not None and _holds(s.fl, s.fl0): s.fl0_used = True
            snap = dict(s.env) if s.cond is not None else None
            st0 = len(s.st)
            ended = s.insn(i)
            if s.cond is not None:                                          # conditional execution: registers written become selects
                c = s.cond
                if s.fl is not fl_before: s.fl = ('either', c, (s.fl, fl_before))
                for k in list(s.env):
                    if snap.get(k) is not s.env[k]:
                        old = snap.get(k) or (E('r', k[1]) if k[0] == 'r' else E('s', k[1], ty='f'))
                        newv = s.env[k]
                        isclob = lambda e: e.k == 'raw' and 'clobbered' in e.a
                        if isclob(newv): s.env[k] = old; continue
                        if isclob(old): continue
                        # the statements already carry the `if` wrapper; the register gets a select
                        s.env[k] = O('sel', c, newv, old, ty=newv.ty)
            done = {}; s.cond = None
            for k, v in list(s.env.items()):                                # a large value gets a name, so it is not copied into everything that uses it
                if v.n > BIG and v.k == 'op':
                    if id(v) not in done: done[id(v)] = s.name(v)
                    s.env[k] = done[id(v)]
            s.fl = s.small_flags(s.fl, done); s.ffl = s.small_flags(s.ffl, done)
            if ended: break
        return s

    def insn(s, i):
        n = i.id; ops = i.operands; fn = s.fn
        if i.mnemonic.startswith('ldrexd'):
            o = i.operands; m = s.memaddr(i, o[-1]); a, b = s.temp(), s.temp(); s.emit(f'{a} = *G<u32>({m.render()});', a); s.emit(f'{b} = *G<u32>({simp("+", m, C(4)).render()});', b)
            s.wr(REGN[o[0].reg], T(a)); s.wr(REGN[o[1].reg], T(b)); return False
        if i.mnemonic.startswith('strexd'):                                       # nobody else writes there in between: always works
            o = i.operands; m = s.memaddr(i, o[-1]); s.emit(f'*G<u32>({m.render()}) = {s.rd(REGN[o[1].reg]).render()};'); s.emit(f'*G<u32>({simp("+", m, C(4)).render()}) = {s.rd(REGN[o[2].reg]).render()};')
            s.wr(REGN[o[0].reg], C(0)); return False
        def R(k): return REGN.get(ops[k].reg)
        def val(k): return s.opval(ops[k])
        def alu(name, a, b, setf=None):
            return name
        # ---------------- data processing
        dp = {ARM_INS_AND: '&', ARM_INS_EOR: '^', ARM_INS_ORR: '|', ARM_INS_ADD: '+', ARM_INS_SUB: '-'}
        if n in dp:
            op = dp[n]; a = s.rd(R(1)) if ops[1].type == ARM_OP_REG else val(1); b = val(2) if len(ops) > 2 else None
            if len(ops) == 2: a, b = s.rd(R(0)), val(1)
            r = simp(op, a, b); rd = R(0)
            if i.update_flags: s.setflags('cmp', a, b) if op == '-' else (s.setflags('add', a, b) if op == '+' else s.setflags('res', r))
            if rd == 15: return s.jump_reg(r)
            if rd == 13:                                                      # sp arithmetic is tracked statically
                if len(ops) < 3 or ops[2].type != ARM_OP_IMM: fn.warn.append(f'{s.addr:06x} unsupported stack pointer arithmetic')
                return False
            s.wr(rd, r); return False
        if n == ARM_INS_RSB:
            a = s.rd(R(1)); b = val(2); r = simp('-', b, a); rd = R(0)
            if i.update_flags: s.setflags('cmp', b, a)
            s.wr(rd, r); return False
        if n in (ARM_INS_ADC, ARM_INS_SBC, ARM_INS_RSC):
            a = s.rd(R(1)); b = val(2); c = cond_expr(ARM_CC_HS, s.fl)
            if 'unsupported' in c.render(): fn.warn.append(f'{s.addr:06x} unsupported {i.mnemonic} (carry)')
            if n == ARM_INS_RSC: a, b = b, a
            if n == ARM_INS_ADC: s.wr(R(0), O('+', O('+', a, b), O('sel', c, C(1), C(0)))); 
            else:
                nb = O('sel', c, C(0), C(1)); r = O('-', O('-', a, b), nb)
                if i.update_flags:                      # the upper half of a 64-bit compare or subtraction
                    A, B, N = (s.name(x) if x.k != 'c' else x for x in (a, b, nb)); r = O('-', O('-', A, B), N); w = f'((s64)(s32){A.render(False)} - (s32){B.render(False)} - {N.render(False)})'; u = f'(u64){A.render(False)} >= (u64){B.render(False)} + {N.render(False)}'
                    d = {'lt': E('raw', f'({w} < 0)'), 'ge': E('raw', f'({w} >= 0)'), 'hs': E('raw', f'({u})'), 'lo': E('raw', f'!({u})'), 'mi': O('sneg', r), 'pl': O('!', O('sneg', r)), 'eq': O('==', r, C(0)), 'ne': O('!=', r, C(0))}
                    s.fl = ('named', lambda q, d=d: d.get(q) or E('raw', f'/*unsupported condition {q} after sbcs*/ false'), None)
                s.wr(R(0), r); return False
            if i.update_flags and n == ARM_INS_ADC: cy = E('raw', f'((u64){a.render(False)} + {b.render(False)} + ({c.render()} ? 1 : 0) >> 32 != 0)'); s.fl = ('named', lambda q: cy if q == 'hs' else O('!', cy) if q == 'lo' else E('raw', f'/*unsupported condition {q} after adcs*/ false'), None)
            elif i.update_flags: s.fl = ('named', lambda q: E('raw', f'/*unsupported condition {q} after adcs*/ false'), None)
            return False
        if n == ARM_INS_BIC:
            a = s.rd(R(1)); b = val(2); r = simp('&', a, O('not', b)) if b.k != 'c' else simp('&', a, C(~b.a)); 
            if i.update_flags: s.setflags('res', r)
            s.wr(R(0), r); return False
        if n in (ARM_INS_MOV, ARM_INS_MVN):
            v = val(1); r = O('not', v) if n == ARM_INS_MVN and v.k != 'c' else (C(~v.a) if n == ARM_INS_MVN else v); rd = R(0)
            if i.update_flags: s.setflags('res', r, s.shift_carry(ops[1]))
            if rd == 15 and lr_call(fn.insns, s.addr): s.do_call(None, i, indirect=r); return False
            if rd == 15: return s.jump_reg(r)
            if rd == 13: fn.warn.append(f'{s.addr:06x} unsupported stack pointer move'); return False
            if not (n == ARM_INS_MOV and rd == R(1) if ops[1].type == ARM_OP_REG and ops[1].shift.type == 0 and not i.update_flags else False): s.wr(rd, r)
            return False
        if n in (ARM_INS_LSL, ARM_INS_LSR, ARM_INS_ASR, ARM_INS_ROR):
            a = s.rd(R(1)) if ops[1].type == ARM_OP_REG else val(1)
            if ops[1].type == ARM_OP_REG and ops[1].shift.type: a = val(1); sh = None    # (capstone folds a constant shift into operand 1)
            if len(ops) > 2: b = val(2)
            else: b = None
            if b is None: r = a                                                            # lsl rd, rm, #n arrives as one shifted operand
            else:
                f = {ARM_INS_LSL: '<<', ARM_INS_LSR: '>>', ARM_INS_ASR: 'sar', ARM_INS_ROR: 'ror'}[n]
                if b.k != 'c' and f != 'ror': f = {'<<': 'lslr', '>>': 'lsrr', 'sar': 'asrr'}[f]
                r = simp(f, a, b) if f in ('<<', '>>') else O(f, a, b)
            if i.update_flags: s.setflags('res', r, s.shift_carry(ops[1]) if len(ops) < 3 else s.carry_bit(s.rd(R(1)), n == ARM_INS_LSL, ops[2].imm) if ops[2].type == ARM_OP_IMM and ops[2].imm else None)
            s.wr(R(0), r); return False
        if n == ARM_INS_CMP: s.setflags('cmp', s.rd(R(0)), val(1)); return False
        if n == ARM_INS_CMN: s.setflags('cmn', s.rd(R(0)), val(1)); return False
        if n == ARM_INS_TST: s.setflags('tst', s.rd(R(0)), val(1)); return False
        if n == ARM_INS_TEQ: s.setflags('teq', s.rd(R(0)), val(1)); return False
        if n == ARM_INS_MUL:
            r = O('*', s.rd(R(1)), s.rd(R(2)));
            if i.update_flags: s.setflags('res', r)
            s.wr(R(0), r); return False
        if n == ARM_INS_MLA: s.wr(R(0), O('+', O('*', s.rd(R(1)), s.rd(R(2))), s.rd(R(3)))); return False
        if n == ARM_INS_MLS: s.wr(R(0), O('-', s.rd(R(3)), O('*', s.rd(R(1)), s.rd(R(2))))); return False
        if n in (ARM_INS_UMULL, ARM_INS_SMULL):
            lo, hi, a, b = R(0), R(1), s.rd(R(2)), s.rd(R(3)); t = s.temp('u64')
            sg = n == ARM_INS_SMULL
            s.emit(f'{t} = {"(u64)(s64)(s32)" if sg else "(u64)"}{a.render(False)} * {"(s64)(s32)" if sg else "(u64)"}{b.render(False)};', t, False)
            s.wr(lo, O('u32cast', T(t, 'u64')) if False else E('raw', f'(u32){t}')); s.wr(hi, E('raw', f'(u32)({t} >> 32)')); return False
        if n in (ARM_INS_UXTB, ARM_INS_UXTH, ARM_INS_SXTB, ARM_INS_SXTH):
            a = s.rd(R(1)); f = {ARM_INS_UXTB: 'u8', ARM_INS_UXTH: 'u16', ARM_INS_SXTB: 'sx8', ARM_INS_SXTH: 'sx16'}[n]
            r = O(f, a)
            if f in ('u8', 'u16'): r = E('raw', f'({f[0]}{f[1:]}){a.render(False)}' if False else f'(u32)({"u8" if f == "u8" else "u16"}){a.render(False)}')
            s.wr(R(0), r); return False
        if n in (ARM_INS_UBFX, ARM_INS_SBFX):
            lsb, w = ops[2].imm, ops[3].imm; a = s.rd(R(1))
            r = simp('&', simp('>>', a, C(lsb)), C((1 << w) - 1)) if n == ARM_INS_UBFX else E('raw', f'(u32)((s32)({a.render(False)} << {32 - lsb - w}) >> {32 - w})')
            s.wr(R(0), r); return False
        m2 = re.match(r'(u|s)xta(b|h)$', i.mnemonic)
        if m2:
            x = val(2).render(False); s.wr(R(0), O('+', s.rd(R(1)), E('raw', f'(u32)({"u" if m2.group(1) == "u" else "s"}{"8" if m2.group(2) == "b" else "16"}){x}'))); return False
        if n in (ARM_INS_USAT, ARM_INS_SSAT) and not i.update_flags: s.wr(R(0), E('raw', f'{i.mnemonic[:4]}({val(2).render()}, {ops[1].imm})')); return False
        if i.mnemonic in ('pkhbt', 'pkhtb'):
            lo, hi = (s.rd(R(1)), val(2)) if i.mnemonic == 'pkhbt' else (val(2), s.rd(R(1))); s.wr(R(0), O('|', O('&', lo, C(0xffff)), O('&', hi, C(0xffff0000)))); return False
        if n == ARM_INS_PLD: return False
        if n == ARM_INS_CLZ: s.wr(R(0), O('clz', s.rd(R(1)))); return False
        if n == ARM_INS_NOP or i.mnemonic.startswith('nop'): return False
        if n == ARM_INS_SVC:
            f = {0x23: ('os_close', 1), 0x14: ('os_unlock', 1), 0x18: ('os_signal', 2), 0x19: ('os_clear', 1), 0x0c: ('os_set_priority', 2)}.get(ops[0].imm); t = s.temp('u64' if ops[0].imm == 0x28 else 'u32')
            if ops[0].imm == 0x28: s.emit(f'{t} = os_ticks();', t); s.wr(0, E('raw', f'(u32){t}')); s.wr(1, E('raw', f'(u32)({t} >> 32)'))
            elif ops[0].imm == 0x18: s.emit(f'{t} = os_signal({s.rd(0).render()});', t); s.wr(0, T(t))
            elif f: s.emit(f'{t} = {f[0]}({", ".join(s.rd(k).render() for k in range(f[1]))});', t); s.wr(0, T(t))
            else: s.emit(f'/* svc 0x{ops[0].imm:x} */', None, False); fn.warn.append(f'{s.addr:06x} unsupported system call 0x{ops[0].imm:x}')
            return False
        if n == ARM_INS_MRC and 'c13, c0, #3' in i.op_str: s.wr(REGN[ops[2].reg], E('raw', 'os_tls()')); return False
        if n == ARM_INS_MCR and ', c7, ' in i.op_str or i.mnemonic.startswith(('clrex', 'vmsr')): return False      # (memory barriers; the rounding mode the game sets is the PC's)
        mx = re.match(r'(ldr|str)ex(b|h)?', i.mnemonic)                              # atomic: one game thread runs at a time
        if mx:
            ty = {'b': 'u8', 'h': 'u16'}.get(mx.group(2), 'u32')
            if mx.group(1) == 'ldr': s.wr(R(0), s.ld(ty, s.memaddr(i, ops[1])))
            else: s.emit(f'*G<{ty}>({s.memaddr(i, ops[2]).render()}) = {s.rd(R(1)).render()};'); s.wr(R(0), C(0))
            return False
        if n == ARM_INS_REV: s.wr(R(0), E('raw', f'bswap32({s.rd(R(1)).render()})')); return False
        if n in (ARM_INS_UMLAL, ARM_INS_SMLAL):
            lo, hi, a, b = R(0), R(1), s.rd(R(2)), s.rd(R(3)); t = s.temp('u64'); sg = n == ARM_INS_SMLAL
            s.emit(f'{t} = (((u64){s.rd(hi).render(False)} << 32) | {s.rd(lo).render(False)}) + ' + ('(u64)((s64)(s32)%s * (s32)%s);' if sg else '(u64)%s * %s;') % (a.render(False), b.render(False)), t, False)
            s.wr(lo, E('raw', f'(u32){t}')); s.wr(hi, E('raw', f'(u32)({t} >> 32)')); return False
        mm = re.match(r'(smul|smla)(b|t)(b|t)$', i.mnemonic)
        if mm:
            def half(r, top): return f'(s32)(s16)({s.rd(r).render(False)}' + (' >> 16)' if top else ')')
            e = f'{half(R(1), mm.group(2) == "t")} * {half(R(2), mm.group(3) == "t")}'
            if mm.group(1) == 'smla': e += f' + (s32){s.rd(R(3)).render(False)}'
            s.wr(R(0), E('raw', f'(u32)({e})')); return False
        # ---------------- loads and stores
        ld = {ARM_INS_LDR: 'u32', ARM_INS_LDRB: 'u8', ARM_INS_LDRH: 'u16', ARM_INS_LDRSB: 's8', ARM_INS_LDRSH: 's16'}
        st = {ARM_INS_STR: 'u32', ARM_INS_STRB: 'u8', ARM_INS_STRH: 'u16'}
        if n in ld or n in st:
            rt = R(0); mem = ops[1]; base = REGN.get(mem.mem.base); step = sp_step(i)
            if step is not None and rt == 15: return s.do_return()
            if step is not None and rt > 3 and rt != 12: return False                 # saves or restores a register the caller owns
            if base == 15 and n == ARM_INS_LDR and not mem.mem.index:                # literal pool
                lit = word(fn.code, s.addr + 8 + mem.mem.disp); 
                if rt == 15: return s.jump_reg(C(lit))
                s.wr(rt, C(lit)); return False
            if base == 15 and n == ARM_INS_LDR and mem.mem.index and rt == 15: return s.jump_table(i)
            if i.post_index or (i.writeback and len(ops) > 2) and not mem.mem.disp and not mem.mem.index and len(ops) > 2:
                off = s.opval(ops[2]); neg = ops[2].subtracted
                addr = s.rd(base); newb = simp('-' if neg else '+', addr, off)
            else:
                addr = s.memaddr(i, mem); newb = addr
            if n in ld:
                v = s.ld(ld[n], addr)
                if rt == 15: return s.jump_reg(v)
                s.wr(rt, v)
            else:
                v = s.rd(rt)
                if rt == 15: v = C(s.addr + 12)
                s.emit(f'*G<{st[n]}>({addr.render()}) = {v.render()}{"" if st[n] == "u32" else ""};')
                if n == ARM_INS_STR:
                    off = 0 if (addr.k == 't' and addr.a == 'fr') else (addr.args[1].a if addr.k == 'op' and addr.a == '+' and addr.args[0].k == 't' and addr.args[0].a == 'fr' and addr.args[1].k == 'c' else None)
                    if off is not None: fn.stk[off] = v
            if i.writeback and base == 13 and step is None: fn.warn.append(f'{s.addr:06x} unsupported stack pointer write-back')
            if i.writeback and base not in (13, 15): s.wr(base, newb)
            return False
        if n in (ARM_INS_LDRD, ARM_INS_STRD):
            rt = R(0); base = REGN.get(ops[2].mem.base)
            if len(ops) > 3:                                                        # post-indexed: [base], #n
                addr = s.rd(base); newb = simp('-' if ops[3].subtracted else '+', addr, s.opval(ops[3]))
            else: addr = newb = s.memaddr(i, ops[2])
            if n == ARM_INS_LDRD: s.wr(rt, s.ld('u32', addr)); s.wr(rt + 1, s.ld('u32', simp('+', addr, C(4))))
            else:
                s.emit(f'*G<u32>({addr.render()}) = {s.rd(rt).render()};'); s.emit(f'*G<u32>({simp("+", addr, C(4)).render()}) = {s.rd(rt + 1).render()};')
                off = 0 if (addr.k == 't' and addr.a == 'fr') else (addr.args[1].a if addr.k == 'op' and addr.a == '+' and addr.args[0].k == 't' and addr.args[0].a == 'fr' and addr.args[1].k == 'c' else None)
                if off is not None: fn.stk[off] = fn.stk[off + 4] = 1
            if i.writeback or i.post_index:
                if base == 13 and sp_step(i) is None: fn.warn.append(f'{s.addr:06x} unsupported stack pointer write-back')
                if n == ARM_INS_LDRD and base in (rt, rt + 1): fn.warn.append(f'{s.addr:06x} unsupported ldrd write-back')
                if base != 13: s.wr(base, newb)
            return False
        if n in (ARM_INS_PUSH, ARM_INS_POP):
            regs = [REGN.get(o.reg) for o in ops]
            d = fn.spd.get(s.addr, 0)
            if n == ARM_INS_PUSH:
                new = d - 4 * len(regs)
                for k, r in enumerate(sorted(regs)):
                    if r <= 3 and not (r == 3 and padding_push(i.mnemonic, i.op_str)): s.emit(f'*G<u32>(fr + {fn.frame_size + new + 4 * k}) = {s.rd(r).render()};')
                return False
            if 15 in regs: return s.do_return()
            for k, r in enumerate(sorted(regs)):
                if r <= 3 and not (r == 3 and padding_push(i.mnemonic, i.op_str)): s.wr(r, s.ld('u32', C_fr(fn.frame_size + d + 4 * k)))
            return False
        if n in (ARM_INS_STM, ARM_INS_LDM, ARM_INS_STMDB, ARM_INS_LDMDB, ARM_INS_STMIB, ARM_INS_LDMIB, ARM_INS_STMDA, ARM_INS_LDMDA):
            base = R(0); regs = [REGN.get(o.reg) for o in ops[1:]]
            before = n in (ARM_INS_STMDB, ARM_INS_LDMDB, ARM_INS_STMIB, ARM_INS_LDMIB); down = n in (ARM_INS_STMDB, ARM_INS_LDMDB, ARM_INS_STMDA, ARM_INS_LDMDA)
            b0 = s.rd(base); cnt = len(regs)
            start = (-4 * cnt + (0 if before else 4)) if down else (4 if before else 0)
            if down and not before: start = -4 * cnt + 4
            if down and before: start = -4 * cnt
            if 15 in regs and n in (ARM_INS_LDM, ARM_INS_LDMDB): 
                return s.do_return()
            for k, r in enumerate(sorted(regs)):
                ad = simp('+', b0, C(start + 4 * k))
                if n in (ARM_INS_STM, ARM_INS_STMIB) and base == 13: fn.stk[fn.frame_size + fn.spd.get(s.addr, 0) + start + 4 * k] = 1
                if n in (ARM_INS_STM, ARM_INS_STMDB, ARM_INS_STMIB, ARM_INS_STMDA): s.emit(f'*G<u32>({ad.render()}) = {s.rd(r).render()};')
                else: s.wr(r, s.ld('u32', ad))
            if i.writeback: s.wr(base, simp('+', b0, C(-4 * cnt if down else 4 * cnt)))
            return False
        # ---------------- branches
        if n in (ARM_INS_B,):
            t = ops[0].imm
            return s.branch(t, i)
        if n == ARM_INS_BL:
            t = ops[0].imm; s.do_call(t, i); return False
        if n == ARM_INS_BLX:
            if ops[0].type == ARM_OP_IMM: s.do_call(ops[0].imm, i); return False
            s.do_call(None, i, indirect=s.rd(R(0))); return False
        if n == ARM_INS_BX:
            if ops[0].reg == ARM_REG_LR: return s.do_return()
            if lr_call(fn.insns, s.addr): s.do_call(None, i, indirect=s.rd(R(0))); return False
            return s.jump_reg(s.rd(R(0)))
        # ---------------- VFP
        r = s.vfp(i)
        if r is not None: return r
        s.emit(f'/* unsupported: {i.mnemonic} {i.op_str} */', None, False)
        fn.warn.append(f'{s.addr:06x} unsupported {i.mnemonic} {i.op_str}')
        return False

    def do_return(s):
        fn = s.fn; s.in_args = True; v = s.rf(0) if fn.returns_float else s.peek0(); s.in_args = False; more = []
        for x in XREGS:
            if not fn.full or x not in fn.extra or x == ('s0' if fn.returns_float else 'r0'): continue
            key = (x[0], int(x[1:]))
            if key in s.lazy: s.materialize(key)
            e = s.env.get(key, E(key[0], key[1], ty='f' if key[0] == 's' else 'u'))
            if key not in s.env: s.entry_reads.add(key)
            if not (e.k == 'raw' and 'clobbered' in e.a): more.append(f'xr.{x} = {e.render()}')
        if fn.full and fn.returns_float and fn.start in stored_addresses(fn.game): v = E('raw', f'(xr.s0 = {v.render()})', ty='f')      # (whoever calls it through a pointer finds the result there)
        if more: v = E('raw', f'({", ".join(more + [v.render()])})', ty=v.ty)
        s.exit = ('ret', v, s.cond); return True
    def peek0(s):
        v = s.rd(0); return C(0) if v.k == 'raw' and 'clobbered' in v.a else v
    def jump_reg(s, e):
        if is_return(s.fn.insns[s.addr]): return s.do_return()                  # (mov pc, lr)
        s.exit = ('jreg', e, s.cond); return True
    def jump_table(s, i):
        s.exit = ('table', s.addr, s.cond); return True
    def branch(s, t, i):
        if t not in s.fn.insns: return s.tail(t)
        if s.cond is None:
            s.exit = ('goto', t); return True
        s.exit = ('cond', s.cond, t); return True

    def vfp_double(s, i, n, ops, mn):
        def dv(k):
            if ops[k].type != ARM_OP_REG: return E('raw', repr(float(ops[k].fp if ops[k].type == ARM_OP_FP else 0)), ty='d')
            return s.rfd(DREG[ops[k].reg]) if ops[k].reg in DREG else None
        if any(o.type == ARM_OP_REG and o.reg not in DREG and o.reg not in SREG for o in ops): return None
        d = DREG.get(ops[0].reg)
        if n in (ARM_INS_VCVT, ARM_INS_VCVTR):
            m = re.match(r'vcvtr?(?:eq|ne|hs|lo|mi|pl|vs|vc|hi|ls|ge|lt|gt|le)?\.([a-z0-9]+)\.([a-z0-9]+)$', mn)
            if not m or n == ARM_INS_VCVTR: return None                          # (rounds instead of cutting off)
            dst, src = m.groups()
            if dst == 'f64' and src in ('f32', 's32', 'u32'):
                x = s.rf(SREG[ops[1].reg]); s.wfd(d, O('d_f', x, ty='d') if src == 'f32' else O('d_s' if src == 's32' else 'd_u', f2u(x), ty='d')); return False
            if src == 'f64' and dst == 'f32': s.wf(SREG[ops[0].reg], O('f_d', dv(1), ty='f')); return False
            if src == 'f64' and dst in ('s32', 'u32'): s.wf(SREG[ops[0].reg], u2f(O('dtos' if dst == 's32' else 'dtou', dv(1)))); return False
            return None
        if n in (ARM_INS_VCMP, ARM_INS_VCMPE):                                   # -1, 0, 1 or not a number: compared with 0 it gives the same answers
            c = s.name(O('dcmp', dv(0), dv(1), ty='f')); new = ('fcmp', c, F(0.0)); old = s.ffl
            s.ffl_cond = s.cond.render() if s.cond is not None and old is None else None
            s.ffl = new if s.cond is None or old is None else ('either', s.cond, (new, old)); return False
        bin_ = {ARM_INS_VADD: '+', ARM_INS_VSUB: '-', ARM_INS_VMUL: '*', ARM_INS_VDIV: '/'}
        if n in bin_: s.wfd(d, O(bin_[n], dv(1), dv(2), ty='d')); return False
        if n == ARM_INS_VMLA: s.wfd(d, O('+', dv(0), O('*', dv(1), dv(2), ty='d'), ty='d')); return False
        if n == ARM_INS_VMLS: s.wfd(d, O('-', dv(0), O('*', dv(1), dv(2), ty='d'), ty='d')); return False
        if n == ARM_INS_VSQRT: s.wfd(d, O('dsqrt', dv(1), ty='d')); return False
        if n == ARM_INS_VABS: s.wfd(d, O('dabs', dv(1), ty='d')); return False
        if n == ARM_INS_VNEG: s.wfd(d, O('fneg', dv(1), ty='d')); return False
        if n == ARM_INS_VMOV and len(ops) == 2 and ops[1].type == ARM_OP_FP: s.wfd(d, dv(1)); return False
        return None

    def vfp(s, i):
        n = i.id; ops = i.operands; mn = i.mnemonic
        def S(k):
            r = ops[k].reg
            if r in SREG: return SREG[r]
            if r in DREG: return None
            return None
        def fv(k):
            if ops[k].type == ARM_OP_FP: return F(ops[k].fp)
            if ops[k].type == ARM_OP_IMM: return F(0.0)
            x = S(k)
            return s.rf(x) if x is not None else E('raw', f'/*double {i.reg_name(ops[k].reg)}*/0.0f', ty='f')
        if n in (ARM_INS_VLDR, ARM_INS_VSTR) and ops[0].reg in DREG and DREG[ops[0].reg] < 16:                # two words
            q = 2 * DREG[ops[0].reg]; base = REGN.get(ops[1].mem.base)
            for k in range(2):
                if n == ARM_INS_VLDR: s.wf(q + k, u2f(C(word(s.fn.code, ((s.addr + 8) & ~3) + ops[1].mem.disp + 4 * k))) if base == 15 else u2f(s.ld('u32', simp('+', s.memaddr(i, ops[1]), C(4 * k)))))
                else: s.emit(f'*G<u32>({simp("+", s.memaddr(i, ops[1]), C(4 * k)).render()}) = {f2u(s.rf(q + k)).render()};')
            return False
        if n == ARM_INS_VMOV and len(ops) == 2 and ops[0].reg in DREG and ops[1].type == ARM_OP_REG and ops[1].reg in DREG:
            a, b = 2 * DREG[ops[0].reg], 2 * DREG[ops[1].reg]; x, y = s.rf(b), s.rf(b + 1); s.wf(a, x); s.wf(a + 1, y); return False
        if len(ops) == 3 and n == ARM_INS_VMOV and all(o.type == ARM_OP_REG for o in ops) and (ops[0].reg in DREG or ops[2].reg in DREG):      # two whole registers <-> one double
            if ops[0].reg in DREG:
                q = 2 * DREG[ops[0].reg]; x, y = s.rd(REGN[ops[1].reg]), s.rd(REGN[ops[2].reg]); s.wf(q, u2f(x)); s.wf(q + 1, u2f(y)); return False
            q = 2 * DREG[ops[2].reg]; x, y = f2u(s.rf(q)), f2u(s.rf(q + 1)); s.wr(REGN[ops[0].reg], x); s.wr(REGN[ops[1].reg], y); return False
        if '.f64' in mn and n != ARM_INS_VLDR and n != ARM_INS_VSTR:
            got = s.vfp_double(i, n, ops, mn)
            if got is not None: return got
        if mn.startswith(('vldm', 'vstm')) and all(o.type == ARM_OP_REG for o in ops) and all(o.reg in DREG for o in ops[1:]) and mn[4:6] != 'db':
            base = s.rd(REGN[ops[0].reg])
            for k, (q, h) in enumerate((DREG[o.reg], h) for o in ops[1:] for h in range(2)):
                ad = simp('+', base, C(4 * k))
                if mn.startswith('vldm'): s.wf(2 * q + h, u2f(s.ld('u32', ad)))
                else: s.emit(f'*G<u32>({ad.render()}) = {f2u(s.rf(2 * q + h)).render()};')
            if i.writeback: s.wr(REGN[ops[0].reg], simp('+', base, C(8 * (len(ops) - 1))))
            return False
        if n in (ARM_INS_VLDR, ARM_INS_VSTR):
            if ops[0].reg not in SREG: return None
            fd = SREG[ops[0].reg]; mem = ops[1]
            if REGN.get(mem.mem.base) == 15:
                lit = word(s.fn.code, s.addr + 8 + mem.mem.disp); 
                v = struct.unpack('<f', struct.pack('<I', lit))[0]
                if n == ARM_INS_VLDR:
                    s.wf(fd, E('raw', f'{repr(v)}f' if v == v and abs(v) != float('inf') else f'u2f(0x{lit:x})', ty='f') if lit not in (0,) else F(0.0)); return False
            addr = s.memaddr(i, mem)
            if n == ARM_INS_VLDR:
                tn = s.temp('float'); s.emit(f'{tn} = *G<float>({addr.render()});', tn); s.wf(fd, T(tn, 'f'))
            else: s.emit(f'*G<float>({addr.render()}) = {s.rf(fd).render()};')
            return False
        if n == ARM_INS_VMOV:
            a, b = ops[0], ops[1]
            if a.type == ARM_OP_REG and a.reg in SREG and (b.type == ARM_OP_REG and b.reg in SREG or b.type in (ARM_OP_FP, ARM_OP_IMM)):
                s.wf(SREG[a.reg], fv(1)); return False
            if a.type == ARM_OP_REG and a.reg in REGN and b.type == ARM_OP_REG and b.reg in SREG:       # vmov rd, sn
                s.wr(REGN[a.reg], f2u(s.rf(SREG[b.reg]))); return False
            if a.type == ARM_OP_REG and a.reg in SREG and b.type == ARM_OP_REG and b.reg in REGN:       # vmov sn, rd
                s.wf(SREG[a.reg], u2f(s.rd(REGN[b.reg]))); return False
            return None
        bin_ = {ARM_INS_VADD: '+', ARM_INS_VSUB: '-', ARM_INS_VMUL: '*', ARM_INS_VDIV: '/'}
        if n in bin_ and ops[0].reg in SREG:
            s.wf(SREG[ops[0].reg], O(bin_[n], fv(1), fv(2), ty='f')); return False
        if n == ARM_INS_VNMUL and ops[0].reg in SREG: s.wf(SREG[ops[0].reg], O('fneg', O('*', fv(1), fv(2), ty='f'), ty='f')); return False
        if n in (ARM_INS_VMLA, ARM_INS_VMLS, ARM_INS_VNMLA, ARM_INS_VNMLS) and ops[0].reg in SREG:
            f = {ARM_INS_VMLA: 'fma', ARM_INS_VMLS: 'fms', ARM_INS_VNMLA: 'fnma', ARM_INS_VNMLS: 'fnms'}[n]
            s.wf(SREG[ops[0].reg], O(f, fv(0), fv(1), fv(2), ty='f')); return False
        if n == ARM_INS_VSQRT and ops[0].reg in SREG: s.wf(SREG[ops[0].reg], O('fsqrt', fv(1), ty='f')); return False
        if n == ARM_INS_VABS and ops[0].reg in SREG: s.wf(SREG[ops[0].reg], O('fabs', fv(1), ty='f')); return False
        if n == ARM_INS_VNEG and ops[0].reg in SREG: s.wf(SREG[ops[0].reg], O('fneg', fv(1), ty='f')); return False
        if n in (ARM_INS_VCMP, ARM_INS_VCMPE):                                   # sets the float status flags; they reach the condition flags with the next vmrs
            new = ('fcmp', fv(0), fv(1)); old = s.ffl
            s.ffl_cond = s.cond.render() if s.cond is not None and old is None else None
            s.ffl = new if s.cond is None or old is None else ('either', s.cond, (new, old)); return False
        if mn.startswith('vmrs'):
            if s.ffl is None or 'apsr' not in i.op_str: s.fn.warn.append(f'{s.addr:06x} unsupported vmrs'); return False
            if s.ffl_cond is not None and (s.cond is None or s.cond.render() != s.ffl_cond): s.fn.warn.append(f'{s.addr:06x} unsupported conditional float compare')
            s.fl = s.ffl; return False
        if n == ARM_INS_VCVT or n == ARM_INS_VCVTR:
            m = re.match(r'vcvtr?(?:[a-z]*)\.([a-z0-9]+)\.([a-z0-9]+)', mn)
            if not m or ops[0].reg not in SREG or ops[1].reg not in SREG: return None
            dst, src = m.group(1), m.group(2); d = SREG[ops[0].reg]; x = s.rf(SREG[ops[1].reg])
            if dst == 'f32' and src in ('s32', 'u32'): s.wf(d, O('cvt_f_s' if src == 's32' else 'cvt_f_u', f2u(x), ty='f')); return False
            if dst in ('s32', 'u32') and src == 'f32': s.wf(d, u2f(O('cvt_s_f' if dst == 's32' else 'cvt_u_f', x))); return False
            return None
        if n == ARM_INS_VPUSH:                                                   # s0-s7: arguments put where the function has their address (or just room on the stack); s16 and up: saved registers
            regs = [r for o in ops for r in ((SREG[o.reg],) if o.reg in SREG else (2 * DREG[o.reg], 2 * DREG[o.reg] + 1))]; at = s.fn.frame_size + s.fn.spd.get(s.addr, 0) - 4 * len(regs)
            for k, r in enumerate(regs):
                if r < 8: s.emit(f'*G<float>(fr + {at + 4 * k}) = {s.rf(r).render()};')
            return False
        if n == ARM_INS_VPOP: return False
        if mn.startswith(('vldm', 'vstm')) and all(o.type == ARM_OP_REG for o in ops) and all(o.reg in SREG for o in ops[1:]):
            base = s.rd(REGN[ops[0].reg]); load = mn.startswith('vldm')
            for k, o in enumerate(ops[1:]):
                ad = simp('+', base, C(4 * k))
                if load:
                    tn = s.temp('float'); s.emit(f'{tn} = *G<float>({ad.render()});', tn); s.wf(SREG[o.reg], T(tn, 'f'))
                else: s.emit(f'*G<float>({ad.render()}) = {s.rf(SREG[o.reg]).render()};')
            if i.writeback: s.wr(REGN[ops[0].reg], simp('+', base, C(4 * (len(ops) - 1))))
            return False
        return None

# ------------------------------------------------------------------ vcall recognition, per-function driver
def _match_vcall(self, e):
    """t = *(u32*)(vt + 4*slot); vt = *(u32*)obj  ->  (obj, slot)"""
    if e.k != 't' or e.a not in self.tdefs: return None
    a = self.tdefs[e.a]; slot = 0
    if a.k == 'op' and a.a == '+' and a.args[1].k == 'c' and a.args[1].a % 4 == 0: slot = a.args[1].a // 4; a = a.args[0]
    if a.k == 't' and a.a in self.tdefs:
        obj = self.tdefs[a.a]
        return obj, slot
    return None
Func.match_vcall = _match_vcall

def lift_function(fn, pass_params):
    fn.multi = set(); lifts = _lift_function(fn, pass_params)
    trouble = {int(w[:6], 16) for w in fn.warn if 'flags from more than one' in w} | {a for a in fn.order if any('flags of an earlier block' in x.text for x in fn.blocks[a].lift.st) or fn.blocks[a].lift.fl0_missing}
    if trouble: fn.multi = trouble; lifts = _lift_function(fn, pass_params)
    return lifts
def _lift_function(fn, pass_params):
    fn.nparams = pass_params; fn.tdefs = {}; fn.temps = []; fn.ntemp = 0; fn.warn = []; fn.stk = {}
    fn.scan_sp(); fn.build_blocks()
    if getattr(fn, 'nosize', False): fn.warn.append('unsupported: size of a jump table unknown')
    order = fn.order; blocks = fn.blocks; lifts = {}
    for k, a in enumerate(order):
        b = blocks[a]
        fl_in = None
        if k > 0:
            pb = blocks[order[k - 1]]
            if pb.addrs[-1] + 4 == a and pb.fall and pb.fl_out is not None: fl_in = ('inherit', pb)
        fl0 = None
        if fl_in:
            pb = fl_in[1]; nm = f'fl_{pb.start:x}'; kind, x, y = pb.fl_out
            if kind in ('either', 'named'):
                def want(n, pb=pb, nm=nm):
                    if n not in pb.fl_named: pb.fl_named[n] = cond_named(n, pb.fl_out)
                    return T(f'{nm}_{n}')
                fl0 = ('named', want, None)
            else: fl0 = (kind, T(nm + 'a'), T(nm + 'b') if y is not None else None)
            pb.fl_used_by.append(b)
        b.wants = {}; b.msave = []
        if a in fn.multi:
            def wantm(n, b=b, a=a): b.wants[n] = 1; return T(f'fc_{a:x}_{n}')
            fl0 = ('named', wantm, None)
        b.fl_named = {}; L = Lift(fn, b, fl0); L.run(); lifts[a] = L; b.fl0 = fl0
        b.lift = L; b.fl_out = L.fl; b.fall = L.exit is None or (L.exit[0] == 'cond') or (L.exit[0] in ('ret', 'jreg', 'table') and L.exit[-1] is not None)
        b.fl_used_by = getattr(b, 'fl_used_by', [])
    # inherited flags are only those of the block right before: wrong if the block is also reached by a branch
    preds = collections.defaultdict(set)
    for k, a in enumerate(order):
        ex = blocks[a].lift.exit; nxt = order[k + 1] if k + 1 < len(order) else None
        ts = [nxt] if ex is None else [ex[1]] if ex[0] == 'goto' else [ex[2], nxt] if ex[0] == 'cond' else list(fn.jt[ex[1]][1]) + [nxt] if ex[0] == 'table' else [nxt] if ex[-1] is not None else []
        for t in ts: preds[t].add(a)
    todo = [(a, n) for a in fn.multi if a in blocks for n in blocks[a].wants]; done = set()
    while todo:
        a, n = todo.pop()
        if (a, n) in done: continue
        done.add((a, n)); fn.temps.append(('bool', f'fc_{a:x}_{n}'))
        for p in preds[a]:
            before = {x: set(blocks[x].wants) for x in fn.multi if x in blocks}; e = cond_named(n, blocks[p].fl_out)
            if 'unsupported' in e.render(): fn.warn.append(f'{p:06x} unsupported: flags of an earlier block')
            blocks[p].msave.append((f'fc_{a:x}_{n}', e)); todo += [(x, q) for x in before for q in set(blocks[x].wants) - before[x]]
    needs = False                                                  # does the next block need the flags this one hands on?
    for k in range(len(order) - 1, -1, -1):
        b = blocks[order[k]]; needs = b.fl0 is not None and (b.lift.fl0_used or (needs and _holds(b.fl_out, b.fl0)))
        if b.start in fn.multi: needs = False
        if needs and preds[order[k]] - {order[k - 1]}: fn.warn.append(f'{order[k]:06x} unsupported: flags from more than one predecessor')
    return lifts

def _holds(fl, fl0):
    return fl is fl0 or (fl is not None and fl[0] == 'either' and any(_holds(x, fl0) for x in fl[2]))

def _prep_blocks(fn):
    for a, b in fn.blocks.items():
        if not hasattr(b, 'fl_used_by'): b.fl_used_by = []
Func.prep = _prep_blocks

def block_text(fn, b, wanted_flags):
    L = b.lift; out = [St(x.text, x.tdef) for x in L.st]
    ex = L.exit
    # write the registers back so the next block sees them as variables
    def writeback():
        assign = []
        for (k, n), e in L.env.items():
            if (k == 'r' and n in (13, 15)) : continue
            if e.k == k and e.a == n: continue
            if e.k == 'raw' and 'clobbered' in e.a:
                if k == 's' or n == 12: continue
                e = C(0)
            assign.append((('r%d' if k == 'r' else 'f%d') % n, e, k, n))
        if not assign: return []
        def refs(e):
            r = e.entry_regs(set()); return {('r%d' if k == 'r' else 'f%d') % n for k, n in r}
        pend = list(assign); res = []
        while pend:
            names = {a[0] for a in pend}
            ready = [a for a in pend if not any(a[0] in refs(o[1]) for o in pend if o is not a)]
            if ready:
                for nm, e, k, n in ready: res.append(St(f'{nm} = {e.render()};'))
                pend = [a for a in pend if a not in ready]; continue
            nm, e, k, n = pend[0]                                       # a cycle: break it with a temp
            sv = f'sv_{b.start:x}_{nm}'; fn.temps.append(('float' if k == 's' else 'u32', sv))
            res.append(St(f'{sv} = {e.render()};')); pend = pend[1:] + [(nm, E('raw', sv), k, n)]
        return res
    # flags a later block inherits are saved before the branch
    flagsave = []
    if b.fl_out is not None and b in wanted_flags:
        kind, x, y = b.fl_out; nm = f'fl_{b.start:x}'
        if kind in ('either', 'named'):
            for n, e in b.fl_named.items(): flagsave.append(St(f'{nm}_{n} = {e.render()};')); fn.temps.append(('bool', f'{nm}_{n}'))
        else: flagsave.append(St(f'{nm}a = {x.render()};'))
        if y is not None and kind not in ('either', 'named'): flagsave.append(St(f'{nm}b = {y.render()};'))
    own = f'fc_{b.start:x}_'; late = []                            # a block that is its own successor: its results still need the old flags, so the new ones are set last
    for nm_, e_ in b.msave:
        if nm_.startswith(own): fn.temps.append(('bool', 'n' + nm_)); flagsave.append(St(f'n{nm_} = {e_.render()};')); late.append(St(f'{nm_} = n{nm_};'))
        else: flagsave.append(St(f'{nm_} = {e_.render()};'))
    if late: writeback0 = writeback; writeback = lambda: writeback0() + late
    term = ('fall',)
    if ex is None: out += flagsave + writeback()
    elif ex[0] == 'goto':
        out += flagsave + writeback(); term = ('goto', ex[1])
    elif ex[0] == 'cond':
        c = ex[1]; refs = {('r%d' if k == 'r' else 'f%d') % n for k, n in c.entry_regs(set())}
        wb = writeback(); wbn = ' '.join(x.text for x in wb)
        if any(re.search(r'\b%s = ' % r, wbn) for r in refs) or (late and own in c.render()):
            out.append(St(f'cnd_{b.start:x} = {c.render()};')); ctext = f'cnd_{b.start:x}'; fn.temps.append(('bool', ctext))
        else: ctext = c.render()
        out += flagsave + wb; term = ('cond', ctext, ex[2], c)
    elif ex[0] == 'ret':
        v = ex[1]
        if ex[2] is None: out += flagsave; term = ('ret', v.render(), None)
        else:
            c = ex[2]; out += flagsave; out.append(St(f'if ({c.render()}) return {v.render()};')); out += writeback()
    elif ex[0] == 'jreg':
        vc = fn.match_vcall(ex[1]) if ex[1].k == 't' else None
        a0 = fn.blocks[b.start].addrs[-1]
        if fn.spd.get(a0, 0) != 0: fn.warn.append('unsupported: computed jump with a stack frame')
        fl = {n for n in L.fwritten | floats_at(fn, a0) if n < 8 and not ('clobbered' in L.rf(n).render())}
        if fn.mine[1] and fn.start != 0x1d7114: fn.warn.append('unsupported: computed tail call with stack arguments')
        av = [L.env.get(('r', n), E('r', n)) for n in range(0, 4 if fn.full else max(1, fn.nparams))]
        av = [C(0) if x.k == 'raw' and 'clobbered' in x.a else C(0) if q and (x is ex[1] or (x.k == ex[1].k and x.a == ex[1].a)) else x for q, x in enumerate(av)]
        if vc is not None and av[0].render() != vc[0].render(): vc = None
        args = [x.render() for x in av]
        if fl:
            args += ['0'] * (4 - len(args))
            for nm in sig_names(fl, 0, 4)[4:]: args.append(L.rf(int(nm[1:])).render() if nm[0] == 'f' and int(nm[1:]) in fl else '0.0f' if nm[0] == 'f' else '0')
        X = 'x' if fl else ''
        text = f'vcall{X}({vc[0].render()}, {vc[1]}' + ''.join(', ' + a for a in args[1:]) + ')' if vc is not None else f'fcall{X}({ex[1].render()}' + ''.join(', ' + a for a in args) + ')'
        if fn.returns_float: text = f'({text}, xr.s0)'
        out += flagsave
        if ex[2] is None: term = ('ret', text, None)
        else: out.append(St(f'if ({ex[2].render()}) return {text};')); out += writeback()
    elif ex[0] == 'table':
        a = ex[1]; i = fn.insns[a]; m = i.operands[1]; idx = L.env.get(('r', REGN[m.mem.index]), E('r', REGN[m.mem.index])).render(); wb = writeback()
        if any(re.search(r'\b%s\b' % re.match(r'(\w+) = ', x.text).group(1), idx) for x in wb):
            fn.temps.append(('u32', f'ix_{b.start:x}')); out.append(St(f'ix_{b.start:x} = {idx};')); idx = f'ix_{b.start:x}'
        if ex[2] is not None and ex[2].render() != f'{idx} <= {len(fn.jt[a][1]) - 1}': pass
        out += flagsave + wb
        term = ('table', idx, fn.jt[a][1])
    return out, term

class Emitter:
    def __init__(s, fn):
        s.fn = fn; s.order = fn.order; s.idx = {a: i for i, a in enumerate(fn.order)}; s.lines = []; s.preds = collections.defaultdict(set)
        s.bt = {}
        wanted = set()
        for a in s.order:
            b = fn.blocks[a]
            for c in b.fl_used_by: wanted.add(b)
        for a in s.order:
            s.bt[a] = block_text(fn, fn.blocks[a], wanted)
        # drop the flag save for blocks whose inherited names are not used anywhere else
        def usedtext(skip):
            return '\n'.join(x.text for a in s.order for x in s.bt[a][0] if not x.text.startswith(skip)) + '\n'.join(str(s.bt[a][1][1:3]) for a in s.order)
        for a in s.order:
            b = fn.blocks[a]; nm = f'fl_{b.start:x}'
            u = usedtext((nm + 'a = ', nm + 'b = '))
            keepa = re.search(r'\b%sa\b' % nm, u); keepb = re.search(r'\b%sb\b' % nm, u)
            s.bt[a] = ([x for x in s.bt[a][0] if not ((x.text.startswith(nm + 'a = ') and not keepa) or (x.text.startswith(nm + 'b = ') and not keepb))], s.bt[a][1])
        for k, a in enumerate(s.order):
            term = s.bt[a][1]; nxt = s.order[k + 1] if k + 1 < len(s.order) else None
            def link(t):
                if t in s.idx: s.preds[t].add(a)
            if term[0] == 'goto': link(term[1])
            elif term[0] == 'cond': link(term[2]); link(nxt) if nxt else None
            elif term[0] == 'table':
                for t in term[2]: link(t)
                link(nxt) if nxt else None
            elif term[0] in ('ret', 'jreg'):
                if term[2] is not None and nxt: link(nxt)
            elif term[0] == 'fall' and nxt: link(nxt)
        s.used = set()

    def closed(s, a, b, head_pred):
        """blocks s.order[a:b] are only entered from inside, except the head which is also entered from head_pred"""
        inside = {s.order[k] for k in range(a, b)}
        for k in range(a, b):
            ba = s.order[k]
            for p in s.preds[ba]:
                if p in inside: continue
                if k == a and p == head_pred: continue
                return False
        return True

    def w(s, ind, text): s.lines.append('    ' * ind + text)

    def gotos(s, t): s.used.add(t); return f'goto L_{t:x};'

    def region(s, lo, hi, ind, drop=None):
        i = lo
        while i < hi:
            a = s.order[i]; stm, term = s.bt[a]
            s.w(0, f'L_{a:x}:' if ind == 1 else '    ' * (ind - 1) + f'L_{a:x}:')
            for x in stm: s.w(ind, x.text)
            if term[0] == 'cond':
                t = term[2]; j = s.idx.get(t)
                if j is not None and i < j <= hi and s.closed(i + 1, j, a) and j > i + 1:
                    last = s.order[j - 1]; lt = s.bt[last][1]
                    cond_not = term[1] if False else None
                    nc = negate(term[3]).render() if isinstance(term[3], E) and term[1] == term[3].render() else f'!({term[1]})'
                    u = s.idx.get(lt[1]) if lt[0] == 'goto' else None
                    if u is not None and j < u <= hi and s.closed(j, u, a):
                        s.w(ind, f'if ({nc}) {{'); s.region(i + 1, j, ind + 1, drop=lt[1]); s.w(ind, '} else {'); s.region(j, u, ind + 1); s.w(ind, '}'); i = u; continue
                    s.w(ind, f'if ({nc}) {{'); s.region(i + 1, j, ind + 1); s.w(ind, '}'); i = j; continue
                s.w(ind, f'if ({term[1]}) {s.gotos(t)}')
            elif term[0] == 'goto':
                if term[1] != drop or i != hi - 1:                    # (only the last block runs on into the code after the else)
                    if term[1] == drop: s.fn.inner_jump = True
                    s.w(ind, s.gotos(term[1]))
            elif term[0] == 'ret':
                s.w(ind, f'return {term[1]};' if term[2] is None else f'if ({term[2]}) return {term[1]};')
            elif term[0] == 'jreg':
                s.w(ind, f'/* computed jump */ guest_jump({term[1]});' if term[2] is None else f'if ({term[2]}) guest_jump({term[1]});')
            elif term[0] == 'table':
                s.w(ind, f'switch ({term[1]}) {{')
                for k, t in enumerate(term[2]): s.w(ind + 1, f'case {k}: {s.gotos(t)}')
                s.w(ind, '}')
            i += 1

def draft(game, addr, name=None, structure=True, full=False):
    for k in range(6):
        txt, shared = _draft(game, addr, name, structure, full)
        if re.search(r"unsupported: (reads \[.*'s', |float inputs)", txt) and addr not in Func.no_results: Func.no_results.add(addr); continue      # it was a leftover, not an argument
        if not shared: break
        Func.absorb[addr] = Func.absorb.get(addr, set()) | shared
    return txt
def _draft(game, addr, name, structure, full):
    fn = Func(game, addr, name); fn.shared = set(); fn.full = full; fn.mine = inputs(game, addr)
    if not fn.insns: return f'// 0x{addr:06x} does not start with ARM code (data or Thumb): nothing to draft\n', None
    lifts = lift_function(fn, 0)
    # which of r0..r3 / s0.. are parameters: read before any write on some path
    defs_in = {a: None for a in fn.order}; defs_in[fn.order[0]] = set()
    changed = True
    while changed:
        changed = False
        for k, a in enumerate(fn.order):
            b = fn.blocks[a]; din = defs_in[a]
            if din is None: continue
            dout = din | b.lift.writes
            succ = []
            ex = b.lift.exit
            nxt = fn.order[k + 1] if k + 1 < len(fn.order) else None
            if ex is None: succ = [nxt]
            elif ex[0] == 'goto': succ = [ex[1]]
            elif ex[0] == 'cond': succ = [ex[2], nxt]
            elif ex[0] == 'table': succ = list(fn.jt[ex[1]][1]) + [nxt]
            else: succ = [nxt] if ex[-1] is not None else []
            for t in succ:
                if t is None or t not in defs_in: continue
                nv = dout if defs_in[t] is None else defs_in[t] & dout
                if nv != defs_in[t]: defs_in[t] = nv; changed = True
    params = set()
    for a in fn.order:
        b = fn.blocks[a]; din = defs_in[a] if defs_in[a] is not None else set()
        if ('r', 14) in b.lift.entry_reads and ('r', 14) not in din: fn.warn.append(f'{a:06x} unsupported: uses its return address')
        for r in (b.lift.entry_reads if full else b.lift.reads):
            if full and r[0] == 's' and r not in b.lift.hard and r[1] not in fn.mine[0]: continue               # only returned or handed on: a leftover
            if r not in din and ((r[0] == 'r' and r[1] <= 3) or r[0] == 's'): params.add(r)
    ints = sorted(n for k, n in params if k == 'r'); flts = sorted(n for k, n in params if k == 's')
    ni = (max(ints) + 1) if ints else 0
    fn.params = (ni, flts)
    lifts = lift_function(fn, 4 if full else ni)                       # second pass: calls to unknown functions now know how many arguments are live
    clob = {a: set() for a in fn.order}; changed = True
    def succs(k, a):
        ex = fn.blocks[a].lift.exit; nxt = fn.order[k + 1] if k + 1 < len(fn.order) else None
        if ex is None: r = [nxt]
        elif ex[0] == 'goto': r = [ex[1]]
        elif ex[0] == 'cond': r = [ex[2], nxt]
        elif ex[0] == 'table': r = list(fn.jt[ex[1]][1]) + [nxt]
        else: r = [nxt] if ex[-1] is not None else []
        return [t for t in r if t in clob]
    live = {a: set() for a in fn.order}; ch = True                     # registers read later on: those a call through a pointer leaves behind are fetched for them
    while ch:
        ch = False
        for k in range(len(fn.order) - 1, -1, -1):
            a = fn.order[k]; L = fn.blocks[a].lift; out_ = set().union(*[live[t] for t in succs(k, a)]); L.live_out = out_
            v = L.entry_reads | (out_ - L.writes)
            if v != live[a]: live[a] = v; ch = True
    for a in fn.order:
        L = fn.blocks[a].lift
        for key in list(L.lazy):
            if key in L.live_out: L.materialize(key)
    while changed:
        changed = False
        for k, a in enumerate(fn.order):
            L = fn.blocks[a].lift; o = set()
            for q in [('r', n) for n in (0, 1, 2, 3, 12, 14)] + [('s', n) for n in range(16)]:
                e = L.env.get(q)
                if e is None: o |= {q} & clob[a]
                elif e.k == 'raw' and 'clobbered' in e.a: o.add(q)
            for t in succs(k, a):
                if not o <= clob[t]: clob[t] |= o; changed = True
    for a in fn.order:
        bad = fn.blocks[a].lift.hard & clob[a]
        ex = fn.blocks[a].lift.exit
        if ex is not None and ex[0] == 'ret' and not fn.returns_float and ('r', 0) not in fn.blocks[a].lift.env: bad = bad - {('r', 0)}     # only returned: a void function
        if bad and fn.start not in (0x1fe3e0, 0x1a7788, 0x12b584, 0x1380fc, 0x2740b4, 0x2b25f4): fn.warn.append(f'{a:06x} unsupported: reads {sorted(bad)} after a call destroyed them')
    em = Emitter(fn)
    em.region(0, len(fn.order), 1)
    txt = em.lines
    # remove labels nobody jumps to
    keep = []
    for ln in txt:
        m = re.match(r'^\s*L_([0-9a-f]+):$', ln)
        if m and int(m.group(1), 16) not in em.used: continue
        keep.append(ln)
    body = '\n'.join(keep)
    for nmf in sorted(set(re.findall(r'\bfl_[0-9a-f]+[ab]\b', body))):       # a saved flag operand nothing reads
        if len(re.findall(r'\b%s\b' % nmf, body)) == 1: body = re.sub(r'(?m)^\s*%s = [^\n]*\n' % nmf, '', body)
    while True:                                                                # loads nothing uses (the function pointer of a recognised virtual call)
        nb = re.sub(r'(?m)^[ \t]*(t\d+) = \*G<\w+>\([^;\n]*\);\n', lambda m: m.group(0) if len(re.findall(r'\b%s\b' % m.group(1), body)) > 1 else '', body)
        if nb == body: break
        body = nb
    body = re.sub(r'(?m)^[ \t]*(?:if \([^\n]*\) \{ )?(t\d+) = xr\.\w+;(?: \})?\n', lambda m: m.group(0) if len(re.findall(r'\b%s\b' % m.group(1), body)) > 1 else '', body)
    # inline a temp used once, in the statement right after its definition
    lines = body.split('\n'); out = []; k = 0
    while k < len(lines):
        ln = lines[k]; m = re.match(r'^(\s*)(t\d+) = (\*G<\w+>\([^;]*\));$', ln)
        if m and k + 1 < len(lines) and len(re.findall(r'\b%s\b' % m.group(2), body)) == 2 and re.search(r'\b%s\b' % m.group(2), lines[k + 1]) and not lines[k + 1].lstrip().startswith(('L_', 'goto')):
            lines[k + 1] = re.sub(r'\b%s\b' % m.group(2), lambda _m: m.group(3), lines[k + 1], count=1); k += 1; continue
        out.append(ln); k += 1
    body = '\n'.join(out)
    for nmf in sorted(set(re.findall(r'\bfl_[0-9a-f]+[ab]\b', body))):
        if len(re.findall(r'\b%s\b' % nmf, body)) == 1: body = re.sub(r'(?m)^[ \t]*%s = [^\n]*\n' % nmf, '', body)
    # signature and declarations
    if full:
        flts = [n for n in flts if n < 16]                                  # (s16 and up belong to the caller: a read before a write is a value set under a condition only)
        if set(flts) - set(fn.mine[0]): fn.warn.append(f'unsupported: float inputs {flts} but the analysis says {sorted(fn.mine[0])}')
        nms = sig_names(set(flts) | set(fn.mine[0]), fn.mine[1]); plist = [('float ' if n[0] == 'f' else 'u32 ') + n for n in nms]; ni = 4; flts = [int(n[1:]) for n in nms if n[0] == 'f']
    else: plist = [f'u32 r{n}' for n in range(ni)] + [f'float f{n}' for n in flts]
    declared = set()
    for t, nm in fn.temps:
        if re.search(r'\b%s\b' % nm, body): declared.add((t, nm))
    used = set(re.findall(r'\b([rf])(\d+)\b', body))
    locs_r = sorted(int(n) for k, n in used if k == 'r' and int(n) >= ni and int(n) <= 14)
    locs_f = sorted(int(n) for k, n in used if k == 'f' and int(n) not in flts)
    decl = []
    if locs_r: decl.append('u32 ' + ', '.join(f'r{n}{{}}' for n in locs_r) + ';')
    if locs_f: decl.append('float ' + ', '.join(f'f{n}{{}}' for n in locs_f) + ';')
    for ty in ('u32', 'u64', 'float', 'double', 'bool'):
        names = [nm for t, nm in sorted(declared) if t == ty]
        if names: decl.append(f'{ty} ' + ', '.join(f'{x}{{}}' for x in names) + ';')
    fl = sorted(set(re.findall(r'\bfl_[0-9a-f]+[ab]\b', body)))
    if fl: decl.append('u32 ' + ', '.join(f'{x}{{}}' for x in fl) + ';')
    ns = fn.mine[1] if full else 0
    if 'fr' in set(re.findall(r'\bfr\b', body)):
        fsz = fn.frame_size + 4 * ns
        if fsz > 0x4000: raise ValueError('large stack frame')
        if any(int(x, 0) >= fsz for x in re.findall(r'\bfr \+ (0x[0-9a-f]+|\d+)', body)) and full: raise ValueError(f'reads the stack arguments of its caller: size {fsz}, reads ' + ' '.join(x for x in re.findall(r'\bfr \+ (0x[0-9a-f]+|\d+)', body) if int(x, 0) >= fsz))
        decl.append(f'const Frame fr({fsz}{f", {fsz - fn.frame_size}" if fsz != fn.frame_size else ""});   // {fn.frame_size} bytes of locals' + (f', {ns} stack arguments' if ns else ''))
        for k in range(ns): decl.append(f'*G<u32>(fr + {fn.frame_size + 4 * k}) = a{4 + k};')
    head = [f'// DRAFT of 0x{addr:06x} ({(fn.end - addr) // 4} instructions), machine-generated from the disassembly. Not final: types, names and structure are guesses.']
    for w_ in fn.warn: head.append(f'// WARNING: {w_}')
    calls = sorted(set(re.findall(r'\bsub_[0-9A-F]{6}\b', body)))
    if calls: head.append('// not decompiled yet: ' + ', '.join(calls))
    sig = f'{"float" if fn.returns_float else "u32"} {fn.name}({", ".join(plist)})'
    return '\n'.join(head) + f'\n{sig} {{\n' + ''.join('    ' + d + '\n' for d in decl) + body + '\n}\n', fn.shared - Func.absorb.get(addr, set())

if __name__ == '__main__':
    import argparse
    ap = argparse.ArgumentParser(); ap.add_argument('game', type=int); ap.add_argument('addr'); ap.add_argument('--name'); a = ap.parse_args()
    sys.stdout.reconfigure(encoding='utf-8')
    print(draft(a.game, int(a.addr, 16), a.name))
