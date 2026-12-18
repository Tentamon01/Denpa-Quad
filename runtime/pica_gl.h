// OpenGL back end for the PICA200 GPU. Hand-written; no game data.
#pragma once
#include <cstdint>
#include <cstddef>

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

bool pica_gl_init(struct HWND__* window = nullptr);   // window: create the context on the game window (needed to show the high-resolution picture from the GPU)                                      // creates a hidden GL context
void pica_gl_draw(const PicaHost& h, uint32_t trigger);   // trigger = 0x22E (arrays) or 0x22F (indexed)
void pica_gl_memfill(uint32_t va_start, uint32_t va_end, uint32_t value);
void pica_gl_flush(const PicaHost& h, uint32_t va, uint32_t bytes);  // write render targets overlapping the range to guest memory
bool pica_gl_ready();
void pica_gl_reset();                                     // forget render targets (after a save state is loaded)
void pica_gl_prof_reset();                               // DENPA_PROFILE_FROM support
void pica_gl_set_scale(int s);                           // internal resolution multiplier 1..5 (render targets are re-created)
int pica_gl_scale();
void pica_gl_set_filter(int f);                          // 0 original, 1 bilinear, 2 trilinear + anisotropic (3D draws only)
void pica_gl_capture(uint32_t src_va, uint32_t w, uint32_t h, uint32_t dst_key, bool flip);   // display transfer: keep the high-resolution image for an LCD buffer
void pica_gl_invalidate_capture(uint32_t key);
void pica_gl_forget_captures();
bool pica_gl_present(struct HWND__* win, uint32_t key_top, uint32_t key_bot);   // show both screens from the GPU; false = compose on the CPU instead
bool pica_gl_read_screen(uint32_t key, uint32_t screen_w, uint32_t* dst, size_t stride);   // high-resolution pixels of an LCD buffer, screen orientation
void pica_gl_trace(bool on);                              // log every draw while on (debugging)
