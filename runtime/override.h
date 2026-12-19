// Function overrides: hand-written C++ that replaces a translated guest function. Used by the gradual decompilation in decomp/ (kept
// out of the repository). Hand-written; contains no game data.
#pragma once
#include "rt.h"
typedef void (*OverrideFn)(CPU&);
void override_register(uint32_t pc, OverrideFn fn, const char* name);
bool override_run(CPU& c);                 // runs the override for c.pc if there is one (and DENPA_NO_OVERRIDE is not set)
extern unsigned g_override_count;
extern uint32_t g_ov_skip_once;            // run the translated code (not the override) the next time this address is dispatched
bool shadow_enabled();
void shadow_run(CPU& c, OverrideFn fn, const char* name, uint32_t addr);   // DENPA_SHADOW=1: run override and original from the same state and compare
extern CPU* g_ov_cpu;                      // the CPU an override is running on
// Run translated guest code from inside an override and return r0 (for callees not decompiled yet). Do not use for code that blocks or waits.
uint32_t guest_call(uint32_t addr, uint32_t a0 = 0, uint32_t a1 = 0, uint32_t a2 = 0, uint32_t a3 = 0, float f0 = 0.0f, float f1 = 0.0f, uint32_t a4 = 0, uint32_t a5 = 0, float f2 = 0.0f, float f3 = 0.0f, uint32_t a6 = 0, uint32_t a7 = 0, float f4 = 0.0f, float f5 = 0.0f, uint32_t a8 = 0, uint32_t a9 = 0, float f6 = 0.0f, float f7 = 0.0f, uint32_t a10 = 0, uint32_t a11 = 0);   // f0.. go in s0.. (hard-float convention); a4.. on the stack
extern bool g_ov_quiet;     // set while a hand-decompiled function called directly from a generated one runs: its own calls are not the caller's
float guest_callf(uint32_t addr, uint32_t a0 = 0, uint32_t a1 = 0, uint32_t a2 = 0, uint32_t a3 = 0, float f0 = 0.0f, float f1 = 0.0f, uint32_t a4 = 0, uint32_t a5 = 0, float f2 = 0.0f, float f3 = 0.0f, uint32_t a6 = 0, uint32_t a7 = 0, float f4 = 0.0f, float f5 = 0.0f, uint32_t a8 = 0, uint32_t a9 = 0, float f6 = 0.0f, float f7 = 0.0f, uint32_t a10 = 0, uint32_t a11 = 0);   // the same for a function that returns a float (s0)
// DECOMP(0x20d830, FrameRateIs60) { ... DECOMP_RETURN; }  : the function body gets the CPU state: arguments in c.r[0..3], result in c.r[0]
#define DECOMP(addr, name) static void name(CPU& c); \
    static struct name##_registrar { name##_registrar() { override_register(addr, name, #name); } } name##_instance; \
    static void name(CPU& c)
#define DECOMP_RETURN do { c.pc = c.r[14]; return; } while (0)

extern bool g_ov_ret_float;                 // the override that just ran returns a float (in s0)
