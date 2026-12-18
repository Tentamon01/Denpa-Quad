"""ARM11 (ARM mode + VFP) to C++ lifter.
usage: python lift.py <game#> <outdir>
Reads extracted/<n>/code.bin and exheader.bin, writes <outdir>/chunk_NNN.cpp and dispatch.cpp.
Output is generated game code: keep it out of version control and never share it."""
import sys, os, struct, re, collections
from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM

CHUNK_INSNS = 1024
CONDS = ['c.z', '!c.z', 'c.c', '!c.c', 'c.n', '!c.n', 'c.v', '!c.v',
         '(c.c&&!c.z)', '(!c.c||c.z)', '(c.n==c.v)', '(c.n!=c.v)', '(!c.z&&c.n==c.v)', '(c.z||c.n!=c.v)', None, None]
CNAME = ['eq', 'ne', 'hs', 'lo', 'mi', 'pl', 'vs', 'vc', 'hi', 'ls', 'ge', 'lt', 'gt', 'le', '', 'nv']
CNAME_ALT = {'hs': 'cs', 'lo': 'cc'}
md = Cs(CS_ARCH_ARM, CS_MODE_ARM)

def R(n, A):
    return f'{(A + 8) & 0xFFFFFFFF}u' if n == 15 else f'c.r[{n}]'

def sx(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v

class Gen:
    def __init__(self, base, size, inchunk):
        self.base, self.size, self.inchunk = base, size, inchunk
        self.unimpl = collections.Counter()

    def jump(self, tgt_expr, A, const=None):
        """branch to address; const=int when known"""
        if const is not None and self.inchunk(A, const):
            # A backward edge may form a guest loop inside one translated
            # chunk. Yield to the dispatcher there so timers, other threads,
            # and the host wall-clock limit continue to make progress.
            if const <= A:
                return f'{{ c.pc={const}u; return; }}'
            return f'goto L_{const:x};'
        if const is not None:
            return f'{{ c.pc={const}u; return; }}'
        return f'{{ c.pc={tgt_expr}; return; }}'

    # ---------- operand 2 ----------
    def op2(self, w, A, setc):
        """returns (prelude, value_expr, carry_expr or None)"""
        if (w >> 25) & 1:
            imm = w & 0xFF; rot = ((w >> 8) & 0xF) * 2
            v = ((imm >> rot) | (imm << (32 - rot))) & 0xFFFFFFFF if rot else imm
            carry = f'{v >> 31}' if rot else 'c.c'
            return '', f'{v}u', carry
        rm = w & 0xF; typ = (w >> 5) & 3
        rmv = R(rm, A)
        if (w >> 4) & 1:
            rs = (w >> 8) & 0xF
            pre = f'uint8_t cy=c.c; uint32_t o2=sh_reg({typ},{rmv},{R(rs, A)},cy);'
            return pre, 'o2', 'cy'
        amt = (w >> 7) & 31
        if typ == 0:
            if amt == 0: return '', rmv, 'c.c'
            return '', f'({rmv}<<{amt})', f'(({rmv}>>{32 - amt})&1)'
        if typ == 1:
            if amt == 0: return '', '0u', f'({rmv}>>31)'
            return '', f'({rmv}>>{amt})', f'(({rmv}>>{amt - 1})&1)'
        if typ == 2:
            if amt == 0: return '', f'((uint32_t)((int32_t){rmv}>>31))', f'({rmv}>>31)'
            return '', f'((uint32_t)((int32_t){rmv}>>{amt}))', f'(({rmv}>>{amt - 1})&1)'
        if amt == 0:
            return '', f'((c.c<<31)|({rmv}>>1))', f'({rmv}&1)'
        return '', f'ror32({rmv},{amt})', f'(({rmv}>>{amt - 1})&1)'

    # ---------- instruction classes ----------
    def dp(self, w, A):
        op = (w >> 21) & 15; s = (w >> 20) & 1; rn = (w >> 16) & 15; rd = (w >> 12) & 15
        if op in (8, 9, 10, 11) and not s: return None   # misc space
        pre, v, cy = self.op2(w, A, s)
        a = R(rn, A)
        logical = op in (0, 1, 8, 9, 12, 13, 14, 15)
        out = pre
        if op in (0, 1, 12, 14, 13, 15):   # and eor orr bic mov mvn
            expr = {0: f'{a}&{v}', 1: f'{a}^{v}', 12: f'{a}|{v}', 14: f'{a}&~{v}', 13: v, 15: f'~{v}'}[op]
            out += f'uint32_t res={expr};'
            if s and rd != 15: out += f'c.c={cy}; nz(c,res);'
        elif op in (8, 9):                 # tst teq
            out += f'uint32_t res={a}&{v};' if op == 8 else f'uint32_t res={a}^{v};'
            out += f'c.c={cy}; nz(c,res);'
        else:
            # arithmetic via add with carry
            if op == 2:   x, y, ci = a, f'~{v}', '1'                 # sub
            elif op == 3: x, y, ci = v, f'~{a}', '1'                 # rsb
            elif op == 4: x, y, ci = a, v, '0'                       # add
            elif op == 5: x, y, ci = a, v, 'c.c'                     # adc
            elif op == 6: x, y, ci = a, f'~{v}', 'c.c'               # sbc
            elif op == 7: x, y, ci = v, f'~{a}', 'c.c'               # rsc
            elif op == 10: x, y, ci = a, f'~{v}', '1'                # cmp
            else:         x, y, ci = a, v, '0'                       # cmn
            if s or op in (10, 11): out += f'uint32_t res=add_f(c,{x},{y},{ci});'
            else: out += f'uint32_t res={x}+({y})+({ci});'
        if op in (8, 9, 10, 11): return '{' + out + '}'
        if rd == 15:
            return '{' + out + 'c.pc=res; return;}'
        return '{' + out + f'c.r[{rd}]=res;' + '}'

    def mul(self, w, A):
        rd = (w >> 16) & 15; rn = (w >> 12) & 15; rs = (w >> 8) & 15; rm = w & 15
        a = (w >> 21) & 1; s = (w >> 20) & 1
        e = f'{R(rm, A)}*{R(rs, A)}' + (f'+{R(rn, A)}' if a else '')
        return '{' + f'uint32_t res={e}; c.r[{rd}]=res;' + (' nz(c,res);' if s else '') + '}'

    def dsp_mul(self, w, A):
        op = (w >> 21) & 3; rd = (w >> 16) & 15; rn = (w >> 12) & 15; rs = (w >> 8) & 15; rm = w & 15
        x = (w >> 5) & 1; y = (w >> 6) & 1
        def half(r, top): return f'(int32_t)(int16_t)({R(r, A)}' + ('>>16' if top else '') + ')'
        if op == 0:                                   # SMLAxy  Rd = Rm.x * Rs.y + Rn
            return '{' + f'c.r[{rd}]=(uint32_t)({half(rm, x)}*{half(rs, y)}+(int32_t){R(rn, A)});' + '}'
        if op == 1:                                   # SMLAWy (x=0) / SMULWy (x=1): (Rm * Rs.y) >> 16
            p = f'(int32_t)(((int64_t)(int32_t){R(rm, A)}*{half(rs, y)})>>16)'
            return '{' + f'c.r[{rd}]=(uint32_t)({p}' + ('' if x else f'+(int32_t){R(rn, A)}') + ');' + '}'
        if op == 2:                                   # SMLALxy  RdHi:RdLo += Rm.x * Rs.y   (RdLo = bits 12-15)
            return '{' + f'int64_t acc=(int64_t)(((uint64_t)c.r[{rd}]<<32)|c.r[{rn}]); acc+=(int64_t){half(rm, x)}*{half(rs, y)}; c.r[{rn}]=(uint32_t)acc; c.r[{rd}]=(uint32_t)((uint64_t)acc>>32);' + '}'
        return '{' + f'c.r[{rd}]=(uint32_t)({half(rm, x)}*{half(rs, y)});' + '}'   # SMULxy

    def mull(self, w, A):
        rh = (w >> 16) & 15; rl = (w >> 12) & 15; rs = (w >> 8) & 15; rm = w & 15
        sg = (w >> 22) & 1; a = (w >> 21) & 1; s = (w >> 20) & 1
        t = 'int64_t' if sg else 'uint64_t'; t32 = 'int32_t' if sg else 'uint32_t'
        e = f'({t})({t32}){R(rm, A)}*({t})({t32}){R(rs, A)}'
        acc = f'+(({t})(((uint64_t){R(rh, A)}<<32)|{R(rl, A)}))' if a else ''
        return '{' + f'{t} p={e}{acc}; c.r[{rl}]=(uint32_t)p; c.r[{rh}]=(uint32_t)((uint64_t)p>>32);' + (' c.n=(uint64_t)p>>63; c.z=p==0;' if s else '') + '}'

    def addr_calc(self, w, A, half=False):
        p = (w >> 24) & 1; u = (w >> 23) & 1; wb = (w >> 21) & 1; rn = (w >> 16) & 15
        sign = '+' if u else '-'
        if half:
            if (w >> 22) & 1: off = f'{((w >> 4) & 0xF0) | (w & 0xF)}u'
            else: off = R(w & 15, A)
        elif (w >> 25) & 1:
            _, off, _ = self.op2(w & ~(1 << 25) | 0, A, False) if False else (None, None, None)
            rm = w & 15; typ = (w >> 5) & 3; amt = (w >> 7) & 31; rmv = R(rm, A)
            if typ == 0: off = f'({rmv}<<{amt})' if amt else rmv
            elif typ == 1: off = f'({rmv}>>{amt})' if amt else '0u'
            elif typ == 2: off = f'((uint32_t)((int32_t){rmv}>>{amt if amt else 31}))'
            else: off = f'ror32({rmv},{amt})' if amt else f'((c.c<<31)|({rmv}>>1))'
        else:
            off = f'{w & 0xFFF}u'
        base = R(rn, A)
        pre = f'uint32_t off={off}; uint32_t base={base}; uint32_t ea=' + (f'base{sign}off;' if p else 'base;')
        post = ''
        if (not p) or wb:
            post = f'c.r[{rn}]=base{sign}off;' if rn != 15 else ''
        return pre, post, rn

    def ldst(self, w, A):
        l = (w >> 20) & 1; b = (w >> 22) & 1; rd = (w >> 12) & 15
        pre, post, rn = self.addr_calc(w, A)
        if l:
            ld = f'LD8(ea)' if b else 'LD32(ea)'
            if rd == 15: return '{' + pre + f'uint32_t val={ld};' + post + 'c.pc=val; return;}'
            return '{' + pre + f'uint32_t val={ld};' + post + f'c.r[{rd}]=val;' + '}'
        v = R(rd, A) if rd != 15 else f'{(A + 12) & 0xFFFFFFFF}u'
        st = f'ST8(ea,{v});' if b else f'ST32(ea,{v});'
        return '{' + pre + st + post + '}'

    def ldsth(self, w, A):
        l = (w >> 20) & 1; sh = (w >> 5) & 3; rd = (w >> 12) & 15
        pre, post, rn = self.addr_calc(w, A, True)
        if l:
            ld = {1: 'LD16(ea)', 2: '(uint32_t)(int32_t)(int8_t)LD8(ea)', 3: '(uint32_t)(int32_t)(int16_t)LD16(ea)'}[sh]
            return '{' + pre + f'uint32_t val={ld};' + post + f'c.r[{rd}]=val;' + '}'
        if sh == 1:
            return '{' + pre + f'ST16(ea,{R(rd, A)});' + post + '}'
        if sh == 2:   # ldrd
            return '{' + pre + f'uint32_t v0=LD32(ea), v1=LD32(ea+4);' + post + f'c.r[{rd}]=v0; c.r[{rd + 1}]=v1;' + '}'
        return '{' + pre + f'ST32(ea,{R(rd, A)}); ST32(ea+4,{R(rd + 1, A)});' + post + '}'

    def block(self, w, A):
        p = (w >> 24) & 1; u = (w >> 23) & 1; s = (w >> 22) & 1; wb = (w >> 21) & 1; l = (w >> 20) & 1
        rn = (w >> 16) & 15; lst = [i for i in range(16) if (w >> i) & 1]
        if s: return None
        n = len(lst)
        if u: start = f'c.r[{rn}]+{4 if p else 0}'; end = f'c.r[{rn}]+{4 * n}'
        else: start = f'c.r[{rn}]-{4 * n if p else 4 * n - 4}'; end = f'c.r[{rn}]-{4 * n}'
        # recompute: lowest address
        if u: lo = 4 if p else 0; wbv = 4 * n
        else: lo = -4 * n if p else -4 * n + 4; wbv = -4 * n
        out = f'uint32_t ea=c.r[{rn}]+({lo}); '
        pcload = False
        for i, r in enumerate(lst):
            if l:
                if r == 15: out += f'uint32_t npc=LD32(ea+{4 * i}); '; pcload = True
                else: out += f'c.r[{r}]=LD32(ea+{4 * i}); '
            else:
                v = R(r, A) if r != 15 else f'{(A + 12) & 0xFFFFFFFF}u'
                out += f'ST32(ea+{4 * i},{v}); '
        if wb and not (l and (w >> rn) & 1):
            out += f'c.r[{rn}]=c.r[{rn}]+({wbv}); '
        if pcload: out += 'c.pc=npc; return; '
        return '{' + out + '}'

    # ---------- VFP via capstone text ----------
    def vfp(self, w, A, ins):
        cond = (w >> 28) & 15
        mn = ins.mnemonic; ops = ins.op_str
        m, _, typ = mn.partition('.')
        cn = CNAME[cond]; alts = {cn, CNAME_ALT.get(cn, cn)}
        base = None
        for b in ['vcvtr', 'vcvt', 'vnmla', 'vnmls', 'vnmul', 'vldmia', 'vldmdb', 'vstmia', 'vstmdb', 'vcmpe', 'vcmp', 'vldr', 'vstr', 'vmov',
                  'vadd', 'vsub', 'vmul', 'vdiv', 'vmla', 'vmls', 'vabs', 'vneg', 'vsqrt', 'vmrs', 'vmsr', 'vpush', 'vpop']:
            if m.startswith(b) and m[len(b):] in alts | {''}:
                base = b; break
        if base is None: return None
        dbl = typ == 'f64'
        def reg(t):
            t = t.strip()
            if not re.fullmatch(r'[sd]\d+', t): return None     # 'sb'/'sl' are core regs r9/r10
            return (t[0], int(t[1:]))
        def rd_(t):
            k, n = reg(t)
            return f'getd(c,{n})' if k == 'd' else f'c.s.f[{n}]'
        def wr_(t, e):
            k, n = reg(t)
            return f'setd(c,{n},{e});' if k == 'd' else f'c.s.f[{n}]={e};'
        o = [x.strip() for x in re.split(r',\s*(?![^\[{]*[\]}])', ops)]
        try:
            if base in ('vadd', 'vsub', 'vmul', 'vdiv'):
                sym = {'vadd': '+', 'vsub': '-', 'vmul': '*', 'vdiv': '/'}[base]
                return '{' + wr_(o[0], f'{rd_(o[1])}{sym}{rd_(o[2])}') + '}'
            if base in ('vmla', 'vmls', 'vnmla', 'vnmls', 'vnmul'):
                d, a, b = rd_(o[0]), rd_(o[1]), rd_(o[2])
                e = {'vmla': f'{d}+{a}*{b}', 'vmls': f'{d}-{a}*{b}', 'vnmla': f'-{d}-{a}*{b}', 'vnmls': f'-{d}+{a}*{b}', 'vnmul': f'-({a}*{b})'}[base]
                if base == 'vnmul': e = f'-({rd_(o[1])}*{rd_(o[2])})'
                if not dbl:
                    # keep float rounding of each op
                    ft = lambda x: f'(float)({x})'
                    pass
                return '{' + wr_(o[0], e) + '}'
            if base in ('vabs', 'vneg', 'vsqrt'):
                a = rd_(o[1])
                e = {'vabs': f'fabs({a})' if dbl else f'fabsf({a})', 'vneg': f'-({a})', 'vsqrt': f'sqrt({a})' if dbl else f'sqrtf({a})'}[base]
                return '{' + wr_(o[0], e) + '}'
            if base in ('vcmp', 'vcmpe'):
                b = '0.0' if o[1].startswith('#') else rd_(o[1])
                return '{' + f'vcmp_f(c,(double){rd_(o[0])},(double){b});' + '}'
            if base == 'vmrs':
                if o[0].upper().startswith('APSR'):
                    return '{c.n=(c.fpscr>>31)&1; c.z=(c.fpscr>>30)&1; c.c=(c.fpscr>>29)&1; c.v=(c.fpscr>>28)&1;}'
                return '{' + f'c.r[{self.rn_(o[0])}]=c.fpscr;' + '}'
            if base == 'vmsr':
                return '{' + f'c.fpscr=c.r[{self.rn_(o[1])}];' + '}'
            if base == 'vmov':
                a, b = o[0], o[1]
                if len(o) == 2:
                    if b.startswith('#'):
                        val = float(b[1:])
                        if dbl:
                            bits = struct.unpack('<Q', struct.pack('<d', val))[0]
                            return '{' + f'uint64_t q=0x{bits:x}ull; double x; memcpy(&x,&q,8); setd(c,{reg(a)[1]},x);' + '}'
                        bits = struct.unpack('<I', struct.pack('<f', val))[0]
                        return '{' + f'c.s.u[{reg(a)[1]}]=0x{bits:x}u;' + '}'
                    if reg(a) and reg(b):
                        return '{' + wr_(a, rd_(b)) + '}'
                    if reg(a): return '{' + f'c.s.u[{reg(a)[1]}]={R(self.rn_(b), A)};' + '}'
                    if reg(b): return '{' + f'c.r[{self.rn_(a)}]=c.s.u[{reg(b)[1]}];' + '}'
                if len(o) == 3:
                    if reg(a) and reg(a)[0] == 'd':
                        n = reg(a)[1]; return '{' + f'c.s.u[{2 * n}]={R(self.rn_(b), A)}; c.s.u[{2 * n + 1}]={R(self.rn_(o[2]), A)};' + '}'
                    if reg(o[2]) and reg(o[2])[0] == 'd':
                        n = reg(o[2])[1]; return '{' + f'c.r[{self.rn_(a)}]=c.s.u[{2 * n}]; c.r[{self.rn_(b)}]=c.s.u[{2 * n + 1}];' + '}'
                return None
            if base in ('vcvt', 'vcvtr'):
                if len(o) != 2: return None
                d, s = o[0], o[1]; to, frm = typ.split('.')
                rnd = 'nearbyint' if base == 'vcvtr' else ''
                sv = rd_(s) if frm.startswith('f') else None
                if frm == 's32': src = f'(double)(int32_t)c.s.u[{reg(s)[1]}]'
                elif frm == 'u32': src = f'(double)c.s.u[{reg(s)[1]}]'
                else: src = f'(double){rd_(s)}'
                if to == 'f32': return '{' + f'c.s.f[{reg(d)[1]}]=(float)({src});' + '}'
                if to == 'f64': return '{' + f'setd(c,{reg(d)[1]},{src});' + '}'
                if to == 's32': return '{' + f'c.s.u[{reg(d)[1]}]=f2s32({"nearbyint" if base == "vcvtr" else ""}({src}));' + '}'
                if to == 'u32': return '{' + f'c.s.u[{reg(d)[1]}]=f2u32({"nearbyint" if base == "vcvtr" else ""}({src}));' + '}'
                return None
            if base in ('vldr', 'vstr'):
                rt = reg(o[0]); m_ = re.match(r'\[(\w+)(?:,\s*#(-?(?:0x)?[0-9a-fA-F]+))?\]', o[1])
                rn = self.rn_(m_.group(1)); off = int(m_.group(2), 0) if m_.group(2) else 0
                b = f'{(A + 8) & 0xFFFFFFFC}u' if rn == 15 else f'c.r[{rn}]'
                ea = f'({b}+({off}))'
                if rt[0] == 's':
                    return '{' + (f'c.s.u[{rt[1]}]=LD32({ea});' if base == 'vldr' else f'ST32({ea},c.s.u[{rt[1]}]);') + '}'
                n = rt[1]
                return '{' + (f'c.s.u[{2 * n}]=LD32({ea}); c.s.u[{2 * n + 1}]=LD32({ea}+4);' if base == 'vldr' else f'ST32({ea},c.s.u[{2 * n}]); ST32({ea}+4,c.s.u[{2 * n + 1}]);') + '}'
            if base in ('vpush', 'vpop', 'vldmia', 'vldmdb', 'vstmia', 'vstmdb'):
                lst_m = re.search(r'\{(.*)\}', ops)
                regs = [reg(x) for x in lst_m.group(1).split(',')]
                words = []
                for k, n in regs:
                    words += [2 * n, 2 * n + 1] if k == 'd' else [n]
                if base in ('vpush', 'vpop'): rn, wb = 13, True
                else:
                    t = o[0]; wb = t.endswith('!'); rn = self.rn_(t.rstrip('!'))
                cnt = len(words)
                dec = base in ('vpush', 'vstmdb', 'vldmdb')
                load = base in ('vpop', 'vldmia', 'vldmdb')
                lo = f'c.r[{rn}]-{4 * cnt}' if dec else f'c.r[{rn}]'
                out = f'uint32_t ea={lo}; '
                for i, wd in enumerate(words):
                    out += (f'c.s.u[{wd}]=LD32(ea+{4 * i}); ' if load else f'ST32(ea+{4 * i},c.s.u[{wd}]); ')
                if wb: out += f'c.r[{rn}]=' + (f'c.r[{rn}]-{4 * cnt};' if dec else f'c.r[{rn}]+{4 * cnt};')
                return '{' + out + '}'
        except (ValueError, TypeError, IndexError, AttributeError, KeyError):
            return None
        return None

    @staticmethod
    def rn_(t):
        t = t.strip().lower()
        names = {'sp': 13, 'lr': 14, 'pc': 15, 'fp': 11, 'ip': 12, 'sb': 9, 'sl': 10}
        if t in names: return names[t]
        return int(t[1:])

    # ---------- top level ----------
    def insn(self, A, w):
        """returns (code, key) ; key is None when handled"""
        cond = w >> 28
        top = (w >> 25) & 7
        code = None
        if cond == 15:
            if (w & 0xFE000000) == 0xFA000000:       # blx imm
                off = sx(w & 0xFFFFFF, 24) * 4 + ((w >> 24) & 1) * 2
                t = (A + 8 + off) & 0xFFFFFFFF
                return f'{{ c.r[14]={A + 4}u; c.pc={t | 1}u; return; }}', None
            if (w & 0xFD70F000) == 0xF550F000 or (w & 0xFFFFFF00) == 0xF57FF000:   # pld, clrex/dsb/dmb/isb
                return ';', None
            return None, 'cond15'
        if top == 0b101:                              # b / bl
            off = sx(w & 0xFFFFFF, 24) * 4
            t = (A + 8 + off) & 0xFFFFFFFF
            lnk = f'c.r[14]={A + 4}u; ' if (w >> 24) & 1 else ''
            code = '{' + lnk + self.jump(None, A, t) + '}'
        elif (w & 0x0FFFFFF0) == 0x012FFF10:         # bx
            code = '{' + f'c.pc={R(w & 15, A)}; return;' + '}'
        elif (w & 0x0FFFFFF0) == 0x012FFF30:         # blx reg
            code = '{' + f'uint32_t t={R(w & 15, A)}; c.r[14]={A + 4}u; c.pc=t; return;' + '}'
        elif (w & 0x0FFF0FF0) == 0x016F0F10:         # clz
            code = '{' + f'c.r[{(w >> 12) & 15}]=clz32({R(w & 15, A)});' + '}'
        elif (w & 0x0F000000) == 0x0F000000:         # svc
            code = '{' + f'c.pc={A + 4}u; if(svc(c,{w & 0xFFFFFF}u)) return;' + '}'
        elif (w & 0x0FFFFFFF) == 0x0320F000 or (w & 0x0FFFFF00) == 0x0320F000:   # nop and hints
            code = ';'
        elif (w & 0x0FF00FFF) == 0x01900F9F:      # ldrex (single-host atomic read)
            rn = (w >> 16) & 15; rt = (w >> 12) & 15
            code = '{' + f'c.r[{rt}]=LD32({R(rn, A)});' + '}'
        elif (w & 0x0FF00FFF) == 0x01F00F9F:      # ldrexh
            rn = (w >> 16) & 15; rt = (w >> 12) & 15
            code = '{' + f'c.r[{rt}]=LD16({R(rn, A)});' + '}'
        elif (w & 0x0FF00FF0) == 0x01800F90:      # strex (runtime is cooperatively scheduled)
            rn = (w >> 16) & 15; rd = (w >> 12) & 15; rt = w & 15
            code = '{' + f'ST32({R(rn, A)},{R(rt, A)}); c.r[{rd}]=0;' + '}'
        elif (w & 0x0FF00FF0) == 0x01E00F90:      # strexh
            rn = (w >> 16) & 15; rd = (w >> 12) & 15; rt = w & 15
            code = '{' + f'ST16({R(rn, A)},{R(rt, A)}); c.r[{rd}]=0;' + '}'
        elif (w & 0x0FF00090) == 0x01600080:         # smulxy
            x = (w >> 5) & 1; y = (w >> 6) & 1
            hx = f'(int32_t)(int16_t)({R(w & 15, A)}>>{16 if x else 0})'
            hy = f'(int32_t)(int16_t)({R((w >> 8) & 15, A)}>>{16 if y else 0})'
            code = '{' + f'c.r[{(w >> 16) & 15}]=(uint32_t)({hx}*{hy});' + '}'
        elif (w & 0x0FE00030) == 0x06E00010:         # usat
            sat = (w >> 16) & 31; imm = (w >> 7) & 31; rn = w & 15
            val = (f'(int32_t)({R(rn, A)}<<{imm})' if imm else f'(int32_t){R(rn, A)}') if not (w >> 6) & 1 else f'((int32_t){R(rn, A)}>>{imm if imm else 31})'
            mx = (1 << sat) - 1
            code = '{' + f'int32_t t={val}; c.r[{(w >> 12) & 15}]=t<0?0u:(t>{mx}?{mx}u:(uint32_t)t);' + '}'
        elif (w & 0x0FF00000) == 0x03000000:         # movw
            code = '{' + f'c.r[{(w >> 12) & 15}]={((w >> 4) & 0xF000) | (w & 0xFFF)}u;' + '}'
        elif (w & 0x0FF00000) == 0x03400000:         # movt
            code = '{' + f'c.r[{(w >> 12) & 15}]=(c.r[{(w >> 12) & 15}]&0xFFFFu)|({((w >> 4) & 0xF000) | (w & 0xFFF)}u<<16);' + '}'
        elif (w & 0x0FC000F0) == 0x00000090:         # mul/mla
            code = self.mul(w, A)
        elif (w & 0x0F8000F0) == 0x00800090:         # long mul
            code = self.mull(w, A)
        elif (w & 0x0F900090) == 0x01000080:         # ARMv5TE halfword multiplies: SMLAxy / SMLAWy / SMULWy / SMLALxy / SMULxy
            code = self.dsp_mul(w, A)
        elif (w & 0x0F9000F0) == 0x01000050:         # QADD / QSUB / QDADD / QDSUB
            op = (w >> 21) & 3; rd = (w >> 12) & 15; rn = (w >> 16) & 15; rm = w & 15
            n = f'(int64_t)(int32_t){R(rn, A)}'
            if op >= 2: n = f'sat32(2*{n})'
            e = f'(int64_t)(int32_t){R(rm, A)}' + ('-' if op & 1 else '+') + n
            code = '{' + f'c.r[{rd}]=(uint32_t)(int32_t)sat32({e});' + '}'
        elif (w & 0x0E000090) == 0x00000090 and (w & 0x60):  # halfword / dual
            code = self.ldsth(w, A)
        elif (w & 0x0F000000) in (0x0E000000, 0x0C000000, 0x0D000000):   # coprocessor space
            if (w & 0x0F100F10) == 0x0E100F10 and ((w >> 8) & 15) == 15:
                opc1 = (w >> 21) & 7; crn = (w >> 16) & 15; rt = (w >> 12) & 15; opc2 = (w >> 5) & 7; crm = w & 15
                code = '{' + f'c.r[{rt}]=cp15_read(c,{opc1},{crn},{crm},{opc2});' + '}'
            elif (w & 0x0F100F10) == 0x0E000F10 and ((w >> 8) & 15) == 15:
                code = ';'      # cp15 writes (barriers, cache ops)
            else:
                ins = next(md.disasm(struct.pack('<I', w), A), None)
                if ins: code = self.vfp(w, A, ins)
        elif (w & 0x0FB00000) == 0x03200000 and False:
            pass
        elif (w & 0x0F000000) == 0x06000000 and (w & 0x10) and False:
            pass
        elif top in (0, 1):
            if (w & 0x0FF000F0) in (0x06E00070, 0x06F00070, 0x06A00070, 0x06B00070): pass
            code = self.dp(w, A)
        elif top in (2, 3):
            if top == 3 and (w & 0x10):
                code = self.media(w, A)
            else:
                code = self.ldst(w, A)
        elif top == 4:
            code = self.block(w, A)
        if code is None and (w & 0x0E000000) == 0 and False: pass
        if code is None:
            ins = next(md.disasm(struct.pack('<I', w), A), None)
            return None, (ins.mnemonic.split('.')[0] if ins else 'data')
        c = CONDS[cond]
        if c is not None and cond != 14:
            code = f'if({c}) {code}'
        return code, None

    def media(self, w, A):
        rd = (w >> 12) & 15; rm = w & 15
        op1 = (w >> 20) & 7; op2 = (w >> 5) & 7
        # parallel add/subtract: cond 0110 0 op1 Rn Rd 1111 op2 1 Rm
        if (w & 0x0F800F10) == 0x06000F10 and op1 in (1, 2, 3, 5, 6, 7) and op2 in (0, 1, 2, 3, 4, 7):
            rn = (w >> 16) & 15
            return '{' + f'c.r[{rd}]=par_addsub(c,{op1},{op2},{R(rn, A)},{R(rm, A)});' + '}'
        if (w & 0x0FF00FF0) == 0x06800FB0:          # sel
            rn = (w >> 16) & 15
            return '{' + f'c.r[{rd}]=sel_ge(c,{R(rn, A)},{R(rm, A)});' + '}'
        if (w & 0x0FF00FF0) == 0x06A00F30:          # ssat16
            return '{' + f'c.r[{rd}]=sat16x2({R(rm, A)},{((w >> 16) & 15) + 1},true);' + '}'
        if (w & 0x0FF00FF0) == 0x06E00F30:          # usat16
            return '{' + f'c.r[{rd}]=sat16x2({R(rm, A)},{(w >> 16) & 15},false);' + '}'
        if (w & 0x0FF000F0) in (0x06C00070, 0x06800070):   # uxtb16 / uxtab16 / sxtb16 / sxtab16
            rot = ((w >> 10) & 3) * 8; rn = (w >> 16) & 15; sg = (w & 0x0FF00000) == 0x06800000
            v = f'ror32({R(rm, A)},{rot})' if rot else R(rm, A)
            if sg: lanes = f'lo=(uint32_t)(int32_t)(int8_t)x, hi=(uint32_t)(int32_t)(int8_t)(x>>16)'
            else: lanes = 'lo=x&0xFFu, hi=(x>>16)&0xFFu'
            acc = '' if rn == 15 else f'lo+={R(rn, A)}; hi+=({R(rn, A)}>>16);'
            return '{' + f'uint32_t x={v}, {lanes}; {acc} c.r[{rd}]=(lo&0xFFFFu)|(hi<<16);' + '}'
        if (w & 0x0F800010) == 0x07000010 and op1 in (0, 4, 5):   # signed multiplies (dual / most-significant word)
            rdh = (w >> 16) & 15; ra = (w >> 12) & 15; rs = (w >> 8) & 15; rn_ = w & 15
            if op1 in (0, 4) and op2 in (0, 1, 2, 3):
                mx = f'ror32({R(rs, A)},16)' if op2 & 1 else R(rs, A)
                sub = op2 & 2
                prod = (f'int64_t n={R(rn_, A)}, m={mx}; int64_t p1=(int64_t)(int16_t)n*(int16_t)m, p2=(int64_t)(int16_t)(n>>16)*(int16_t)(m>>16);'
                        f' int64_t s=p1' + ('-' if sub else '+') + 'p2;')
                if op1 == 0:                          # SMLAD/SMUAD/SMLSD/SMUSD (32-bit)
                    acc = '' if ra == 15 else f' s+=(int32_t){R(ra, A)};'
                    return '{' + prod + acc + f' c.r[{rdh}]=(uint32_t)s;' + '}'
                return ('{' + prod + f' int64_t a=(int64_t)(((uint64_t)c.r[{rdh}]<<32)|c.r[{ra}]); a+=s;'
                        f' c.r[{ra}]=(uint32_t)a; c.r[{rdh}]=(uint32_t)((uint64_t)a>>32);' + '}')   # SMLALD/SMLSLD
            if op1 == 5 and op2 in (0, 1, 6, 7):     # SMMUL(R) / SMMLA(R) / SMMLS(R)
                rnd = ' r+=0x80000000LL;' if op2 & 1 else ''
                p = f'(int64_t)(int32_t){R(rn_, A)}*(int64_t)(int32_t){R(rs, A)}'
                if op2 >= 6: e = f'int64_t r=((int64_t)(int32_t){R(ra, A)}<<32)-{p};'
                elif ra != 15: e = f'int64_t r=((int64_t)(int32_t){R(ra, A)}<<32)+{p};'
                else: e = f'int64_t r={p};'
                return '{' + e + rnd + f' c.r[{rdh}]=(uint32_t)((uint64_t)r>>32);' + '}'
        if (w & 0x0FF000F0) == 0x07800010:          # usad8 / usada8
            rdh = (w >> 16) & 15; ra = (w >> 12) & 15; rs = (w >> 8) & 15; rn_ = w & 15
            acc = '' if ra == 15 else f'+{R(ra, A)}'
            return ('{' + f'uint32_t x={R(rn_, A)}, y={R(rs, A)}, s=0; for(int i=0;i<4;i++){{int d=(int)((x>>(i*8))&255)-(int)((y>>(i*8))&255); s+=d<0?-d:d;}}'
                    f' c.r[{rdh}]=s{acc};' + '}')
        if (w & 0x0FF00030) == 0x06800010:         # pkhbt / pkhtb
            rn = (w >> 16) & 15; sh = (w >> 7) & 31
            if w & 0x40:                            # PKHTB, ASR #32 when imm5 is zero
                top = (f'((uint32_t)((int32_t){R(rm, A)}>>{sh})&0xffff0000u)'
                       if sh else f'((uint32_t)((int32_t){R(rm, A)}>>31)&0xffff0000u)')
                bottom = f'({R(rn, A)}&0xffffu)'
            else:                                   # PKHBT, LSL
                top = f'(({R(rm, A)}<<{sh})&0xffff0000u)'
                bottom = f'({R(rn, A)}&0xffffu)'
            return '{' + f'c.r[{rd}]={top}|{bottom};' + '}'
        if (w & 0x0FF00FF0) == 0x06600FF0:        # uqsub8: four unsigned saturating byte lanes
            rn = (w >> 16) & 15
            return ('{' + f'uint32_t x={R(rn, A)},y={R(rm, A)},z=0;'
                    + 'for(unsigned i=0;i<4;i++){unsigned a=(x>>(i*8))&255,b=(y>>(i*8))&255;'
                    + 'z|=(uint32_t)(a>b?a-b:0)<<(i*8);}' + f'c.r[{rd}]=z;' + '}')
        hi = (w >> 20) & 0xFF
        if hi in (0x6E, 0x6F, 0x6A, 0x6B) and (w & 0x3F0) == 0x070 | 0 and False: return None
        if hi in (0x6A, 0x6B, 0x6E, 0x6F) and (w & 0xF0) == 0x70:
            rot = ((w >> 10) & 3) * 8; rn = (w >> 16) & 15
            v = f'ror32({R(rm, A)},{rot})' if rot else R(rm, A)
            ex = {0x6E: f'({v}&0xFFu)', 0x6F: f'({v}&0xFFFFu)', 0x6A: f'(uint32_t)(int32_t)(int8_t){v}', 0x6B: f'(uint32_t)(int32_t)(int16_t){v}'}[hi]
            if rn != 15: ex = f'({R(rn, A)}+{ex})'
            return '{' + f'c.r[{rd}]={ex};' + '}'
        if hi == 0x6B and (w & 0xFF0) == 0xF30: return '{' + f'c.r[{rd}]=rev32({R(rm, A)});' + '}'
        if (w & 0x0FFF0FF0) == 0x06BF0F30: return '{' + f'c.r[{rd}]=rev32({R(rm, A)});' + '}'
        if (w & 0x0FFF0FF0) == 0x06BF0FB0: return '{' + f'c.r[{rd}]=rev16({R(rm, A)});' + '}'
        if (w & 0x0FE00070) == 0x07E00050:           # ubfx
            lsb = (w >> 7) & 31; wd = ((w >> 16) & 31) + 1
            return '{' + f'c.r[{rd}]=({R(rm, A)}>>{lsb})&0x{(1 << wd) - 1:x}u;' + '}'
        if (w & 0x0FE00070) == 0x07A00050:           # sbfx
            lsb = (w >> 7) & 31; wd = ((w >> 16) & 31) + 1
            if lsb + wd > 32: return None
            return '{' + f'c.r[{rd}]=(uint32_t)((int32_t)({R(rm, A)}<<{32 - lsb - wd})>>{32 - wd});' + '}'
        if (w & 0x0FE0007F) == 0x07C0001F or (w & 0x0FE00070) == 0x07C00010:   # bfc / bfi
            lsb = (w >> 7) & 31; msb = (w >> 16) & 31; wd = msb - lsb + 1
            if msb < lsb: return None
            mask = ((1 << wd) - 1) << lsb
            src = '0u' if rm == 15 else f'({R(rm, A)}<<{lsb})'
            return '{' + f'c.r[{rd}]=(c.r[{rd}]&~0x{mask:x}u)|({src}&0x{mask:x}u);' + '}'
        return None


def write_if_changed(path, content):
    """Keep timestamps stable for generated files whose contents are unchanged."""
    try:
        with open(path, 'r', encoding='utf-8') as f:
            if f.read() == content:
                return
    except FileNotFoundError:
        pass
    with open(path, 'w', encoding='utf-8') as f:
        f.write(content)


def main(g, out):
    ex = open(f'extracted/{g}/exheader.bin', 'rb').read()
    taddr, _, tsize = struct.unpack('<III', ex[0x10:0x1C])
    code = open(f'extracted/{g}/code.bin', 'rb').read()
    nwords = tsize // 4
    os.makedirs(out, exist_ok=True)
    chunk_bytes = CHUNK_INSNS * 4

    def chunk_of(a): return (a - taddr) // chunk_bytes
    def inchunk(A, t): return taddr <= t < taddr + nwords * 4 and chunk_of(A) == chunk_of(t) and t % 4 == 0
    gen = Gen(taddr, nwords * 4, inchunk)
    probes = {int(x, 16) for x in os.environ.get('DENPA_PROBE', '').split(',') if x}   # debug: dump registers before these
    nch = (nwords + CHUNK_INSNS - 1) // CHUNK_INSNS
    for ci in range(nch):
        lo = ci * CHUNK_INSNS; hi = min(nwords, lo + CHUNK_INSNS)
        body = []; cases = []
        for k in range(lo, hi):
            A = taddr + k * 4
            w, = struct.unpack_from('<I', code, k * 4)
            text, key = gen.insn(A, w)
            if text is None:
                gen.unimpl[key] += 1
                text = f'{{ c.pc={A}u; unimpl(c,{A}u,0x{w:08x}u); }}'
            if A in probes: text = f'probe(c,{A}u); {text}'
            body.append(f'L_{A:x}: {text}')
            cases.append(f'case 0x{A:x}u: goto L_{A:x};')
        end = taddr + hi * 4
        content = '#include "rt.h"\nvoid chunk_%d(CPU& c){\nswitch(c.pc){\n%s\ndefault: bad_pc(c);}\n' % (ci, '\n'.join(cases))
        content += '\n'.join(body) + f'\nc.pc={end}u; return;\n}}\n'
        write_if_changed(os.path.join(out, f'chunk_{ci:03d}.cpp'), content)
    dispatch = ['#include "rt.h"\n']
    dispatch.extend(f'void chunk_{ci}(CPU&);\n' for ci in range(nch))
    dispatch.append(f'extern const unsigned TEXT_BASE={taddr}u, TEXT_CHUNKS={nch}u, CHUNK_BYTES={chunk_bytes}u;\n')
    dispatch.append('extern void (*const CHUNKS[])(CPU&)={' + ','.join(f'chunk_{i}' for i in range(nch)) + '};\n')
    write_if_changed(os.path.join(out, 'dispatch.cpp'), ''.join(dispatch))
    total = sum(gen.unimpl.values())
    print(f'chunks {nch}, instructions {nwords}, unimplemented {total}')
    for k, v in gen.unimpl.most_common(40): print(f'  {k:12s} {v}')

if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])
