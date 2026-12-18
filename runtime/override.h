// Function overrides: hand-written C++ that replaces a translated guest function. Used by the gradual decompilation in decomp/ (kept
// out of the repository). Hand-written; contains no game data.
#pragma once
#include "rt.h"
typedef void (*OverrideFn)(CPU&);
void override_register(uint32_t pc, OverrideFn fn, const char* name);
bool override_run(CPU& c);                 // runs the override for c.pc if there is one (and DENPA_NO_OVERRIDE is not set)
extern unsigned g_override_count;
// DECOMP(0x20d830, FrameRateIs60) { ... DECOMP_RETURN; }  : the function body gets the CPU state: arguments in c.r[0..3], result in c.r[0]
#define DECOMP(addr, name) static void name(CPU& c); \
    static struct name##_registrar { name##_registrar() { override_register(addr, name, #name); } } name##_instance; \
    static void name(CPU& c)
#define DECOMP_RETURN do { c.pc = c.r[14]; return; } while (0)
