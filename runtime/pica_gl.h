// OpenGL back end for the PICA200 GPU. Hand-written; no game data.
#pragma once
#include <cstdint>

struct PicaHost {
    uint8_t* mem;                         // base of the emulated address space
    const uint32_t* regs;                 // 0x10000 PICA registers
    const uint32_t* code;                 // 512 vertex shader words
    const uint32_t* swizzle;              // 128 operand descriptors
    const float (*uniforms)[4];           // 96 float uniforms (x,y,z,w)
    const float (*fixed_attr)[4];         // 12 fixed (default) vertex attributes, set through regs 0x232-0x235
    const uint32_t* gs_code;              // geometry shader unit: 4096 words, its own descriptors and uniforms
    const uint32_t* gs_swizzle;
    const float (*gs_uniforms)[4];
    uint32_t (*phys_to_va)(uint32_t);
    bool (*in_range)(uint32_t, uint32_t);
};

bool pica_gl_init();                                      // creates a hidden GL context
void pica_gl_draw(const PicaHost& h, uint32_t trigger);   // trigger = 0x22E (arrays) or 0x22F (indexed)
void pica_gl_memfill(uint32_t va_start, uint32_t va_end, uint32_t value);
void pica_gl_flush(const PicaHost& h, uint32_t va, uint32_t bytes);  // write render targets overlapping the range to guest memory
bool pica_gl_ready();
void pica_gl_reset();                                     // forget render targets (after a save state is loaded)
void pica_gl_prof_reset();                               // DENPA_PROFILE_FROM support
void pica_gl_trace(bool on);                              // log every draw while on (debugging)
