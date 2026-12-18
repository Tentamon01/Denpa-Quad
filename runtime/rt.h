// Runtime shared with generated code. Hand-written; contains no game data.
#pragma once
#include <cstdint>
#include <cstring>
#include <cmath>

struct CPU {
    uint32_t r[16];          // r15 unused; pc kept in `pc`
    uint32_t pc;
    uint8_t n, z, c, v;      // flags
    uint32_t fpscr;
    union { uint32_t u[64]; float f[64]; } s;   // s0..s31 then spare
    uint32_t tls;            // value returned by mrc p15,0,rX,c13,c0,3
    uint32_t id;             // thread id
    uint32_t ge;             // APSR.GE[3:0], set by parallel add/subtract, read by SEL
};

extern uint8_t* M;           // base of emulated 4 GB address space
#define LD8(a)   (*(uint8_t*)(M + (uint32_t)(a)))
#define LD16(a)  (*(uint16_t*)(M + (uint32_t)(a)))
#define LD32(a)  (*(uint32_t*)(M + (uint32_t)(a)))
#define LD64(a)  (*(uint64_t*)(M + (uint32_t)(a)))
#define ST8(a,v)  (*(uint8_t*)(M + (uint32_t)(a)) = (uint8_t)(v))
#define ST16(a,v) (*(uint16_t*)(M + (uint32_t)(a)) = (uint16_t)(v))
#define ST32(a,v) (*(uint32_t*)(M + (uint32_t)(a)) = (uint32_t)(v))

// provided by the runtime
bool svc(CPU& c, uint32_t imm);                 // true => the dispatcher must reschedule
[[noreturn]] void unimpl(CPU& c, uint32_t addr, uint32_t word);
[[noreturn]] void bad_pc(CPU& c);
void probe(CPU& c, uint32_t addr);              // debug dump, emitted by the lifter for DENPA_PROBE addresses
uint32_t cp15_read(CPU& c, uint32_t opc1, uint32_t crn, uint32_t crm, uint32_t opc2);

static inline uint32_t ror32(uint32_t v, unsigned n) { n &= 31; return n ? (v >> n) | (v << (32 - n)) : v; }

// shifts by register amount (low byte of Rs); returns value, updates carry
static inline uint32_t sh_reg(unsigned type, uint32_t v, uint32_t amt, uint8_t& cy) {
    amt &= 0xFF;
    if (amt == 0) return v;
    switch (type) {
    case 0: if (amt < 32) { cy = (v >> (32 - amt)) & 1; return v << amt; }
            cy = (amt == 32) ? (v & 1) : 0; return 0;
    case 1: if (amt < 32) { cy = (v >> (amt - 1)) & 1; return v >> amt; }
            cy = (amt == 32) ? (v >> 31) : 0; return 0;
    case 2: if (amt < 32) { cy = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt); }
            cy = v >> 31; return (uint32_t)((int32_t)v >> 31);
    default: { unsigned a = amt & 31; if (a == 0) { cy = v >> 31; return v; }
            cy = (v >> (a - 1)) & 1; return ror32(v, a); }
    }
}

// a + b + cin with flags
static inline uint32_t add_f(CPU& c, uint32_t a, uint32_t b, uint32_t cin) {
    uint64_t t = (uint64_t)a + b + cin; uint32_t r = (uint32_t)t;
    c.c = (uint8_t)(t >> 32); c.v = (uint8_t)(((~(a ^ b)) & (a ^ r)) >> 31);
    c.n = r >> 31; c.z = r == 0; return r;
}
static inline void nz(CPU& c, uint32_t r) { c.n = r >> 31; c.z = r == 0; }

static inline uint32_t rev32(uint32_t v) { return (v >> 24) | ((v >> 8) & 0xFF00) | ((v << 8) & 0xFF0000) | (v << 24); }
static inline uint32_t rev16(uint32_t v) { return ((v >> 8) & 0x00FF00FF) | ((v << 8) & 0xFF00FF00); }
// ARMv6 parallel add/subtract. op1: 1 S, 2 Q, 3 SH, 5 U, 6 UQ, 7 UH; op2: 0 ADD16, 1 ASX, 2 SAX, 3 SUB16, 4 ADD8, 7 SUB8
static inline uint32_t par_addsub(CPU& c, unsigned op1, unsigned op2, uint32_t a, uint32_t b) {
    bool sgn = op1 < 4; unsigned kind = op1 & 3;            // 1 modular (sets GE), 2 saturating, 3 halving
    uint32_t res = 0, ge = 0;
    if (op2 >= 4) {
        for (int i = 0; i < 4; ++i) {
            int32_t x = sgn ? (int32_t)(int8_t)(a >> (i * 8)) : (int32_t)(uint8_t)(a >> (i * 8));
            int32_t y = sgn ? (int32_t)(int8_t)(b >> (i * 8)) : (int32_t)(uint8_t)(b >> (i * 8));
            int32_t r = op2 == 4 ? x + y : x - y;
            if (kind == 1) { if (sgn ? r >= 0 : (op2 == 4 ? r >= 0x100 : r >= 0)) ge |= 1u << i; }
            else if (kind == 2) r = sgn ? (r < -128 ? -128 : r > 127 ? 127 : r) : (r < 0 ? 0 : r > 255 ? 255 : r);
            else r >>= 1;
            res |= (uint32_t)(r & 0xFF) << (i * 8);
        }
    } else {
        int32_t xl = sgn ? (int32_t)(int16_t)a : (int32_t)(a & 0xFFFF), xh = sgn ? (int32_t)(int16_t)(a >> 16) : (int32_t)(a >> 16);
        int32_t yl = sgn ? (int32_t)(int16_t)b : (int32_t)(b & 0xFFFF), yh = sgn ? (int32_t)(int16_t)(b >> 16) : (int32_t)(b >> 16);
        int32_t lo, hi; bool lo_add, hi_add;
        switch (op2) {
        case 0: lo = xl + yl; hi = xh + yh; lo_add = hi_add = true; break;             // ADD16
        case 1: lo = xl - yh; hi = xh + yl; lo_add = false; hi_add = true; break;      // ASX
        case 2: lo = xl + yh; hi = xh - yl; lo_add = true; hi_add = false; break;      // SAX
        default: lo = xl - yl; hi = xh - yh; lo_add = hi_add = false; break;           // SUB16
        }
        int32_t v[2] = {lo, hi}; bool add[2] = {lo_add, hi_add};
        for (int i = 0; i < 2; ++i) {
            int32_t r = v[i];
            if (kind == 1) { if (sgn ? r >= 0 : (add[i] ? r >= 0x10000 : r >= 0)) ge |= 3u << (i * 2); }
            else if (kind == 2) r = sgn ? (r < -32768 ? -32768 : r > 32767 ? 32767 : r) : (r < 0 ? 0 : r > 65535 ? 65535 : r);
            else r >>= 1;
            res |= (uint32_t)(r & 0xFFFF) << (i * 16);
        }
    }
    if (kind == 1) c.ge = ge;
    return res;
}
static inline uint32_t sel_ge(const CPU& c, uint32_t a, uint32_t b) {
    uint32_t r = 0; for (int i = 0; i < 4; ++i) r |= (((c.ge >> i) & 1) ? a : b) & (0xFFu << (i * 8)); return r;
}
static inline uint32_t sat16x2(uint32_t v, int bits, bool is_signed) {
    uint32_t r = 0;
    for (int i = 0; i < 2; ++i) {
        int32_t x = (int16_t)(v >> (i * 16)), lo = is_signed ? -(1 << (bits - 1)) : 0, hi = is_signed ? (1 << (bits - 1)) - 1 : (1 << bits) - 1;
        if (x < lo) x = lo; if (x > hi) x = hi; r |= (uint32_t)(x & 0xFFFF) << (i * 16);
    }
    return r;
}
static inline int64_t sat32(int64_t v) { return v > 0x7FFFFFFFLL ? 0x7FFFFFFFLL : v < -0x80000000LL ? -0x80000000LL : v; }
static inline uint32_t clz32(uint32_t v) { if (!v) return 32; uint32_t n = 0; while (!(v & 0x80000000)) { v <<= 1; n++; } return n; }

// VFP helpers
static inline double getd(CPU& c, int d) { double x; memcpy(&x, &c.s.u[d * 2], 8); return x; }
static inline void setd(CPU& c, int d, double x) { memcpy(&c.s.u[d * 2], &x, 8); }
static inline void vcmp_f(CPU& c, double a, double b) {
    uint32_t f;
    if (a != a || b != b) f = 0x3; else if (a == b) f = 0x6; else if (a < b) f = 0x8; else f = 0x2;
    c.fpscr = (c.fpscr & 0x0FFFFFFF) | (f << 28);
}
static inline uint32_t f2s32(double x) { if (x != x) return 0; if (x >= 2147483647.0) return 0x7FFFFFFF; if (x <= -2147483648.0) return 0x80000000; return (uint32_t)(int32_t)x; }
static inline uint32_t f2u32(double x) { if (x != x || x <= 0) return 0; if (x >= 4294967295.0) return 0xFFFFFFFFu; return (uint32_t)x; }
