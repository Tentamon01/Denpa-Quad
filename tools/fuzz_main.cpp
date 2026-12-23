// Differential test of machine-generated functions (tools/fuzz.py builds and runs it). Test tool only: never part of the PC port.
// For each function and each trial: registers and memory are made up from a seed (any 32-bit address is valid: pages are filled when first touched), the original instructions
// and the C++ run from that same state, every call to another function is recorded and answered by one shared stand-in, and then calls, result and memory must be equal.
#define NOMINMAX
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <string>
#include <map>
#include "rt.h"
#include "override.h"
typedef uint32_t u32; typedef uint64_t u64;
uint8_t* M; CPU* g_ov_cpu; ExtraResults xr; static u32 g_x[6];       // g_x: the extra results of the last stand-in call
bool g_ov_ret_float, g_ov_quiet; unsigned g_override_count; u32 g_ov_skip_once;
// ---- tables written by fuzz.py
struct OrigFn { u32 addr; void (*run)(CPU&); const char* name; unsigned ints, floats, nstk; int ret; u32 mask; unsigned extra; int cov0, ncov; const u32* consts; int nconst; };   // ret: 0 int, 1 float, 2 nothing
struct Callee { u32 addr; unsigned ints, floats, nstk; int ret; u32 mask; unsigned extra; int esc; unsigned clob; };      // extra: which results besides the declared one (bits r0 r1 s0 s1 s2 s3); esc: takes a structure on the stack (size unknown)
extern const OrigFn ORIG[]; extern const int NORIG; extern const Callee CALLEES[]; extern const int NCALLEES;
extern const bool DEEP;      // testing the hand-written functions: they call each other directly, so calls between functions of the table are run, not answered by the stand-in
uint8_t g_cov[1 << 20]; int g_call, g_over, g_bk, g_wild;
static std::map<u32, OverrideFn>& ov() { static std::map<u32, OverrideFn> t; return t; }
void override_register(u32 pc, OverrideFn fn, const char*) { ov()[pc] = fn; }
[[noreturn]] void unimpl(CPU&, u32 a, u32 w) { printf("unimplemented instruction %08x at %06x\n", w, a); fflush(stdout); ExitProcess(5); }
[[noreturn]] void bad_pc(CPU& c) { printf("bad pc %08x\n", c.pc); fflush(stdout); ExitProcess(5); }
void guest_unimplemented(u32) {}

// ---- made-up values
static const u32 POISON = 0x7fa0dead, POISON2 = 0x9e3b1c56, SENT = 0xf3a1c5d0u, HEAP = 0x08000000, SP0 = 0x0fff8000;
u32 g_poison = POISON;          // what registers with no defined value hold
static bool poison(u32 v) { return (v | 0x400000u) == (POISON | 0x400000u); }
static bool nan_bits(u32 v) { return (v & 0x7fffffffu) > 0x7f800000u; }
static u32 canon(u32 v) { return nan_bits(v) ? 0x7fc00000u : v; }          // (which NaN an operation returns is not compared)
static const u32 RO_END = 0x2e8000, DATA_END = 0x2fe000;      // the program image: code and constants below RO_END, variables up to DATA_END
static u64 g_seed; static const OrigFn* g_fn; static int g_profile;
static u64 mix(u64 x) { x += 0x9e3779b97f4a7c15ull; x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull; x = (x ^ (x >> 27)) * 0x94d049bb133111ebull; return x ^ (x >> 31); }
static u64 hs(u64 a, u64 b) { return mix(g_seed ^ mix(a * 0x1234567 + b)); }
static u32 fb(float f) { u32 u; memcpy(&u, &f, 4); return u; }
static u32 made_float(u64 h) {
    static const float k[] = {0.0f, 1.0f, -1.0f, 0.5f, 2.0f, 100.0f, 255.0f, 3.14159274f, -0.5f, 1e-5f, 65536.0f, -0.0f};
    switch (h & 7) { case 0: case 1: return fb(k[(h >> 8) % 12]); case 2: case 3: return fb((float)((h >> 8) % 1000) / 1000.0f); case 4: return fb((float)(int)((h >> 8) % 401) - 200.0f);
        case 5: return fb(((float)(int)((h >> 8) % 200001) - 100000.0f) / 77.0f); case 6: return fb((float)((h >> 8) % 16)); default: return fb(-(float)((h >> 8) % 1000) / 333.0f); }
}
static u32 made_ptr(u64 h) { return (h & 3) == 0 ? HEAP + 0x1000 + (u32)((h >> 8) % 4) * 0x100 : HEAP + (u32)((h >> 8) % 0x40000 & ~3u); }
static u32 made(u64 h) {
    static const u32 edge[] = {0xffffffffu, 0x80000000u, 0x7fffffffu, 0xfffffffeu, 0xffu, 0x100u, 0xffffu, 0x10000u, 0x01010101u, 0x8000u};
    //                              zero small ptr float const edge (the rest: any bits)
    static const int W[6][6] = {{15, 25, 25, 15, 8, 4}, {60, 15, 15, 3, 4, 1}, {10, 60, 15, 3, 8, 2}, {5, 5, 75, 5, 5, 2}, {10, 10, 15, 50, 8, 2}, {10, 15, 20, 5, 40, 5}};
    int r = (int)(h % 100); h >>= 8; const int* w = W[g_profile];
    if ((r -= w[0]) < 0) return 0;
    if ((r -= w[1]) < 0) return (u32)(h % ((h >> 32) & 1 ? 4 : 40));
    if ((r -= w[2]) < 0) return made_ptr(h);
    if ((r -= w[3]) < 0) return made_float(h);
    if ((r -= w[4]) < 0) return g_fn->nconst ? g_fn->consts[(h >> 8) % g_fn->nconst] + (u32)((h & 3) == 1) - (u32)((h & 3) == 2) : 1;
    if ((r -= w[5]) < 0) return edge[h % 10];
    return (u32)h;
}
// ---- memory on demand
static std::vector<uint8_t> g_image;
struct Page { u32 p; std::vector<uint8_t> fresh, after; };
static std::vector<Page> g_pages; static std::vector<std::vector<uint8_t>> g_pool;
static void fill(u32 p) {
    uint8_t* d = M + ((u64)p << 12); const u32 a = p << 12; const bool keep = a >= 0x100000 && a < RO_END;
    if (a >= 0x100000 && a < DATA_END && a - 0x100000 + 4096 <= g_image.size() && (keep || (g_seed >> 8) & 1)) { memcpy(d, &g_image[a - 0x100000], 4096); return; }
    for (u32 k = 0; k < 4096; k += 4) { const u32 v = made(hs(a + k, 1)); memcpy(d + k, &v, 4); }
    if (a == 0x2ef000) memcpy(d + 0x4e0, &g_image[a + 0x4e0 - 0x100000], 33 * 4), memset(d + 0x4e0 + 33 * 4, 0, 31 * 4);      // a constant table among the variables: masks of 0..32 bits (the game has no wider fields)
}
static const char* g_phase = ""; static int g_high;       // g_high: a structure pointer near the end of the address space (the PC pointer does not wrap around): no valid object
static void die(const char* what, int code) { printf("DIED %s %s in the %s, seed %llx\n", g_fn ? g_fn->name : "?", what, g_phase, (unsigned long long)g_seed); fflush(stdout); ExitProcess(code); }
static LONG WINAPI fault(EXCEPTION_POINTERS* e) {
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION) {
        const uint8_t* a = (const uint8_t*)e->ExceptionRecord->ExceptionInformation[1];
        if (a >= M && a < M + 0x100010000ull) {
            const u64 off = a - M; const u32 p = (u32)(off >> 12);
            if (off >> 32) { VirtualAlloc((void*)a, 1, MEM_COMMIT, PAGE_READWRITE); g_wild = g_high = 1; return EXCEPTION_CONTINUE_EXECUTION; }
            VirtualAlloc(M + ((u64)p << 12), 4096, MEM_COMMIT, PAGE_READWRITE); fill(p);
            Page pg; pg.p = p; if (!g_pool.empty()) { pg.fresh = std::move(g_pool.back()); g_pool.pop_back(); } pg.fresh.assign(M + ((u64)p << 12), M + ((u64)p << 12) + 4096); g_pages.push_back(std::move(pg));
            if (g_pages.size() > 600) g_over = 1;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        die("crashed", 4);
    }
    if (code == EXCEPTION_INT_DIVIDE_BY_ZERO || code == EXCEPTION_INT_OVERFLOW || code == EXCEPTION_STACK_OVERFLOW || code == EXCEPTION_ILLEGAL_INSTRUCTION) die("crashed", 4);
    return EXCEPTION_CONTINUE_SEARCH;
}
// ---- calls to other functions
struct Rec { u32 addr, r[4], k[8], f[8]; u32 set[4]; };       // set: the argument points to a stack word; which of its bits the original has written
static std::vector<Rec> g_calls; static u32 g_ret_s0; static const std::vector<Rec>* g_ref;      // g_ref: the original's calls while the C++ runs
static const Callee* callee(u32 a) { int lo = 0, hi = NCALLEES - 1; while (lo <= hi) { int m = (lo + hi) / 2; if (CALLEES[m].addr == a) return &CALLEES[m]; if (CALLEES[m].addr < a) lo = m + 1; else hi = m - 1; } return nullptr; }
static bool in_frame(u32 a) { return a < SP0 && a >= SP0 - 0x4000; }
static bool in_heap(u32 a) { return a >= HEAP && a < HEAP + 0x50000; }
static u32 stand_in(const Rec& r) {            // what every called function does: look at the memory its arguments point to, change some of it, return a value
    const size_t n = g_calls.size(); g_calls.push_back(r); if (n > 200) { g_over = 1; return 0; }
    const Callee* k = callee(r.addr); const unsigned ints = k ? k->ints : 1; u64 h = hs(n + 1, 2);
    const Rec& q0 = g_ref && n < g_ref->size() ? (*g_ref)[n] : r;       // an argument that is undefined in the original does not count
    for (int i = 0; i < 4; ++i) if (ints >> i & 1 && !poison(q0.r[i])) {
        const u32 a = r.r[i];
        if (in_heap(a)) { for (u32 j = 0; j < 16; ++j) h = mix(h ^ canon(LD32((a & ~3u) + j * 4))); }
        else if (in_frame(a) && !DEEP) {
            if (!g_ref) { const u32 v = LD32(a & ~3u) ^ POISON; g_calls[n].set[i] = (v & ~0x400000u) == 0 ? 0 : !(v >> 8) ? 0xffu : !(v >> 16) ? 0xffffu : ~0u; }
            const u32 set = g_ref ? q0.set[i] : g_calls[n].set[i], v = LD32(a & ~3u) & set; h = mix(h ^ ((a & 3) ? v >> (a & 3) * 8 & 0xff : canon(v)));
        }
    }
    for (int i = 0; i < 4; ++i) if (ints >> i & 1 && !poison(q0.r[i])) {
        const u32 a = r.r[i]; const u64 q = mix(h + i + 77);
        if (in_heap(a)) { for (int j = 0; j < 2; ++j) if (q >> j & 1) ST32((a & ~3u) + (u32)((q >> (8 + j * 8)) & 15) * 4, made(mix(q + j))); }
        else if (in_frame(a) && (DEEP || q & 1 || (g_ref ? q0.set[i] : g_calls[n].set[i]) != ~0u)) { if (a & 3) ST8(a, made(mix(q))); else ST32(a, made(mix(q))); }
    }
    for (int i = 0; i < 6; ++i) g_x[i] = !k || k->extra >> i & 1 ? (i < 2 ? made(mix(h + 20 + i)) : made_float(mix(h + 20 + i))) : g_poison;
    g_ret_s0 = k && k->ret == 1 ? made_float(mix(h + 5)) : g_poison;
    return k && k->ret ? g_poison : made(mix(h + 9)) & (k ? k->mask : 0xffffffffu);
}
// ---- system calls: recorded and answered like calls to other functions, the same way on both sides (their number stands for the address)
static u32 system_call(u32 number, u32 a, u32 b = 0) { return stand_in(Rec{number, {a, b, 0, 0}, {}, {}, {}}); }
bool svc(CPU& c, u32 n) {
    switch (n) {
    case 0x28: { const u32 v = system_call(n, 0); c.r[0] = v; c.r[1] = v ^ 0x5bd1e995u; return false; }       // the clock: 64 bits
    case 0x0c: c.r[0] = system_call(n, c.r[0], c.r[1]); return false;
    case 0x14: case 0x18: case 0x19: case 0x23: c.r[0] = system_call(n, c.r[0]); return false;
    default: g_wild = 1; return true;                                                                          // no C++ counterpart: such a trial does not count
    }
}
static const u32 TLS = HEAP + 0x3000;
u32 cp15_read(CPU&, u32, u32, u32, u32) { return TLS; }
u64 os_ticks() { const u32 v = system_call(0x28, 0); return (u64)(v ^ 0x5bd1e995u) << 32 | v; }
u32 os_tls() { return TLS; }
u32 os_close(u32 h) { return system_call(0x23, h); }
u32 os_unlock(u32 h) { return system_call(0x14, h); }
u32 os_signal(u32 h) { return system_call(0x18, h); }
u32 os_clear(u32 h) { return system_call(0x19, h); }
u32 os_set_priority(u32 h, u32 q) { return system_call(0x0c, h, q); }
static const OrigFn* orig_of(u32 a) { static std::map<u32, const OrigFn*> t; if (t.empty()) for (int i = 0; i < NORIG; ++i) t[ORIG[i].addr] = &ORIG[i]; auto it = t.find(a); return it == t.end() ? nullptr : it->second; }
static int g_depth;
static u32 run_hand(const Rec& r) {              // C++ side: a call through a pointer that lands on a hand-written function
    if (g_depth > 40) { g_over = 1; return 0; }
    CPU& c = *g_ov_cpu; const CPU old = c; c.r[13] -= 0x40; for (int i = 0; i < 4; ++i) c.r[i] = r.r[i]; for (int i = 0; i < 8; ++i) { c.s.u[i] = r.f[i]; ST32(c.r[13] + 4 * i, r.k[i]); }
    ++g_depth; ov()[r.addr](c); --g_depth; const u32 v = c.r[0]; g_ret_s0 = c.s.u[0]; c = old; return v;
}
u32 guest_call(u32 addr, u32 a0, u32 a1, u32 a2, u32 a3, float f0, float f1, u32 a4, u32 a5, float f2, float f3, u32 a6, u32 a7, float f4, float f5, u32 a8, u32 a9, float f6, float f7, u32 a10, u32 a11) {
    Rec r{addr, {a0, a1, a2, a3}, {a4, a5, a6, a7, a8, a9, a10, a11}, {fb(f0), fb(f1), fb(f2), fb(f3), fb(f4), fb(f5), fb(f6), fb(f7)}};
    if (g_calls.size() > 1000) die("makes calls without end", 3);
    if (DEEP && orig_of(addr) && ov().count(addr)) return run_hand(r);
    const u32 v = stand_in(r); memcpy(&xr, g_x, sizeof xr); return v;
}
float guest_callf(u32 addr, u32 a0, u32 a1, u32 a2, u32 a3, float f0, float f1, u32 a4, u32 a5, float f2, float f3, u32 a6, u32 a7, float f4, float f5, u32 a8, u32 a9, float f6, float f7, u32 a10, u32 a11) {
    guest_call(addr, a0, a1, a2, a3, f0, f1, a4, a5, f2, f3, a6, a7, f4, f5, a8, a9, f6, f7, a10, a11); float f; memcpy(&f, &g_ret_s0, 4); return f;
}
static void run_orig(const OrigFn& o, CPU& c) {
    const u32 back = c.r[14]; struct Lr { CPU& c; u32 v; ~Lr() { c.r[14] = v; } } lr_{c, back}; c.r[14] = SENT;
       // calls leave the translated function with g_call set; a jump out of it without g_call is a call in tail position
    c.pc = o.addr;
    for (int guard = 0;; ++guard) {
        g_call = 0; o.run(c); if (g_over || g_wild) return;
        if (c.pc == SENT && !g_call) return;
        if (guard > 2000) { g_over = 1; return; }
        const bool inside = !g_call && c.pc >= o.addr && c.pc < o.addr + 0x8000 && !callee(c.pc);
        if (inside) continue;                          // a jump table
        if (const OrigFn* q = DEEP ? orig_of(c.pc) : nullptr) {
            if (g_depth > 40) { g_over = 1; return; }
            const bool tail = !g_call; const u32 ret = c.r[14], sp = c.r[13]; ++g_depth; run_orig(*q, c); --g_depth; if (g_over || g_wild) return;
            if (c.r[13] != sp) { g_wild = 1; return; }
            c.r[1] = c.r[2] = c.r[3] = c.r[12] = g_poison; for (int i = q->ret == 1; i < 16; ++i) c.s.u[i] = g_poison;
            if (tail) return; c.pc = ret; continue;
        }
        Rec r{}; r.addr = c.pc; for (int i = 0; i < 4; ++i) r.r[i] = c.r[i]; for (int i = 0; i < 8; ++i) { r.k[i] = LD32(c.r[13] + 4 * i); r.f[i] = c.s.u[i]; }
        c.r[0] = stand_in(r); { const Callee* k = callee(r.addr); const unsigned q = k ? k->clob : 0x3fffff; for (int i = 1; i < 4; ++i) if (q >> i & 1) c.r[i] = g_poison; if (q >> 4 & 1) c.r[12] = g_poison; if (!k || k->ret == 1) c.s.u[0] = g_ret_s0; else if (q >> 6 & 1) c.s.u[0] = g_poison; for (int i = 1; i < 16; ++i) if (q >> (6 + i) & 1) c.s.u[i] = g_poison; }
        { const Callee* k = callee(r.addr); const unsigned x = k ? k->extra : 62; if (x & 1) c.r[0] = g_x[0]; if (x & 2) c.r[1] = g_x[1]; for (int i = 0; i < 4; ++i) if (x >> (2 + i) & 1) c.s.u[i] = g_x[2 + i]; }
        if (g_call) { c.pc = c.r[14]; } else { if (c.r[14] != SENT) g_wild = 1; return; }
    }
}
static bool same(u32 ov, u32 org) { return ov == org || poison(org) || (nan_bits(ov) && nan_bits(org)); }
static volatile u64 g_beat; static volatile bool g_busy;
static DWORD WINAPI watchdog(void*) { u64 last = 0; int n = 0; for (;;) { Sleep(500); if (g_beat == last && g_busy) { if (++n >= 20) die("does not return", 3); } else { n = 0; last = g_beat; } } }

// ---- comparison of a run (its calls g_calls, registers c2 and the memory as it is now) with the original's (calls k1, registers c1, memory after it in the pages' `after`)
static bool same_arg(u32 a, u32 b) { return same(a, b) || (DEEP && in_frame(a) && in_frame(b)); }      // (hand-written code has its local variables elsewhere)
static const char* const XN[] = {"r0", "r1", "s0", "s1", "s2", "s3"};
static void compare(const OrigFn& o, const CPU& c1, const CPU& c2, const std::vector<Rec>& k1, size_t np, char (&msg)[400]) {
    for (size_t i = 0; !msg[0] && i < std::max(k1.size(), g_calls.size()); ++i) {
        if (i >= k1.size()) { snprintf(msg, sizeof msg, "call %zu: C++ calls %06x, original makes only %zu calls", i, g_calls[i].addr, k1.size()); break; }
        if (i >= g_calls.size()) { snprintf(msg, sizeof msg, "call %zu: original calls %06x, C++ makes only %zu calls", i, k1[i].addr, g_calls.size()); break; }
        const Rec &x = g_calls[i], &y = k1[i]; if (x.addr != y.addr) { snprintf(msg, sizeof msg, "call %zu: C++ calls %06x, original %06x", i, x.addr, y.addr); break; }
        const Callee* k = callee(y.addr);
        auto chk = [&](const char* w, int n, u32 a, u32 b, bool need) { if (!msg[0] && (need || (!k && a != 0)) && !same_arg(a, b)) snprintf(msg, sizeof msg, "call %zu (%06x) argument %s%d: C++ %08x, original %08x", i, y.addr, w, n, a, b); };
        for (int n = 0; n < 4; ++n) if (k || y.r[n] != y.addr) chk("r", n, x.r[n], y.r[n], k ? k->ints >> n & 1 : !DEEP || n == 0);   // (a person writing a virtual call leaves out arguments the callee does not take)
        for (int n = 0; n < 8; ++n) chk("f", n, x.f[n], y.f[n], k && (k->floats >> n & 1));
        for (int n = 0; n < 8; ++n) if (!(k && k->esc && (x.k[n] == 0 || y.k[n] == SENT))) chk("stack", n, x.k[n], y.k[n], k && n < (int)k->nstk);
    }
    if (!msg[0]) { const u32 a = o.ret == 1 ? c2.s.u[0] : c2.r[0], b = o.ret == 1 ? c1.s.u[0] : c1.r[0]; if (o.ret != 2 && !same_arg(a & o.mask, poison(b) ? b : b & o.mask)) snprintf(msg, sizeof msg, "result: C++ %08x, original %08x", a, b); }
    for (int i = 0; !msg[0] && i < 6; ++i) if (o.extra >> i & 1) { const u32 a = i < 2 ? c2.r[i] : c2.s.u[i - 2], b = i < 2 ? c1.r[i] : c1.s.u[i - 2]; if (!same_arg(a, b)) snprintf(msg, sizeof msg, "extra result %s: C++ %08x, original %08x", XN[i], a, b); }
    for (size_t i = 0; !msg[0] && i < g_pages.size(); ++i) {
        Page& pg = g_pages[i]; const uint8_t* a = M + ((u64)pg.p << 12); const uint8_t* b = i < np ? pg.after.data() : pg.fresh.data(); if (!memcmp(a, b, 4096)) continue;
        for (u32 k = 0; k < 4096; k += 4) { const u32 ad = (pg.p << 12) + k; u32 x, y, z; memcpy(&x, a + k, 4); memcpy(&y, b + k, 4); memcpy(&z, pg.fresh.data() + k, 4);
            if (!same_arg(x, y) && !in_frame(ad)) { snprintf(msg, sizeof msg, "memory %08x: C++ %08x, original %08x (before: %08x)", ad, x, y, z); break; } }
    }
}

int main(int argc, char** argv) {                      // fuzz <code.bin> <trials> <first function index> [only this name] [only this seed]
    const int trials = atoi(argv[2]), from = atoi(argv[3]); const char* only = argc > 4 ? argv[4] : nullptr; const u64 one = argc > 5 ? strtoull(argv[5], nullptr, 16) : 0;
    { FILE* f = fopen(argv[1], "rb"); if (!f) return 1; fseek(f, 0, SEEK_END); g_image.resize(ftell(f)); fseek(f, 0, SEEK_SET); fread(g_image.data(), 1, g_image.size(), f); fclose(f); }
    M = (uint8_t*)VirtualAlloc(nullptr, 0x100010000ull, MEM_RESERVE, PAGE_NOACCESS); AddVectoredExceptionHandler(1, fault); CreateThread(nullptr, 0, watchdog, nullptr, 0, nullptr);
    const int to = getenv("FUZZ_TO") ? atoi(getenv("FUZZ_TO")) : NORIG;
    for (int fi = from; fi < to; ++fi) {
        const OrigFn& o = ORIG[fi]; if (only && strcmp(only, o.name)) continue;
        auto it = ov().find(o.addr); if (it == ov().end()) { if (!strncmp(o.name, "helper_", 7)) printf("FN %s ok trials 0 skipped 0 blocks 0/0\n", o.name); else printf("FN %s BAD missing\n", o.name); continue; }
        g_fn = &o; int bad = 0, done = 0, skipped = 0, undefd = 0; std::string first;
        for (int t = 0; t < trials && bad < 5; ++t) {
            g_seed = one ? one : mix(((u64)o.addr << 32) + t); g_profile = (int)((g_seed >> 16) % 6); ++g_beat; g_over = g_wild = g_bk = g_depth = 0; g_poison = POISON; g_calls.clear(); g_busy = true;
            CPU c0; memset(&c0, 0, sizeof c0);
            for (int i = 0; i < 16; ++i) c0.r[i] = POISON; for (int i = 0; i < 64; ++i) c0.s.u[i] = POISON;
            for (int i = 0; i < 4; ++i) if (o.ints >> i & 1) c0.r[i] = hs(i, 3) % 100 < (i == 0 ? 75u : 30u) ? made_ptr(hs(i, 4)) : made(hs(i, 5));
            for (int i = 0; i < 16; ++i) if (o.floats >> i & 1) c0.s.u[i] = made_float(hs(i, 6));
            c0.r[13] = SP0; c0.r[14] = SENT;
            CPU c1 = c0; g_phase = "original"; run_orig(o, c1);
            char msg[400]; msg[0] = 0;
            if (g_over || g_wild) ++skipped;
            else {
                const std::vector<Rec> k1 = g_calls; g_calls.clear(); const size_t np = g_pages.size();
                for (size_t i = 0; i < np; ++i) { Page& pg = g_pages[i]; uint8_t* m = M + ((u64)pg.p << 12); pg.after.assign(m, m + 4096); memcpy(m, pg.fresh.data(), 4096); }
                CPU c2 = c0; g_ov_cpu = &c2; g_phase = "C++"; g_over = 0; g_ref = &k1; it->second(c2); g_ref = nullptr; g_ov_cpu = nullptr;
                bool text = false;
                for (size_t i = 0; i < g_pages.size() && !text; ++i) { Page& pg = g_pages[i]; const u32 a = pg.p << 12; if (a >= 0x100000 && a < RO_END && i < np && memcmp(pg.after.data(), pg.fresh.data(), 4096)) text = true; }
                if (text || g_wild) ++skipped;                    // wrote over program constants: the C++ has those built in
                else {
                    ++done; compare(o, c1, c2, k1, np, msg);
                    if (msg[0]) {                  // is the original itself defined here? run it again with other values in the registers that are undefined: a trial where it then differs proves nothing
                        char m2[400]; m2[0] = 0; for (size_t i = 0; i < g_pages.size(); ++i) { Page& pg = g_pages[i]; memcpy(M + ((u64)pg.p << 12), pg.fresh.data(), 4096); }
                        const std::vector<Rec> kc = g_calls; g_calls.clear(); CPU c3 = c0; for (u32& r : c3.r) if (r == POISON) r = POISON2; for (u32& r : c3.s.u) if (r == POISON) r = POISON2;
                        g_poison = POISON2; g_phase = "original (2nd run)"; g_over = g_wild = g_bk = 0; g_ref = &k1; run_orig(o, c3); g_ref = nullptr; g_poison = POISON; compare(o, c1, c3, k1, np, m2);
                        if (m2[0] || g_over || g_wild) { if (one) printf("undefined in the original: %s\n", m2); else msg[0] = 0; --done; ++undefd; } g_calls = kc;
                    }
                    if (msg[0]) { ++bad; if (first.empty()) { char s[64]; snprintf(s, sizeof s, "seed %llx: ", (unsigned long long)g_seed); first = std::string(s) + msg; }
                        if (one) { printf("%s\n  original calls:", msg); for (auto& r : k1) printf(" %06x(%x %x %x %x|%x %x)", r.addr, r.r[0], r.r[1], r.r[2], r.r[3], r.f[0], r.k[0]); printf("\n  C++ calls:     "); for (auto& r : g_calls) printf(" %06x(%x %x %x %x|%x %x)", r.addr, r.r[0], r.r[1], r.r[2], r.r[3], r.f[0], r.k[0]);
                            printf("\n  arguments %x %x %x %x f0 %x\n", c0.r[0], c0.r[1], c0.r[2], c0.r[3], c0.s.u[0]); } }
                }
            }
            g_phase = "clean-up"; if (g_high) { VirtualFree(M + 0x100000000ull, 0x10000, MEM_DECOMMIT); g_high = 0; }
            for (Page& pg : g_pages) { VirtualFree(M + ((u64)pg.p << 12), 4096, MEM_DECOMMIT); g_pool.push_back(std::move(pg.fresh)); } g_pages.clear(); if (g_pool.size() > 4000) g_pool.clear();
            g_busy = false; if (one) break;
        }
        int cv = 0; for (int i = 0; i < o.ncov; ++i) cv += g_cov[o.cov0 + i];
        printf("FN %s %s trials %d skipped %d blocks %d/%d undefined %d %s\n", o.name, bad ? "BAD" : "ok", done, skipped, cv, o.ncov, undefd, first.c_str()); fflush(stdout);
    }
    return 0;
}
