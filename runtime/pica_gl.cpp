// OpenGL renderer for the PICA200: CPU vertex shader interpreter, GL rasterisation,
// TEV combiner in a GLSL uber-shader, texture decoding. Hand-written; no game data.
#define _CRT_SECURE_NO_WARNINGS
#define NOMINMAX
#include <windows.h>
#include <intrin.h>
#include <GL/gl.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
#include <map>
#include <unordered_map>
#include <string>
#include <algorithm>
#include <array>
#include <set>
#include "pica_gl.h"

// ------------------------------------------------------------------ GL loader
#define GLAPI_LIST(X) \
    X(PFNGLCREATESHADERPROC, glCreateShader) X(PFNGLSHADERSOURCEPROC, glShaderSource) X(PFNGLCOMPILESHADERPROC, glCompileShader) \
    X(PFNGLGETSHADERIVPROC, glGetShaderiv) X(PFNGLGETSHADERINFOLOGPROC, glGetShaderInfoLog) X(PFNGLCREATEPROGRAMPROC, glCreateProgram) \
    X(PFNGLATTACHSHADERPROC, glAttachShader) X(PFNGLLINKPROGRAMPROC, glLinkProgram) X(PFNGLGETPROGRAMIVPROC, glGetProgramiv) \
    X(PFNGLGETPROGRAMINFOLOGPROC, glGetProgramInfoLog) X(PFNGLUSEPROGRAMPROC, glUseProgram) X(PFNGLGETUNIFORMLOCATIONPROC, glGetUniformLocation) \
    X(PFNGLUNIFORM1IPROC, glUniform1i) X(PFNGLUNIFORM1FPROC, glUniform1f) X(PFNGLUNIFORM1IVPROC, glUniform1iv) X(PFNGLUNIFORM4FVPROC, glUniform4fv) X(PFNGLUNIFORM4FPROC, glUniform4f) \
    X(PFNGLGENBUFFERSPROC, glGenBuffers) X(PFNGLBINDBUFFERPROC, glBindBuffer) X(PFNGLBUFFERDATAPROC, glBufferData) \
    X(PFNGLGENVERTEXARRAYSPROC, glGenVertexArrays) X(PFNGLBINDVERTEXARRAYPROC, glBindVertexArray) \
    X(PFNGLENABLEVERTEXATTRIBARRAYPROC, glEnableVertexAttribArray) X(PFNGLDISABLEVERTEXATTRIBARRAYPROC, glDisableVertexAttribArray) X(PFNGLVERTEXATTRIBPOINTERPROC, glVertexAttribPointer) \
    X(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers) X(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer) \
    X(PFNGLFRAMEBUFFERTEXTURE2DPROC, glFramebufferTexture2D) X(PFNGLFRAMEBUFFERRENDERBUFFERPROC, glFramebufferRenderbuffer) \
    X(PFNGLGENRENDERBUFFERSPROC, glGenRenderbuffers) X(PFNGLBINDRENDERBUFFERPROC, glBindRenderbuffer) \
    X(PFNGLRENDERBUFFERSTORAGEPROC, glRenderbufferStorage) X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, glCheckFramebufferStatus) \
    X(PFNGLACTIVETEXTUREPROC, glActiveTexture) X(PFNGLBLENDFUNCSEPARATEPROC, glBlendFuncSeparate) \
    X(PFNGLBLENDEQUATIONSEPARATEPROC, glBlendEquationSeparate) X(PFNGLBLENDCOLORPROC, glBlendColor) \
    X(PFNGLDELETEFRAMEBUFFERSPROC, glDeleteFramebuffers) X(PFNGLDELETERENDERBUFFERSPROC, glDeleteRenderbuffers)
#include "glext_min.h"
typedef void(APIENTRY* PFNGLDISABLEVERTEXATTRIBARRAYPROC)(GLuint);
typedef void(APIENTRY* PFNGLGETPROGRAMBINARYPROC)(GLuint, GLsizei, GLsizei*, GLenum*, void*);
typedef void(APIENTRY* PFNGLPROGRAMBINARYPROC)(GLuint, GLenum, const void*, GLsizei);
typedef void(APIENTRY* PFNGLPROGRAMPARAMETERIPROC)(GLuint, GLenum, GLint);
typedef void(APIENTRY* PFNGLBLITFRAMEBUFFERPROC)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
typedef void(APIENTRY* PFNGLGENERATEMIPMAPPROC)(GLenum);
static PFNGLBLITFRAMEBUFFERPROC p_glBlitFramebuffer; static PFNGLGENERATEMIPMAPPROC p_glGenerateMipmap;
#define GL_READ_FRAMEBUFFER_ 0x8CA8
#define GL_DRAW_FRAMEBUFFER_ 0x8CA9
static PFNGLGETPROGRAMBINARYPROC p_glGetProgramBinary; static PFNGLPROGRAMBINARYPROC p_glProgramBinary; static PFNGLPROGRAMPARAMETERIPROC p_glProgramParameteri;
static uint64_t g_cache_salt = 0;                  // hash of the fragment shader source + GPU/driver strings: binaries from other setups are ignored
#ifndef GL_ELEMENT_ARRAY_BUFFER
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#endif
#define X(T, N) static T N;
GLAPI_LIST(X)
#undef X
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_MIRRORED_REPEAT
#define GL_MIRRORED_REPEAT 0x8370
#endif
#ifndef GL_CLAMP_TO_BORDER
#define GL_CLAMP_TO_BORDER 0x812D
#endif

static bool g_ready = false;
static GLuint g_fs_shader = 0, cur_prog = 0;
static HWND g_hwnd; static HDC g_dc; static HGLRC g_rc;

// ------------------------------------------------------------------ helpers
static float f24(uint32_t v) {            // PICA float24 (1 sign, 7 exponent, 16 mantissa)
    v &= 0xFFFFFF;
    if (!(v & 0x7FFFFF)) return 0.0f;
    uint32_t sign = (v >> 23) & 1, exp = (v >> 16) & 0x7F, man = v & 0xFFFF;
    if (exp == 0x7F) { return sign ? -INFINITY : INFINITY; }
    uint32_t bits = (sign << 31) | ((exp - 63 + 127) << 23) | (man << 7);
    float f; memcpy(&f, &bits, 4); return f;
}
static uint32_t morton8(uint32_t x, uint32_t y) {   // 8x8 tile interleave
    uint32_t m = 0;
    for (uint32_t b = 0; b < 3; ++b) { m |= ((x >> b) & 1) << (b * 2); m |= ((y >> b) & 1) << (b * 2 + 1); }
    return m;
}
static uint32_t tiled_index(uint32_t x, uint32_t y, uint32_t width) {   // pixel index in 8x8-tiled layout
    return ((y >> 3) * (width >> 3) + (x >> 3)) * 64 + morton8(x & 7, y & 7);
}

// ------------------------------------------------------------------ shader VM
struct VSOut { float v[16][4]; };
static uint64_t g_vm_instructions = 0;                      // shader instructions executed (profiling)

struct Vm {
    const PicaHost* h;
    float in[16][4]; float tmp[16][4]; float out[16][4];
    int32_t a0 = 0, a1 = 0, aL = 0;
    bool cx = false, cy = false;
    bool ended = false, broke = false;
    uint32_t code_size = 512;
    // geometry shader: vertices kept by EMIT, finished triangles are appended to emitted
    unsigned em_vertex = 0; bool em_prim = false, em_winding = false; VSOut em_buf[4]; std::vector<VSOut>* emitted = nullptr;
    uint32_t bool_u; uint32_t int_u[4];

    static float mulz(float a, float b) { return (a == 0.0f || b == 0.0f) ? 0.0f : a * b; }

    const float* src(unsigned id, unsigned idx) {
        if (id < 16) return in[id];
        if (id < 32) return tmp[id - 16];
        int reg = (int)(id - 32);
        if (idx == 1) reg += a0; else if (idx == 2) reg += a1; else if (idx == 3) reg += aL;
        reg &= 0x7F; if (reg >= 96) { static const float z[4] = {0, 0, 0, 1}; return z; }
        return h->uniforms[reg];
    }
    static void swz(const float* q, uint32_t selbits, bool neg, float r[4]) {
        for (int c = 0; c < 4; ++c) { unsigned s = (selbits >> ((3 - c) * 2)) & 3; r[c] = neg ? -q[s] : q[s]; }
    }
    bool cond(uint32_t ins) {
        unsigned op = (ins >> 22) & 3; bool refy = (ins >> 24) & 1, refx = (ins >> 25) & 1;
        bool rx = (refx == cx), ry = (refy == cy);
        switch (op) { case 0: return rx || ry; case 1: return rx && ry; case 2: return rx; default: return ry; }
    }
    void run_range(uint32_t pc, uint32_t count, int depth) {
        uint32_t end = pc + count;
        while (pc < end && !ended && !broke && pc < code_size) {
            uint32_t ins = h->code[pc]; unsigned op = ins >> 26; cur_pc = pc; ++ninstr;
            if (trace && (op < 0x30 && (op >= 0x21 && op <= 0x2D))) printf("      pc %03x flow op %02x ins %08x a0 %d aL %d cmp %d%d\n", pc, op, ins, a0, aL, cx, cy);
            if (op >= 0x38) { mad(ins); pc++; continue; }
            if (op >= 0x30) { mad(ins); pc++; continue; }
            uint32_t dest_off = (ins >> 10) & 0xFFF, num = ins & 0xFF;
            switch (op) {
            case 0x21: pc++; break;                                                            // NOP
            case 0x22: ended = true; return;                                                   // END
            case 0x23: if (cond(ins)) broke = true; pc++; break;                               // BREAKC
            case 0x24: if (depth < 16) run_range(dest_off, num, depth + 1); pc++; break;       // CALL
            case 0x25: if (cond(ins) && depth < 16) run_range(dest_off, num, depth + 1); pc++; break;     // CALLC
            case 0x26: if (((bool_u >> ((ins >> 22) & 15)) & 1) && depth < 16) run_range(dest_off, num, depth + 1); pc++; break; // CALLU
            case 0x27: case 0x28: {                                                            // IFU / IFC
                bool c = op == 0x27 ? ((bool_u >> ((ins >> 22) & 15)) & 1) : cond(ins);
                if (depth < 16) {
                    if (c) run_range(pc + 1, dest_off - (pc + 1), depth + 1);
                    else if (num) run_range(dest_off, num, depth + 1);
                }
                pc = dest_off + num; break;
            }
            case 0x29: {                                                                       // LOOP
                uint32_t u = int_u[(ins >> 22) & 3];
                uint32_t iters = (u & 0xFF) + 1; int32_t init = (u >> 8) & 0xFF, inc = (u >> 16) & 0xFF;
                int32_t saved = aL; aL = init;
                for (uint32_t i = 0; i < iters && !ended; ++i) {
                    if (depth < 16) run_range(pc + 1, dest_off - pc, depth + 1);
                    aL += inc; if (broke) { broke = false; break; }
                }
                aL = saved; pc = dest_off + 1; break;
            }
            case 0x2B: em_vertex = (ins >> 24) & 3; em_prim = (ins >> 23) & 1; em_winding = (ins >> 22) & 1; pc++; break;   // SETEMIT
            case 0x2A:                                                                         // EMIT
                if (emitted) {
                    memcpy(&em_buf[em_vertex], out, sizeof out);
                    if (em_prim) for (int k = 0; k < 3; ++k) emitted->push_back(em_buf[em_winding ? 2 - k : k]);
                }
                pc++; break;
            case 0x2C: if (cond(ins)) { pc = dest_off; } else pc++; break;                     // JMPC
            case 0x2D: if (((bool_u >> ((ins >> 22) & 15)) & 1) == !(num & 1)) pc = dest_off; else pc++; break; // JMPU
            default: basic(ins); pc++; break;
            }
        }
    }
    bool trace = false; uint32_t cur_pc = 0; uint64_t ninstr = 0;
    void write(uint32_t ins, unsigned dest, unsigned mask, const float r[4]) {
        float* d = dest < 16 ? out[dest] : tmp[(dest - 16) & 15];
        for (int c = 0; c < 4; ++c) if (mask & (8 >> c)) d[c] = r[c];
        if (trace) printf("      pc %03x op %02x ins %08x -> %s%u mask %x = %g %g %g %g\n", cur_pc, ins >> 26, ins, dest < 16 ? "o" : "r", dest & 15, mask, r[0], r[1], r[2], r[3]);
    }
    void mad(uint32_t ins) {
        bool inv = (ins >> 29) == 7 ? false : true;     // 0x38-0x3F = MAD, 0x30-0x37 = MADI
        unsigned op = ins >> 26; inv = op < 0x38;
        uint32_t desc = h->swizzle[ins & 0x1F];
        unsigned src3id = inv ? ((ins >> 5) & 0x7F) : ((ins >> 5) & 0x1F);
        unsigned src2id = inv ? ((ins >> 12) & 0x1F) : ((ins >> 10) & 0x7F);
        unsigned src1id = (ins >> 17) & 0x1F, idx = (ins >> 22) & 3, dest = (ins >> 24) & 0x1F;
        float a[4], b[4], c[4];
        swz(src(src1id, 0), (desc >> 5) & 255, (desc >> 4) & 1, a);
        swz(src(src2id, inv ? 0 : idx), (desc >> 14) & 255, (desc >> 13) & 1, b);
        swz(src(src3id, inv ? idx : 0), (desc >> 23) & 255, (desc >> 22) & 1, c);
        // MADI: src1,src2 registers only (5 bit); src3 may be uniform. MAD: src2 may be uniform.
        float r[4]; for (int i = 0; i < 4; ++i) r[i] = mulz(a[i], b[i]) + c[i];
        write(ins, dest, desc & 15, r);
    }
    void basic(uint32_t ins) {
        unsigned op = ins >> 26;
        bool inverted = op == 0x18 || op == 0x19 || op == 0x1A || op == 0x1B;
        uint32_t desc = h->swizzle[ins & 0x7F];
        unsigned src1id = inverted ? ((ins >> 14) & 0x1F) : ((ins >> 12) & 0x7F);
        unsigned src2id = inverted ? ((ins >> 7) & 0x7F) : ((ins >> 7) & 0x1F);
        unsigned idx = (ins >> 19) & 3, dest = (ins >> 21) & 0x1F;
        float a[4], b[4] = {0, 0, 0, 0};
        swz(src(src1id, inverted ? 0 : idx), (desc >> 5) & 255, (desc >> 4) & 1, a);
        swz(src(src2id, inverted ? idx : 0), (desc >> 14) & 255, (desc >> 13) & 1, b);
        float r[4] = {0, 0, 0, 0}; unsigned mask = desc & 15;
        switch (op) {
        case 0x00: for (int i = 0; i < 4; ++i) r[i] = a[i] + b[i]; break;
        case 0x01: { float d = mulz(a[0], b[0]) + mulz(a[1], b[1]) + mulz(a[2], b[2]); r[0] = r[1] = r[2] = r[3] = d; break; }
        case 0x02: { float d = mulz(a[0], b[0]) + mulz(a[1], b[1]) + mulz(a[2], b[2]) + mulz(a[3], b[3]); r[0] = r[1] = r[2] = r[3] = d; break; }
        case 0x03: case 0x18: { float d = mulz(a[0], b[0]) + mulz(a[1], b[1]) + mulz(a[2], b[2]) + b[3]; r[0] = r[1] = r[2] = r[3] = d; break; }
        case 0x04: case 0x19: r[0] = 1; r[1] = mulz(a[1], b[1]); r[2] = a[2]; r[3] = b[3]; break;      // DST
        case 0x05: { float v = exp2f(a[0]); r[0] = r[1] = r[2] = r[3] = v; break; }
        case 0x06: { float v = log2f(a[0]); r[0] = r[1] = r[2] = r[3] = v; break; }
        case 0x08: for (int i = 0; i < 4; ++i) r[i] = mulz(a[i], b[i]); break;
        case 0x09: case 0x1A: for (int i = 0; i < 4; ++i) r[i] = a[i] >= b[i] ? 1.0f : 0.0f; break;
        case 0x0A: case 0x1B: for (int i = 0; i < 4; ++i) r[i] = a[i] < b[i] ? 1.0f : 0.0f; break;
        case 0x0B: for (int i = 0; i < 4; ++i) r[i] = floorf(a[i]); break;
        case 0x0C: for (int i = 0; i < 4; ++i) r[i] = a[i] > b[i] ? a[i] : b[i]; break;
        case 0x0D: for (int i = 0; i < 4; ++i) r[i] = a[i] < b[i] ? a[i] : b[i]; break;
        case 0x0E: { float v = 1.0f / a[0]; r[0] = r[1] = r[2] = r[3] = v; break; }
        case 0x0F: { float v = 1.0f / sqrtf(a[0]); r[0] = r[1] = r[2] = r[3] = v; break; }
        case 0x12:                                                                                    // MOVA
            if (mask & 8) a0 = (int32_t)std::max(-128.0f, std::min(127.0f, a[0]));
            if (mask & 4) a1 = (int32_t)std::max(-128.0f, std::min(127.0f, a[1]));
            return;
        case 0x13: memcpy(r, a, 16); break;
        case 0x2E: case 0x2F: {                                                                       // CMP
            unsigned ox = (ins >> 24) & 7, oy = (ins >> 21) & 7;
            auto cmp = [](unsigned o, float x, float y) { switch (o) { case 0: return x == y; case 1: return x != y; case 2: return x < y; case 3: return x <= y; case 4: return x > y; default: return x >= y; } };
            cx = cmp(ox, a[0], b[0]); cy = cmp(oy, a[1], b[1]); return;
        }
        case 0x07: break;                                                                              // LITP: unsupported
        default: break;
        }
        write(ins, dest, mask, r);
    }
};


// ------------------------------------------------------------------ vertex shaders on the GPU
// The PICA vertex shader program is translated to GLSL once (per distinct program) and runs as a normal GL vertex shader.
// Anything the translator cannot express (END inside a called function, odd jumps, ...) falls back to the CPU interpreter.
static const bool g_exact_mul = getenv("DENPA_EXACT_MUL") != nullptr;   // keep the PICA rule 0 * inf = 0 (slower to compile)
struct VsGen {
    const uint32_t* code; const uint32_t* swz;
    bool fail = false, in_fn = false; int why = 0; int loop_depth = 0, uid = 0;
    std::string defs; std::set<uint32_t> done, active;
    static std::string num(unsigned v) { return std::to_string(v); }
    std::string src(unsigned id, unsigned idx) {
        if (id < 16) return "vin[" + num(id) + "]";
        if (id < 32) return "rt[" + num(id - 16) + "]";
        unsigned reg = id - 32;
        if (idx == 0) return reg >= 96 ? "vec4(0.0,0.0,0.0,1.0)" : "fu[" + num(reg) + "]";
        return "fuo(" + num(reg) + "," + (idx == 1 ? "a0" : idx == 2 ? "a1" : "aL") + ")";
    }
    std::string operand(unsigned id, unsigned idx, uint32_t sel, bool neg) {
        std::string s; for (int c = 0; c < 4; ++c) s += "xyzw"[(sel >> ((3 - c) * 2)) & 3];
        return std::string(neg ? "(-(" : "((") + src(id, idx) + ")." + s + ")";
    }
    std::string wr(unsigned dest, unsigned mask, const char* r) {
        std::string d = dest < 16 ? "vo[" + num(dest) + "]" : "rt[" + num((dest - 16) & 15) + "]";
        if (mask == 15) return d + " = " + r + ";\n";
        std::string t; for (int c = 0; c < 4; ++c) if (mask & (8 >> c)) t += d + "." + "xyzw"[c] + " = " + r + "." + "xyzw"[c] + "; ";
        return t + "\n";
    }
    std::string cond(uint32_t ins) {
        unsigned op = (ins >> 22) & 3; bool refy = (ins >> 24) & 1, refx = (ins >> 25) & 1;
        std::string rx = std::string("(cx == ") + (refx ? "true" : "false") + ")", ry = std::string("(cy == ") + (refy ? "true" : "false") + ")";
        switch (op) { case 0: return "(" + rx + " || " + ry + ")"; case 1: return "(" + rx + " && " + ry + ")"; case 2: return rx; default: return ry; }
    }
    std::string ubit(uint32_t ins) { return "(((bu >> " + num((ins >> 22) & 15) + ") & 1) != 0)"; }
    std::string mad(uint32_t ins) {
        unsigned op = ins >> 26; bool inv = op < 0x38;
        uint32_t desc = swz[ins & 0x1F];
        unsigned src3id = inv ? ((ins >> 5) & 0x7F) : ((ins >> 5) & 0x1F);
        unsigned src2id = inv ? ((ins >> 12) & 0x1F) : ((ins >> 10) & 0x7F);
        unsigned src1id = (ins >> 17) & 0x1F, idx = (ins >> 22) & 3, dest = (ins >> 24) & 0x1F;
        std::string a = operand(src1id, 0, (desc >> 5) & 255, (desc >> 4) & 1);
        std::string b = operand(src2id, inv ? 0 : idx, (desc >> 14) & 255, (desc >> 13) & 1);
        std::string c = operand(src3id, inv ? idx : 0, (desc >> 23) & 255, (desc >> 22) & 1);
        return "{ vec4 _r = mz4(" + a + ", " + b + ") + " + c + "; " + wr(dest, desc & 15, "_r") + "}\n";
    }
    std::string basic(uint32_t ins) {
        unsigned op = ins >> 26; bool inv = op >= 0x18 && op <= 0x1B;
        uint32_t desc = swz[ins & 0x7F];
        unsigned s1 = inv ? ((ins >> 14) & 0x1F) : ((ins >> 12) & 0x7F), s2 = inv ? ((ins >> 7) & 0x7F) : ((ins >> 7) & 0x1F);
        unsigned idx = (ins >> 19) & 3, dest = (ins >> 21) & 0x1F, mask = desc & 15;
        std::string head = "{ vec4 _a = " + operand(s1, inv ? 0 : idx, (desc >> 5) & 255, (desc >> 4) & 1) + "; vec4 _b = " +
                           operand(s2, inv ? idx : 0, (desc >> 14) & 255, (desc >> 13) & 1) + "; ";
        std::string r;
        switch (op) {
        case 0x00: r = "_a + _b"; break;
        case 0x01: r = "vec4(dp3m(_a, _b))"; break;
        case 0x02: r = g_exact_mul ? "vec4(dp3m(_a, _b) + mz(_a.w, _b.w))" : "vec4(dot(_a, _b))"; break;
        case 0x03: case 0x18: r = "vec4(dp3m(_a, _b) + _b.w)"; break;
        case 0x04: case 0x19: r = "vec4(1.0, mz(_a.y, _b.y), _a.z, _b.w)"; break;
        case 0x05: r = "vec4(exp2(_a.x))"; break;
        case 0x06: r = "vec4(log2(_a.x))"; break;
        case 0x08: r = "mz4(_a, _b)"; break;
        case 0x09: case 0x1A: r = "vec4(greaterThanEqual(_a, _b))"; break;
        case 0x0A: case 0x1B: r = "vec4(lessThan(_a, _b))"; break;
        case 0x0B: r = "floor(_a)"; break;
        case 0x0C: r = "mix(_b, _a, greaterThan(_a, _b))"; break;
        case 0x0D: r = "mix(_b, _a, lessThan(_a, _b))"; break;
        case 0x0E: r = "vec4(1.0 / _a.x)"; break;
        case 0x0F: r = "vec4(1.0 / sqrt(_a.x))"; break;
        case 0x12: {
            std::string t = head;
            if (mask & 8) t += "a0 = int(clamp(_a.x, -128.0, 127.0)); ";
            if (mask & 4) t += "a1 = int(clamp(_a.y, -128.0, 127.0)); ";
            return t + "}\n";
        }
        case 0x13: r = "_a"; break;
        case 0x2E: case 0x2F: {
            static const char* ops[6] = {"==", "!=", "<", "<=", ">", ">="};
            unsigned ox = (ins >> 24) & 7, oy = (ins >> 21) & 7;
            return head + "cx = (_a.x " + ops[std::min(ox, 5u)] + " _b.x); cy = (_a.y " + ops[std::min(oy, 5u)] + " _b.y); }\n";
        }
        default: r = "vec4(0.0)"; break;
        }
        return head + "vec4 _r = " + r + "; " + wr(dest, mask, "_r") + "}\n";
    }
    std::string call(uint32_t dest, uint32_t n) {
        std::string name = "f" + num(dest) + "_" + num(n); uint32_t key = (dest << 8) | n;
        if (done.count(key)) return name;
        if (active.count(key) || dest >= 512) { { fail = true; why = __LINE__; } return name; }
        active.insert(key); bool sf = in_fn; int sl = loop_depth; in_fn = true; loop_depth = 0;
        std::string body; range(dest, n, body);
        in_fn = sf; loop_depth = sl; active.erase(key); done.insert(key);
        defs += "void " + name + "() {\n" + body + "}\n";
        return name;
    }
    void range(uint32_t pc, uint32_t count, std::string& o) {
        uint32_t end = pc + count;
        while (pc < end && pc < 512 && !fail) {
            uint32_t ins = code[pc]; unsigned op = ins >> 26;
            if (op >= 0x30) { o += mad(ins); pc++; continue; }
            uint32_t dest_off = (ins >> 10) & 0xFFF, n = ins & 0xFF;
            switch (op) {
            case 0x21: pc++; break;
            case 0x22: if (in_fn) { fail = true; why = __LINE__; } o += "return;\n"; return;
            case 0x23: if (loop_depth <= 0) { { fail = true; why = __LINE__; } return; } o += "if (" + cond(ins) + ") break;\n"; pc++; break;
            case 0x24: o += call(dest_off, n) + "();\n"; pc++; break;
            case 0x25: o += "if (" + cond(ins) + ") " + call(dest_off, n) + "();\n"; pc++; break;
            case 0x26: o += "if (" + ubit(ins) + ") " + call(dest_off, n) + "();\n"; pc++; break;
            case 0x27: case 0x28: {
                if (dest_off <= pc) { { fail = true; why = __LINE__; } return; }
                o += "if (" + (op == 0x27 ? ubit(ins) : cond(ins)) + ") {\n"; range(pc + 1, dest_off - (pc + 1), o);
                o += "} else {\n"; if (n) range(dest_off, n, o); o += "}\n";
                pc = dest_off + n; break;
            }
            case 0x29: {
                if (dest_off <= pc) { { fail = true; why = __LINE__; } return; }
                std::string k = num((ins >> 22) & 3), id = num(uid++);
                o += "{ int sv" + id + " = aL; aL = (iu[" + k + "] >> 8) & 255; int it" + id + " = (iu[" + k + "] & 255) + 1; int inc" + id + " = (iu[" + k + "] >> 16) & 255;\n";
                o += "for (int li" + id + " = 0; li" + id + " < it" + id + "; ++li" + id + ") {\n";
                ++loop_depth; range(pc + 1, dest_off - pc, o); --loop_depth;
                o += "aL += inc" + id + ";\n}\naL = sv" + id + "; }\n";
                pc = dest_off + 1; break;
            }
            case 0x2A: case 0x2B: { fail = true; why = __LINE__; } return;                                  // geometry shader instructions
            case 0x2C: case 0x2D: {
                // A jump past the end of the current range just ends that range (function, branch or loop pass).
                if (dest_off <= pc) { fail = true; why = __LINE__; return; }
                std::string j = op == 0x2C ? cond(ins) : "(((bu >> " + num((ins >> 22) & 15) + ") & 1) == " + ((n & 1) ? "0" : "1") + ")";
                uint32_t tgt = std::min(dest_off, end);
                o += "if (!" + j + ") {\n"; range(pc + 1, tgt - (pc + 1), o); o += "}\n";
                if (dest_off >= end) return;
                pc = dest_off; break;
            }
            default: o += basic(ins); pc++; break;
            }
        }
    }
};
struct GpuVs { GpuVs* alias = nullptr; GLuint prog = 0; bool ok = false, failed = false, pending = false; unsigned long long hash = 0; long long t_start = 0; bool saved = false; unsigned long long src_hash = 0; size_t src_size = 0; unsigned long long n_draws = 0, n_verts = 0; GLint u_fu = -1, u_bu = -1, u_iu = -1, u_dep = -1; };
static bool g_par_compile = false;           // GL_KHR_parallel_shader_compile: the driver compiles in the background
static std::unordered_map<uint64_t, GpuVs> g_gpu_vs;          // by cheap key (program words + wiring)
static std::unordered_map<uint64_t, GpuVs*> g_gpu_by_source;    // by hash of the generated GLSL: identical programs are compiled once
static GLuint g_gpu_vao = 0, g_gpu_vbo = 0, g_gpu_ebo = 0;
static const bool g_cpu_vs_only = getenv("DENPA_CPU_VS") != nullptr;

static GpuVs* gpu_vs_get(const PicaHost& host, uint32_t entry, unsigned nattr, const unsigned perm[16], unsigned total_out, const int sem[16][4]) {
    const uint32_t* R = host.regs;
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint32_t v) { h ^= v; h *= 1099511628211ull; h ^= h >> 29; };
    for (int i = 0; i < 512; ++i) mix(host.code[i]);
    for (int i = 0; i < 128; ++i) mix(host.swizzle[i]);
    mix(entry); mix(nattr); mix(total_out); for (int i = 0; i < 16; ++i) mix(perm[i]);
    for (unsigned o = 0; o < 7; ++o) mix(R[0x50 + o]);
    auto it = g_gpu_vs.find(h);
    if (it != g_gpu_vs.end()) {
        GpuVs& e = it->second.alias ? *it->second.alias : it->second;
        if (e.ok) return &e;
        if (e.failed || !e.pending) return nullptr;
        GLint done = 1; if (g_par_compile) glGetProgramiv(e.prog, 0x91B1 /*GL_COMPLETION_STATUS_KHR*/, &done);
        if (!done) return nullptr;
                                          // still compiling: this draw uses the CPU shader
        GLint ok = 0; glGetProgramiv(e.prog, GL_LINK_STATUS, &ok); e.pending = false;
        if (!ok) { char b[4096]; glGetProgramInfoLog(e.prog, sizeof b, nullptr, b); printf("vertex shader %016llx: link error, staying on the CPU: %s\n", e.hash, b); fflush(stdout); e.failed = true; return nullptr; }
        e.u_fu = glGetUniformLocation(e.prog, "fu"); e.u_bu = glGetUniformLocation(e.prog, "bu"); e.u_iu = glGetUniformLocation(e.prog, "iu"); e.u_dep = glGetUniformLocation(e.prog, "dep");
        e.ok = true;
        if (!e.saved && p_glGetProgramBinary && !getenv("DENPA_NO_SHADER_CACHE")) {
            e.saved = true; GLint len = 0; glGetProgramiv(e.prog, 0x8741 /*GL_PROGRAM_BINARY_LENGTH*/, &len);
            if (len > 0) {
                std::vector<char> data(len); GLsizei got = 0; GLenum fmt_id = 0; p_glGetProgramBinary(e.prog, len, &got, &fmt_id, data.data());
                if (got > 0) {
                    CreateDirectoryA("shader_cache", nullptr); char path[MAX_PATH]; snprintf(path, sizeof path, "shader_cache\\%016llx_%016llx.bin", e.src_hash, (unsigned long long)g_cache_salt);
                    if (FILE* f = fopen(path, "wb")) { uint32_t fid = (uint32_t)fmt_id; fwrite(&fid, 4, 1, f); fwrite(data.data(), 1, got, f); fclose(f); }
                }
            }
        }
        return &e;
    }
    GpuVs& entry_gv = g_gpu_vs[h]; entry_gv.hash = h; entry_gv.failed = true; GpuVs* gvp = &entry_gv;
    VsGen g; g.code = host.code; g.swz = host.swizzle; std::string body; g.range(entry, 512, body);
    if (g.fail) { printf("vertex shader %016llx stays on the CPU (not translatable, translator line %d, entry %u)\n", (unsigned long long)h, g.why, entry); fflush(stdout); return nullptr; }
    std::string src = "#version 330 core\n";
    src += "layout(location=0) in vec4 a_attr[16];\n";            // slot k = shader input register k (the CPU places each attribute in its register's slot)

    src += "uniform vec4 fu[96]; uniform int bu; uniform int iu[4]; uniform vec4 dep;\n";
    src += "out vec4 v_color; out vec4 v_tc01; out vec4 v_tc2w;\n";
    src += "vec4 vin[16]; vec4 rt[16]; vec4 vo[16]; int a0, a1, aL; bool cx, cy;\n";
    src += g_exact_mul ? "float mz(float a, float b) { return (a == 0.0 || b == 0.0) ? 0.0 : a * b; }\n" : "float mz(float a, float b) { return a * b; }\n";
    src += g_exact_mul ? "vec4 mz4(vec4 a, vec4 b) { return vec4(mz(a.x, b.x), mz(a.y, b.y), mz(a.z, b.z), mz(a.w, b.w)); }\n" : "vec4 mz4(vec4 a, vec4 b) { return a * b; }\n";
    src += g_exact_mul ? "float dp3m(vec4 a, vec4 b) { return mz(a.x, b.x) + mz(a.y, b.y) + mz(a.z, b.z); }\n" : "float dp3m(vec4 a, vec4 b) { return dot(a.xyz, b.xyz); }\n";
    src += "vec4 fuo(int base, int off) { int r = (base + off) & 127; return r >= 96 ? vec4(0.0, 0.0, 0.0, 1.0) : fu[r]; }\n";
    src += g.defs;
    src += "void vs_main() {\n" + body + "}\n";
    src += "void main() {\n for (int i = 0; i < 16; ++i) { vin[i] = vec4(0.0); rt[i] = vec4(0.0); vo[i] = vec4(0.0); }\n a0 = 0; a1 = 0; aL = 0; cx = false; cy = false;\n";
    src += " for (int i = 0; i < 16; ++i) vin[i] = a_attr[i];\n";
    src += " vs_main();\n vec4 pos = vec4(0.0, 0.0, 0.0, 1.0); vec4 col = vec4(1.0); vec2 tc0 = vec2(0.0), tc1 = vec2(0.0), tc2 = vec2(0.0); float tcw = 1.0;\n";
    for (unsigned r = 0; r < total_out && r < 7; ++r) for (int c = 0; c < 4; ++c) {
        int sm = sem[r][c]; std::string v = "vo[" + std::to_string(r) + "]." + "xyzw"[c];
        if (sm <= 3) src += std::string(" pos.") + "xyzw"[sm] + " = " + v + ";\n";
        else if (sm >= 8 && sm <= 11) src += std::string(" col.") + "xyzw"[sm - 8] + " = " + v + ";\n";
        else if (sm == 12) src += " tc0.x = " + v + ";\n"; else if (sm == 13) src += " tc0.y = " + v + ";\n";
        else if (sm == 14) src += " tc1.x = " + v + ";\n"; else if (sm == 15) src += " tc1.y = " + v + ";\n";
        else if (sm == 16) src += " tcw = " + v + ";\n";
        else if (sm == 22) src += " tc2.x = " + v + ";\n"; else if (sm == 23) src += " tc2.y = " + v + ";\n";
    }
    src += " float w = pos.w; float ndcz = w != 0.0 ? pos.z / w : 0.0; float d01 = clamp(ndcz * dep.x + dep.y, 0.0, 1.0);\n";
    src += " gl_Position = vec4(pos.x, pos.y, (d01 * 2.0 - 1.0) * w, w);\n v_color = clamp(col, 0.0, 1.0); v_tc01 = vec4(tc0, tc1); v_tc2w = vec4(tc2, tcw, 0.0);\n}\n";
    uint64_t sh = 1469598103934665603ull; for (unsigned char ch : src) { sh ^= ch; sh *= 1099511628211ull; }
    { auto f = g_gpu_by_source.find(sh); if (f != g_gpu_by_source.end()) { entry_gv.alias = f->second; return gpu_vs_get(host, entry, nattr, perm, total_out, sem); } }
    g_gpu_by_source[sh] = gvp; GpuVs& gv = *gvp;
    static const bool use_cache = !getenv("DENPA_NO_SHADER_CACHE") && p_glGetProgramBinary && p_glProgramBinary && p_glProgramParameteri;
    char cache_path[MAX_PATH]; snprintf(cache_path, sizeof cache_path, "shader_cache\\%016llx_%016llx.bin", (unsigned long long)sh, (unsigned long long)g_cache_salt);
    if (use_cache) {
        if (FILE* f = fopen(cache_path, "rb")) {
            uint32_t fmt_id = 0; std::vector<char> data; fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
            if (n > 8 && fread(&fmt_id, 4, 1, f) == 1) { data.resize(n - 4); fread(data.data(), 1, n - 4, f); }
            fclose(f);
            if (!data.empty()) {
                GLuint pr = glCreateProgram(); p_glProgramBinary(pr, fmt_id, data.data(), (GLsizei)data.size());
                GLint ok = 0; glGetProgramiv(pr, GL_LINK_STATUS, &ok);
                if (ok) {
                    gv.prog = pr; gv.hash = h; gv.src_size = src.size(); gv.failed = false; gv.pending = false; gv.saved = true;
                    gv.u_fu = glGetUniformLocation(pr, "fu"); gv.u_bu = glGetUniformLocation(pr, "bu"); gv.u_iu = glGetUniformLocation(pr, "iu"); gv.u_dep = glGetUniformLocation(pr, "dep");
                    gv.ok = true; printf("vertex shader %016llx loaded from the shader cache\n", (unsigned long long)h); fflush(stdout);
                    return &gv;
                }
            }
        }
    }
    LARGE_INTEGER qa, qb, qf; QueryPerformanceCounter(&qa); QueryPerformanceFrequency(&qf);
    GLuint vsh = glCreateShader(GL_VERTEX_SHADER); const char* sp = src.c_str(); glShaderSource(vsh, 1, &sp, nullptr); glCompileShader(vsh);
    gv.src_hash = sh;
    gv.prog = glCreateProgram(); if (use_cache) p_glProgramParameteri(gv.prog, 0x8257 /*GL_PROGRAM_BINARY_RETRIEVABLE_HINT*/, 1); glAttachShader(gv.prog, vsh); glAttachShader(gv.prog, g_fs_shader); glLinkProgram(gv.prog);
    { LARGE_INTEGER qn; QueryPerformanceCounter(&qn); gv.t_start = qn.QuadPart; }
    gv.src_size = src.size(); gv.failed = false; gv.pending = true;                         // compile errors show up as a link error at the next check
    if (!g_par_compile) { GpuVs* r = gpu_vs_get(host, entry, nattr, perm, total_out, sem); return r; }
    if (getenv("DENPA_VS_DUMP")) { printf("---- GLSL for vertex shader %016llx ----\n%s\n", (unsigned long long)h, src.c_str()); }
    QueryPerformanceCounter(&qb);
    printf("vertex shader %016llx translated for the GPU (%zu bytes of GLSL, built in %.1f ms)\n", (unsigned long long)h, src.size(), (double)(qb.QuadPart - qa.QuadPart) * 1000.0 / qf.QuadPart); fflush(stdout);
    return &gv;
}

// ------------------------------------------------------------------ GL state
static int g_scale = 1;          // internal resolution multiplier (1 = original)
static int g_filter = 0;         // texture filtering of 3D draws: 0 as the game asks, 1 bilinear, 2 trilinear + anisotropic
static float g_aniso_max = 0.0f;
struct Target { uint32_t va, w, h; GLuint fbo = 0, color = 0, depth = 0, rfbo = 0, rcolor = 0; uint32_t depth_va = 0; bool dirty = false; unsigned stamp = 0; };
static unsigned g_stamp = 0;       // bumped whenever a target is drawn to or cleared; newest overlapping target wins on write-back
static std::vector<Target*> targets;
static GLuint prog = 0, vao = 0, vbo = 0;
static GLint u_loc[64];
static std::map<uint64_t, GLuint> tex_cache;

static const char* VS_SRC = R"(#version 330 core
layout(location=0) in vec4 a_pos; layout(location=1) in vec4 a_color; layout(location=2) in vec4 a_tc01; layout(location=3) in vec4 a_tc2w;
out vec4 v_color; out vec4 v_tc01; out vec4 v_tc2w;
void main(){ gl_Position=a_pos; v_color=a_color; v_tc01=a_tc01; v_tc2w=a_tc2w; }
)";

static const char* FS_SRC = R"(#version 330 core
in vec4 v_color; in vec4 v_tc01; in vec4 v_tc2w;
out vec4 frag;
uniform sampler2D tex0; uniform sampler2D tex1; uniform sampler2D tex2;
uniform int tex_en[3]; uniform int tex2_uses_tc1;
uniform int csrc[18]; uniform int cmod[18]; uniform int asrc[18]; uniform int amod[18];
uniform int cop[6]; uniform int aop[6]; uniform int cscale[6]; uniform int ascale[6];
uniform vec4 tconst[6]; uniform vec4 tbuf; uniform int upd_c[6]; uniform int upd_a[6];
uniform int atest_en; uniform int atest_fn; uniform float atest_ref; uniform int dbg_mode;
uniform int light_en;
vec4 pick(int s, int st, vec4 prim, vec4 t0, vec4 t1, vec4 t2, vec4 buf, vec4 prev){
  // 1/2 = fragment lighting primary (diffuse+ambient) / secondary (specular). Lighting is not computed yet:
  // approximate a fully lit surface with no highlight; with lighting off the hardware gives 0.
  if (s==0) return prim; if (s==1) return light_en!=0 ? vec4(1.0) : vec4(0.0); if (s==2) return vec4(0.0);
  if (s==3) return t0; if (s==4) return t1; if (s==5) return t2; if (s==6) return vec4(0.0);
  if (s==13) return buf; if (s==14) return tconst[st]; return prev;
}
vec3 cmodf(int m, vec4 c){
  if (m==0) return c.rgb; if (m==1) return 1.0-c.rgb; if (m==2) return vec3(c.a); if (m==3) return vec3(1.0-c.a);
  if (m==4) return vec3(c.r); if (m==5) return vec3(1.0-c.r); if (m==8) return vec3(c.g); if (m==9) return vec3(1.0-c.g);
  if (m==12) return vec3(c.b); if (m==13) return vec3(1.0-c.b); return c.rgb;
}
float amodf(int m, vec4 c){
  if (m==0) return c.a; if (m==1) return 1.0-c.a; if (m==2) return c.r; if (m==3) return 1.0-c.r;
  if (m==4) return c.g; if (m==5) return 1.0-c.g; if (m==6) return c.b; return 1.0-c.b;
}
vec3 comb3(int op, vec3 a, vec3 b, vec3 c){
  if (op==0) return a; if (op==1) return a*b; if (op==2) return min(a+b,1.0); if (op==3) return clamp(a+b-0.5,0.0,1.0);
  if (op==4) return a*c+b*(1.0-c); if (op==5) return max(a-b,0.0);
  if (op==6||op==7) return vec3(clamp(4.0*dot(a-0.5,b-0.5),0.0,1.0));
  if (op==8) return clamp(a*b+c,0.0,1.0); return clamp((a+b)*c,0.0,1.0);
}
float comb1(int op, float a, float b, float c){
  if (op==0) return a; if (op==1) return a*b; if (op==2) return min(a+b,1.0); if (op==3) return clamp(a+b-0.5,0.0,1.0);
  if (op==4) return a*c+b*(1.0-c); if (op==5) return max(a-b,0.0); if (op==8) return clamp(a*b+c,0.0,1.0);
  if (op==9) return clamp((a+b)*c,0.0,1.0); return a;
}
void main(){
  vec4 t0 = tex_en[0]!=0 ? texture(tex0, v_tc01.xy) : vec4(1.0);
  vec4 t1 = tex_en[1]!=0 ? texture(tex1, v_tc01.zw) : vec4(1.0);
  vec4 t2 = tex_en[2]!=0 ? texture(tex2, tex2_uses_tc1!=0 ? v_tc01.zw : v_tc2w.xy) : vec4(1.0);
  // The combiner buffer lags one stage: stage i reads what stage i-2 (or the initial value) wrote.
  vec4 buf = tbuf, next_buf = tbuf; vec4 prev = vec4(0.0);
  for (int i=0;i<6;i++){
    vec3 c0=cmodf(cmod[i*3+0], pick(csrc[i*3+0],i,v_color,t0,t1,t2,buf,prev));
    vec3 c1=cmodf(cmod[i*3+1], pick(csrc[i*3+1],i,v_color,t0,t1,t2,buf,prev));
    vec3 c2=cmodf(cmod[i*3+2], pick(csrc[i*3+2],i,v_color,t0,t1,t2,buf,prev));
    float a0=amodf(amod[i*3+0], pick(asrc[i*3+0],i,v_color,t0,t1,t2,buf,prev));
    float a1=amodf(amod[i*3+1], pick(asrc[i*3+1],i,v_color,t0,t1,t2,buf,prev));
    float a2=amodf(amod[i*3+2], pick(asrc[i*3+2],i,v_color,t0,t1,t2,buf,prev));
    vec3 rc = comb3(cop[i], c0, c1, c2);
    float ra = (cop[i]==7) ? rc.r : comb1(aop[i], a0, a1, a2);
    float cs = float(1<<cscale[i]), as = float(1<<ascale[i]);
    vec4 res = vec4(clamp(rc*cs,0.0,1.0), clamp(ra*as,0.0,1.0));
    buf = next_buf;
    if (i<4){ if (upd_c[i]!=0) next_buf.rgb = res.rgb; if (upd_a[i]!=0) next_buf.a = res.a; }
    prev = res;
  }
  if (atest_en!=0){
    float a = prev.a; bool ok = true; int f = atest_fn; float r = atest_ref;
    if (f==0) ok=false; else if (f==1) ok=true; else if (f==2) ok=abs(a-r)<0.002; else if (f==3) ok=abs(a-r)>=0.002;
    else if (f==4) ok=a<r; else if (f==5) ok=a<=r+0.002; else if (f==6) ok=a>r; else ok=a>=r-0.002;
    if (!ok) discard;
  }
  frag = prev;
  if (dbg_mode==1) frag = vec4(1.0,0.0,0.0,1.0);
  if (dbg_mode==2) frag = vec4(t0.rgb,1.0);
  if (dbg_mode==3) frag = vec4(v_color.rgb,1.0);
}
)";


static bool compile(GLuint& p) {
    auto mk = [&](GLenum t, const char* s) {
        GLuint sh = glCreateShader(t); glShaderSource(sh, 1, &s, nullptr); glCompileShader(sh);
        GLint ok = 0; glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) { char b[2048]; glGetShaderInfoLog(sh, sizeof b, nullptr, b); printf("GLSL error: %s\n", b); return (GLuint)0; }
        return sh;
    };
    GLuint v = mk(GL_VERTEX_SHADER, VS_SRC), f = mk(GL_FRAGMENT_SHADER, FS_SRC);
    if (!v || !f) return false;
    g_fs_shader = f;
    p = glCreateProgram(); glAttachShader(p, v); glAttachShader(p, f); glLinkProgram(p);
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { char b[2048]; glGetProgramInfoLog(p, sizeof b, nullptr, b); printf("GLSL link error: %s\n", b); return false; }
    return true;
}

bool pica_gl_ready() { return g_ready; }
static bool g_trace = false;
static int g_draw_in_frame = 0;               // draws since tracing began (for DENPA_VS_TRACE_DRAW)
void pica_gl_trace(bool on) { if (on && !g_trace) g_draw_in_frame = 0; g_trace = on; }

static bool g_on_window = false;   // the GL context lives on the game window itself (no context switching when presenting)
bool pica_gl_init(HWND window) {
    if (window) { g_hwnd = window; g_on_window = true; }
    else {
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"DenpaGLHost";
    RegisterClassW(&wc);
    g_hwnd = CreateWindowW(wc.lpszClassName, L"gl", WS_OVERLAPPED, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);   // never shown
    }
    g_dc = GetDC(g_hwnd);
    PIXELFORMATDESCRIPTOR pfd{}; pfd.nSize = sizeof pfd; pfd.nVersion = 1; pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA; pfd.cColorBits = 32; pfd.cDepthBits = 24;
    int pf = ChoosePixelFormat(g_dc, &pfd); SetPixelFormat(g_dc, pf, &pfd);
    HGLRC tmp = wglCreateContext(g_dc); wglMakeCurrent(g_dc, tmp);
    typedef HGLRC(WINAPI* CreateCtx)(HDC, HGLRC, const int*);
    CreateCtx cc = (CreateCtx)wglGetProcAddress("wglCreateContextAttribsARB");
    if (cc) {
        const int attrs[] = {0x2091, 3, 0x2092, 3, 0x9126, 1, 0};     // 3.3 core
        g_rc = cc(g_dc, nullptr, attrs);
        if (g_rc) { wglMakeCurrent(nullptr, nullptr); wglDeleteContext(tmp); wglMakeCurrent(g_dc, g_rc); }
    }
    if (!g_rc) { printf("OpenGL 3.3 core context unavailable\n"); return false; }
    if (g_on_window) { typedef BOOL(WINAPI* SwapIv)(int); SwapIv si = (SwapIv)wglGetProcAddress("wglSwapIntervalEXT"); if (si) si(0); }
#define X(T, N) N = (T)wglGetProcAddress(#N); if (!N) { printf("missing GL function %s\n", #N); return false; }
    GLAPI_LIST(X)
#undef X
    if (!getenv("DENPA_NO_PARALLEL_COMPILE")) {
        typedef const GLubyte*(APIENTRY* GetStringi)(GLenum, GLuint); typedef void(APIENTRY* MaxThreads)(GLuint);
        GetStringi gsi = (GetStringi)wglGetProcAddress("glGetStringi"); MaxThreads mt = (MaxThreads)wglGetProcAddress("glMaxShaderCompilerThreadsKHR");
        GLint n = 0; glGetIntegerv(0x821D /*GL_NUM_EXTENSIONS*/, &n);
        if (gsi && mt) for (GLint i = 0; i < n; ++i) { const char* e = (const char*)gsi(0x1F03 /*GL_EXTENSIONS*/, i); if (e && !strcmp(e, "GL_KHR_parallel_shader_compile")) { g_par_compile = true; break; } }
        if (g_par_compile) mt(0xFFFFFFFFu);
        for (GLint i = 0; i < n && gsi; ++i) { const char* e = (const char*)gsi(0x1F03, i); if (e && !strcmp(e, "GL_EXT_texture_filter_anisotropic")) { glGetFloatv(0x84FF, &g_aniso_max); } }
        printf("GL_KHR_parallel_shader_compile: %s\n", g_par_compile ? "yes (shaders compile in the background)" : "no");
    }
    if (!compile(prog)) return false;
    cur_prog = prog;
    p_glGetProgramBinary = (PFNGLGETPROGRAMBINARYPROC)wglGetProcAddress("glGetProgramBinary"); p_glProgramBinary = (PFNGLPROGRAMBINARYPROC)wglGetProcAddress("glProgramBinary");
    p_glProgramParameteri = (PFNGLPROGRAMPARAMETERIPROC)wglGetProcAddress("glProgramParameteri");
    p_glBlitFramebuffer = (PFNGLBLITFRAMEBUFFERPROC)wglGetProcAddress("glBlitFramebuffer"); p_glGenerateMipmap = (PFNGLGENERATEMIPMAPPROC)wglGetProcAddress("glGenerateMipmap");
    if (!p_glBlitFramebuffer || !p_glGenerateMipmap) { printf("missing GL 3.0 framebuffer functions\n"); return false; }
    {   uint64_t hh = 1469598103934665603ull; auto add = [&](const char* t) { for (; t && *t; ++t) { hh ^= (unsigned char)*t; hh *= 1099511628211ull; } hh ^= 0xFF; };
        add(FS_SRC); add((const char*)glGetString(GL_RENDERER)); add((const char*)glGetString(GL_VERSION)); add(VS_SRC); g_cache_salt = hh; }
    glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo);
    const int stride = 16 * 4;
    for (int i = 0; i < 4; ++i) { glEnableVertexAttribArray(i); glVertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, stride, (void*)(uintptr_t)(i * 16)); }
    printf("OpenGL renderer: %s\n", (const char*)glGetString(GL_RENDERER)); fflush(stdout);
    g_ready = true; return true;
}

// ------------------------------------------------------------------ higher-resolution presentation
// Every display transfer also copies the (high-resolution) render target it reads into a texture kept under the LCD buffer's address.
// The window then shows that copy instead of the native-size pixels in guest memory.
struct Capture { uint32_t key = 0, w = 0, h = 0; GLuint tex = 0, fbo = 0; uint64_t stamp = 0; };
static std::vector<Capture> g_caps; static uint64_t g_cap_stamp = 0;
void pica_gl_forget_captures() { for (Capture& c : g_caps) { if (c.fbo) glDeleteFramebuffers(1, &c.fbo); if (c.tex) glDeleteTextures(1, &c.tex); } g_caps.clear(); }
void pica_gl_invalidate_capture(uint32_t key) { for (size_t i = 0; i < g_caps.size(); ++i) if (g_caps[i].key == key) { glDeleteFramebuffers(1, &g_caps[i].fbo); glDeleteTextures(1, &g_caps[i].tex); g_caps.erase(g_caps.begin() + i); return; } }
void pica_gl_set_filter(int f) { g_filter = std::max(0, std::min(2, f)); }
void pica_gl_set_scale(int s) { s = std::max(1, std::min(5, s)); if (s == g_scale) return; g_scale = s; if (g_ready) pica_gl_reset(); }
int pica_gl_scale() { return g_scale; }
// The LCD stores the screen sideways, so the capture is rotated into screen orientation on the GPU (sw*S wide, 240*S tall).
static GLuint g_rot_prog = 0, g_rot_vao = 0;
static void rot_init() {
    if (g_rot_prog) return;
    static const char* vs = "#version 330 core\nout vec2 uv; void main(){ vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2); uv = p; gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
    static const char* fs = "#version 330 core\nin vec2 uv; out vec4 frag; uniform sampler2D src; uniform int mirror; void main(){ frag = vec4(texture(src, vec2(uv.y, mirror != 0 ? 1.0 - uv.x : uv.x)).rgb, 1.0); }\n";
    auto mk = [](GLenum t, const char* src) { GLuint sh = glCreateShader(t); glShaderSource(sh, 1, &src, nullptr); glCompileShader(sh); return sh; };
    GLuint v = mk(GL_VERTEX_SHADER, vs), f = mk(GL_FRAGMENT_SHADER, fs);
    g_rot_prog = glCreateProgram(); glAttachShader(g_rot_prog, v); glAttachShader(g_rot_prog, f); glLinkProgram(g_rot_prog);
    glGenVertexArrays(1, &g_rot_vao);
}
// src_va/w/h identify the render target a display transfer reads; dst_key is the LCD buffer address it writes.
void pica_gl_capture(uint32_t src_va, uint32_t w, uint32_t h, uint32_t dst_key, bool flip) {
    if (!g_ready || g_scale < 2) return;
    Target* best = nullptr; for (Target* t : targets) if (t->va == src_va && t->w == w && t->h == h && (!best || t->stamp > best->stamp)) best = t;
    if (!best || w != 240) { pica_gl_invalidate_capture(dst_key); return; }
    Capture* c = nullptr; for (Capture& k : g_caps) if (k.key == dst_key) c = &k;
    if (c && (c->w != w || c->h != h)) { pica_gl_invalidate_capture(dst_key); c = nullptr; }
    if (!c) {
        if (g_caps.size() >= 8) { size_t old = 0; for (size_t i = 1; i < g_caps.size(); ++i) if (g_caps[i].stamp < g_caps[old].stamp) old = i; pica_gl_invalidate_capture(g_caps[old].key); }
        Capture n; n.key = dst_key; n.w = w; n.h = h;
        glGenTextures(1, &n.tex); glBindTexture(GL_TEXTURE_2D, n.tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, h * g_scale, w * g_scale, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);      // screen orientation: h (= screen width) x w (= 240)
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glGenFramebuffers(1, &n.fbo); glBindFramebuffer(GL_FRAMEBUFFER, n.fbo); glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, n.tex, 0);
        g_caps.push_back(n); c = &g_caps.back();
    }
    c->stamp = ++g_cap_stamp; rot_init();
    glBindFramebuffer(GL_FRAMEBUFFER, c->fbo); glViewport(0, 0, h * g_scale, w * g_scale);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glColorMask(1, 1, 1, 1);
    glUseProgram(g_rot_prog); cur_prog = g_rot_prog;
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, best->color);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glUniform1i(glGetUniformLocation(g_rot_prog, "src"), 0); glUniform1i(glGetUniformLocation(g_rot_prog, "mirror"), flip ? 0 : 1);
    glBindVertexArray(g_rot_vao); glDrawArrays(GL_TRIANGLES, 0, 3);
}
// Draws both screens straight from the GPU into the window (no read-back). Returns false when a capture is missing
// (the caller then composes the picture on the CPU). The same GL context is made current on the window and handed back.
static GLuint g_blit_prog = 0;
bool pica_gl_present(HWND win, uint32_t key_top, uint32_t key_bot) {
    if (!g_ready || g_scale < 2 || !win) return false;
    Capture *top = nullptr, *bot = nullptr;
    for (Capture& k : g_caps) { if (k.key == key_top && k.h == 400) top = &k; if (k.key == key_bot && k.h == 320) bot = &k; }
    if (!top || !bot) return false;
    if (!g_on_window || win != g_hwnd) return false;
    if (!g_blit_prog) {
        static const char* vs = "#version 330 core\nout vec2 uv; void main(){ vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2); uv = p; gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
        static const char* fs = "#version 330 core\nin vec2 uv; out vec4 frag; uniform sampler2D src; void main(){ frag = vec4(texture(src, uv).rgb, 1.0); }\n";
        auto mk = [](GLenum t, const char* src) { GLuint sh = glCreateShader(t); glShaderSource(sh, 1, &src, nullptr); glCompileShader(sh); return sh; };
        GLuint v = mk(GL_VERTEX_SHADER, vs), f = mk(GL_FRAGMENT_SHADER, fs);
        g_blit_prog = glCreateProgram(); glAttachShader(g_blit_prog, v); glAttachShader(g_blit_prog, f); glLinkProgram(g_blit_prog);
    }
    rot_init();
    RECT r; GetClientRect(win, &r); int cw = std::max(1, (int)r.right), ch = std::max(1, (int)r.bottom);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glColorMask(1, 1, 1, 1);
    glViewport(0, 0, cw, ch); glClearColor(0x10 / 255.0f, 0x10 / 255.0f, 0x18 / 255.0f, 1); glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(g_blit_prog); cur_prog = g_blit_prog; glActiveTexture(GL_TEXTURE0);
    glUniform1i(glGetUniformLocation(g_blit_prog, "src"), 0); glBindVertexArray(g_rot_vao);
    auto put = [&](Capture* c, int x0, int y0, int w, int h) {          // window area is 400 x 480 units, y from the top
        glBindTexture(GL_TEXTURE_2D, c->tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        int vx = x0 * cw / 400, vx2 = (x0 + w) * cw / 400, vyt = y0 * ch / 480, vyb = (y0 + h) * ch / 480;
        glViewport(vx, ch - vyb, vx2 - vx, vyb - vyt); glDrawArrays(GL_TRIANGLES, 0, 3);
    };
    put(top, 0, 0, 400, 240); put(bot, 40, 240, 320, 240);
    SwapBuffers(g_dc);
    return true;
}
// Reads the capture for an LCD buffer into `dst` (0xAARRGGBB, `stride` pixels per row) in screen orientation.
bool pica_gl_read_screen(uint32_t key, uint32_t sw, uint32_t* dst, size_t stride) {
    if (!g_ready || g_scale < 2) return false;
    Capture* c = nullptr; for (Capture& k : g_caps) if (k.key == key) c = &k;
    if (!c || c->w != 240 || c->h != sw) return false;
    const uint32_t S = (uint32_t)g_scale, W = sw * S, H = 240 * S;
    static std::vector<uint32_t> px; px.resize((size_t)W * H);
    glBindFramebuffer(GL_FRAMEBUFFER, c->fbo); glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    for (uint32_t Y = 0; Y < H; ++Y) {                                         // GL rows run bottom to top
        const uint32_t* s = &px[(size_t)(H - 1 - Y) * W]; uint32_t* d = dst + (size_t)Y * stride;
        for (uint32_t X = 0; X < W; ++X) { uint32_t v = s[X]; d[X] = 0xFF000000u | ((v & 0xFF) << 16) | (v & 0xFF00) | ((v >> 16) & 0xFF); }
    }
    return true;
}

// ------------------------------------------------------------------ render targets
static Target* get_target(uint32_t va, uint32_t w, uint32_t h, uint32_t depth_va, const PicaHost& host) {
    for (Target* t : targets) if (t->va == va && t->w == w && t->h == h) { if (depth_va && !t->depth) { t->depth_va = depth_va; } return t; }
    Target* t = new Target; t->va = va; t->w = w; t->h = h; t->depth_va = depth_va;
    const uint32_t S = (uint32_t)g_scale;
    glGenTextures(1, &t->color); glBindTexture(GL_TEXTURE_2D, t->color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w * S, h * S, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenFramebuffers(1, &t->fbo); glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->color, 0);
    glGenRenderbuffers(1, &t->depth); glBindRenderbuffer(GL_RENDERBUFFER, t->depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w * S, h * S);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, t->depth);
    if (S > 1) {                                                   // native-size copy: what the guest sees in its memory
        glGenTextures(1, &t->rcolor); glBindTexture(GL_TEXTURE_2D, t->rcolor);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glGenFramebuffers(1, &t->rfbo); glBindFramebuffer(GL_FRAMEBUFFER, t->rfbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->rcolor, 0);
    }
    // start from the guest's current contents (usually a memory fill ran before)
    std::vector<uint8_t> px((size_t)w * h * 4);
    if (host.in_range(va, w * h * 4)) {
        for (uint32_t y = 0; y < h; ++y) for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* s = host.mem + va + tiled_index(x, h - 1 - y, w) * 4; uint8_t* d = &px[((size_t)y * w + x) * 4];   // memory row 0 = top of the window
            d[0] = s[3]; d[1] = s[2]; d[2] = s[1]; d[3] = s[0];
        }
        glBindTexture(GL_TEXTURE_2D, S > 1 ? t->rcolor : t->color);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        if (S > 1) { glBindFramebuffer(GL_READ_FRAMEBUFFER_, t->rfbo); glBindFramebuffer(GL_DRAW_FRAMEBUFFER_, t->fbo); p_glBlitFramebuffer(0, 0, w, h, 0, 0, w * S, h * S, GL_COLOR_BUFFER_BIT, GL_LINEAR); }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
    glClear(GL_DEPTH_BUFFER_BIT);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    printf("GL render target %08x %ux%u (x%u) created, framebuffer status %04x\n", va, w, h, S, st); fflush(stdout);
    targets.push_back(t); return t;
}

// After a save state is loaded: drop every render target; they are re-created from guest memory on next use.
void pica_gl_reset() {
    for (Target* t : targets) { glDeleteFramebuffers(1, &t->fbo); glDeleteTextures(1, &t->color); glDeleteRenderbuffers(1, &t->depth); if (t->rfbo) { glDeleteFramebuffers(1, &t->rfbo); glDeleteTextures(1, &t->rcolor); } delete t; }
    targets.clear(); pica_gl_forget_captures();
}

static void write_back(Target* t, const PicaHost& host) {
    if (!host.in_range(t->va, t->w * t->h * 4)) return;
    std::vector<uint8_t> px((size_t)t->w * t->h * 4);
    if (t->rfbo) { glBindFramebuffer(GL_READ_FRAMEBUFFER_, t->fbo); glBindFramebuffer(GL_DRAW_FRAMEBUFFER_, t->rfbo); p_glBlitFramebuffer(0, 0, t->w * g_scale, t->h * g_scale, 0, 0, t->w, t->h, GL_COLOR_BUFFER_BIT, GL_LINEAR); }
    glBindFramebuffer(GL_FRAMEBUFFER, t->rfbo ? t->rfbo : t->fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, t->w, t->h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    size_t lit = 0;
    static std::vector<uint32_t> xo; xo.resize(t->w);
    for (uint32_t x = 0; x < t->w; ++x) xo[x] = (x >> 3) * 64 + morton8(x & 7, 0);
    const uint32_t tiles_w = t->w >> 3;
    for (uint32_t y = 0; y < t->h; ++y) {
        uint32_t yy = t->h - 1 - y, rowbase = (yy >> 3) * tiles_w * 64 + morton8(0, yy & 7);
        const uint32_t* s = (const uint32_t*)&px[(size_t)y * t->w * 4]; uint32_t* d = (uint32_t*)(host.mem + t->va);
        for (uint32_t x = 0; x < t->w; ++x) { uint32_t v = s[x]; d[rowbase + xo[x]] = (v << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | (v >> 24); }   // R,G,B,A bytes -> A,B,G,R
    }
    static unsigned logged = 0;
    if (logged < 20 || (logged + 1) % 40 == 0) for (size_t i = 0; i < (size_t)t->w * t->h; ++i) { const uint8_t* s = &px[i * 4]; if (s[0] | s[1] | s[2]) ++lit; }
    if (logged++ < 20 || logged % 40 == 0) { printf("GL write-back %08x %ux%u: %zu non-black pixels\n", t->va, t->w, t->h, lit); fflush(stdout); }
    t->dirty = false;
}

void pica_gl_flush(const PicaHost& h, uint32_t va, uint32_t bytes) {
    if (!g_ready) return;
    // several targets can share one address (top and bottom screen both render at the same base);
    // only the most recently touched one holds the image being transferred
    Target* newest = nullptr;
    for (Target* t : targets) if (t->dirty && va < t->va + t->w * t->h * 4 && t->va < va + bytes && (!newest || t->stamp > newest->stamp)) newest = t;
    if (newest) {
        write_back(newest, h);
        for (Target* t : targets) if (t != newest && t->va == newest->va) t->dirty = false;      // stale copies of the same memory
    }
}

void pica_gl_memfill(uint32_t s, uint32_t e, uint32_t value) {
    if (!g_ready) return;
    for (Target* t : targets) {
        if (t->va >= s && t->va < e && (uint64_t)t->w * t->h * 4 <= (uint64_t)(e - s) + 0x1000) {     // colour clear: value is bytes A,B,G,R as stored in memory
            glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
            glDisable(GL_SCISSOR_TEST); glColorMask(1, 1, 1, 1);
            glClearColor((value >> 24 & 255) / 255.0f, (value >> 16 & 255) / 255.0f, (value >> 8 & 255) / 255.0f, (value & 255) / 255.0f);
            // memory order is A,B,G,R (byte 0 = A): little-endian word => A=bits0-7
            float a = (value & 255) / 255.0f, b = (value >> 8 & 255) / 255.0f, g = (value >> 16 & 255) / 255.0f, r = (value >> 24 & 255) / 255.0f;
            glClearColor(r, g, b, a); glClear(GL_COLOR_BUFFER_BIT); t->dirty = true; t->stamp = ++g_stamp;
        }
        if (t->depth_va && t->depth_va >= s && t->depth_va < e) {
            glBindFramebuffer(GL_FRAMEBUFFER, t->fbo); glDepthMask(GL_TRUE); glDisable(GL_SCISSOR_TEST);
            glClearDepth(1.0); glClear(GL_DEPTH_BUFFER_BIT);
        }
    }
}

// ------------------------------------------------------------------ textures
static const uint8_t ETC_MOD[8][4] = {{2, 8, 2, 8}, {5, 17, 5, 17}, {9, 29, 9, 29}, {13, 42, 13, 42}, {18, 60, 18, 60}, {24, 80, 24, 80}, {33, 106, 33, 106}, {47, 183, 47, 183}};
static void etc1_block(const uint8_t* p, uint8_t out[16][4]) {
    uint8_t d[8]; for (int i = 0; i < 8; ++i) d[i] = p[7 - i];    // PICA stores the block little-endian
    bool diff = d[3] & 2, flip = d[3] & 1; int t1 = (d[3] >> 5) & 7, t2 = (d[3] >> 2) & 7;
    int r1, g1, b1, r2, g2, b2;
    auto ex5 = [](int v) { return (v << 3) | (v >> 2); }; auto ex4 = [](int v) { return (v << 4) | v; };
    if (diff) {
        int R = d[0] >> 3, G = d[1] >> 3, B = d[2] >> 3;
        auto sx3 = [](int v) { return v & 4 ? v - 8 : v; };
        int R2 = std::max(0, std::min(31, R + sx3(d[0] & 7))), G2 = std::max(0, std::min(31, G + sx3(d[1] & 7))), B2 = std::max(0, std::min(31, B + sx3(d[2] & 7)));
        r1 = ex5(R); g1 = ex5(G); b1 = ex5(B); r2 = ex5(R2); g2 = ex5(G2); b2 = ex5(B2);
    } else {
        r1 = ex4(d[0] >> 4); r2 = ex4(d[0] & 15); g1 = ex4(d[1] >> 4); g2 = ex4(d[1] & 15); b1 = ex4(d[2] >> 4); b2 = ex4(d[2] & 15);
    }
    uint32_t msb = (d[4] << 8) | d[5], lsb = (d[6] << 8) | d[7];
    for (int x = 0; x < 4; ++x) for (int y = 0; y < 4; ++y) {
        bool second = flip ? (y >= 2) : (x >= 2);
        int k = x * 4 + y; int idx = (((msb >> k) & 1) << 1) | ((lsb >> k) & 1);
        // table order (small, big, -small, -big): idx 0 +s,1 +b,2 -s,3 -b
        static const int sign[4] = {1, 1, -1, -1};
        int m = ETC_MOD[second ? t2 : t1][(idx & 1) ? 1 : 0] * sign[idx];
        auto cl = [](int v) { return (uint8_t)std::max(0, std::min(255, v)); };
        uint8_t* o = out[y * 4 + x];
        o[0] = cl((second ? r2 : r1) + m); o[1] = cl((second ? g2 : g1) + m); o[2] = cl((second ? b2 : b1) + m); o[3] = 255;
    }
}

static bool decode_texture(const PicaHost& h, uint32_t va, uint32_t w, uint32_t hgt, unsigned fmt, std::vector<uint8_t>& out) {
    out.assign((size_t)w * hgt * 4, 255);
    auto bits = [&](unsigned bpp_x2) { return (size_t)w * hgt * bpp_x2 / 16; };
    static const unsigned BPP2[14] = {64, 48, 32, 32, 32, 32, 32, 16, 16, 16, 8, 8, 8, 16};  // bits per pixel (x? see below)
    (void)bits; (void)BPP2;
    static const unsigned BITS[14] = {32, 24, 16, 16, 16, 16, 16, 8, 8, 8, 4, 4, 4, 8};
    size_t bytes = (size_t)w * hgt * BITS[std::min(fmt, 13u)] / 8; if (fmt == 12) bytes = (size_t)w * hgt / 2;
    if (!h.in_range(va, (uint32_t)bytes)) return false;
    const uint8_t* m = h.mem + va;
    auto put = [&](uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) { uint8_t* o = &out[((size_t)y * w + x) * 4]; o[0] = r; o[1] = g; o[2] = b; o[3] = a; };
    if (fmt == 12 || fmt == 13) {
        size_t blk = fmt == 13 ? 16 : 8; uint32_t bw = w / 4;
        for (uint32_t by = 0; by < hgt / 4; ++by) for (uint32_t bx = 0; bx < bw; ++bx) {
            // 8x8 tile of 2x2 blocks in z-order
            uint32_t tile = (by >> 1) * (bw >> 1) + (bx >> 1), sub = (bx & 1) | ((by & 1) << 1);
            const uint8_t* p = m + (tile * 4 + sub) * blk;
            uint8_t px[16][4]; etc1_block(fmt == 13 ? p + 8 : p, px);
            for (int i = 0; i < 16; ++i) {
                uint8_t a = 255;
                if (fmt == 13) { uint64_t al; memcpy(&al, p, 8); a = (uint8_t)(((al >> ((i % 4) * 16 + (i / 4) * 4)) & 15) * 17); }
                put(bx * 4 + (i & 3), by * 4 + (i >> 2), px[i][0], px[i][1], px[i][2], a);
            }
        }
        return true;
    }
    for (uint32_t y = 0; y < hgt; ++y) for (uint32_t x = 0; x < w; ++x) {
        uint32_t idx = tiled_index(x, y, w);
        switch (fmt) {
        case 0: { const uint8_t* p = m + idx * 4; put(x, y, p[3], p[2], p[1], p[0]); break; }
        case 1: { const uint8_t* p = m + idx * 3; put(x, y, p[2], p[1], p[0], 255); break; }
        case 2: { uint16_t v = *(const uint16_t*)(m + idx * 2); put(x, y, ((v >> 11) & 31) * 255 / 31, ((v >> 6) & 31) * 255 / 31, ((v >> 1) & 31) * 255 / 31, (v & 1) * 255); break; }
        case 3: { uint16_t v = *(const uint16_t*)(m + idx * 2); put(x, y, ((v >> 11) & 31) * 255 / 31, ((v >> 5) & 63) * 255 / 63, (v & 31) * 255 / 31, 255); break; }
        case 4: { uint16_t v = *(const uint16_t*)(m + idx * 2); put(x, y, ((v >> 12) & 15) * 17, ((v >> 8) & 15) * 17, ((v >> 4) & 15) * 17, (v & 15) * 17); break; }
        case 5: { const uint8_t* p = m + idx * 2; put(x, y, p[1], p[1], p[1], p[0]); break; }
        case 6: { const uint8_t* p = m + idx * 2; put(x, y, p[1], p[0], 0, 255); break; }
        case 7: { uint8_t v = m[idx]; put(x, y, v, v, v, 255); break; }
        case 8: { uint8_t v = m[idx]; put(x, y, 255, 255, 255, v); break; }
        case 9: { uint8_t v = m[idx]; uint8_t l = (v >> 4) * 17, a = (v & 15) * 17; put(x, y, l, l, l, a); break; }
        case 10: { uint8_t v = (m[idx >> 1] >> ((idx & 1) * 4)) & 15; put(x, y, v * 17, v * 17, v * 17, 255); break; }
        case 11: { uint8_t v = (m[idx >> 1] >> ((idx & 1) * 4)) & 15; put(x, y, 255, 255, 255, v * 17); break; }
        default: break;
        }
    }
    return true;
}

static GLuint get_texture(const PicaHost& h, uint32_t va, uint32_t w, uint32_t hgt, unsigned fmt, bool* ok) {
    *ok = false;
    pica_gl_flush(h, va, w * hgt * 4);            // render-to-texture: make sure the guest copy is current
    std::vector<uint8_t> px;
    if (!w || !hgt || w > 1024 || hgt > 1024) return 0;
    // Fast path: hash the raw guest bytes and reuse the uploaded texture when they have not changed.
    static const unsigned RAW_BITS[14] = {32, 24, 16, 16, 16, 16, 16, 8, 8, 8, 4, 4, 4, 8};
    size_t raw_bytes = (size_t)w * hgt * RAW_BITS[std::min(fmt, 13u)] / 8;
    if (!h.in_range(va, (uint32_t)raw_bytes)) return 0;
    uint64_t raw_hash = 1469598103934665603ull ^ (((uint64_t)fmt << 40) | ((uint64_t)w << 20) | hgt);
    { const uint64_t* q = (const uint64_t*)(h.mem + va); size_t n = raw_bytes / 8;
      for (size_t i = 0; i < n; ++i) { raw_hash ^= q[i]; raw_hash *= 0x9E3779B97F4A7C15ull; raw_hash ^= raw_hash >> 29; }
      for (size_t i = n * 8; i < raw_bytes; ++i) { raw_hash ^= h.mem[va + i]; raw_hash *= 1099511628211ull; } }
    static std::map<uint64_t, GLuint> fast_cache;
    if (!g_trace) { auto f = fast_cache.find(raw_hash ^ ((uint64_t)va << 7)); if (f != fast_cache.end()) { *ok = true; return f->second; } }
    if (!decode_texture(h, va, w, hgt, fmt, px)) return 0;
    // PICA textures store the top row first (t = 1); GL wants the bottom row first
    for (uint32_t y = 0; y < hgt / 2; ++y) std::swap_ranges(px.begin() + (size_t)y * w * 4, px.begin() + (size_t)(y + 1) * w * 4, px.begin() + (size_t)(hgt - 1 - y) * w * 4);
    // hash contents so changed textures are re-uploaded
    uint64_t hash = 1469598103934665603ull; for (size_t i = 0; i < px.size(); i += 7) hash = (hash ^ px[i]) * 1099511628211ull;
    uint64_t key = ((uint64_t)va << 32) ^ hash ^ ((uint64_t)w << 8) ^ hgt;
    if (g_trace && getenv("DENPA_DUMP_TEX")) {              // write every texture seen in the traced frame as a BMP (RGBA -> BGRA)
        char name[260]; snprintf(name, sizeof name, "%s_%08x.bmp", getenv("DENPA_DUMP_TEX"), va);
        if (FILE* f = fopen(name, "wb")) {
            BITMAPFILEHEADER fh{}; BITMAPINFOHEADER bi{}; fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof bi; fh.bfSize = fh.bfOffBits + (DWORD)px.size();
            bi.biSize = sizeof bi; bi.biWidth = w; bi.biHeight = -(int)hgt; bi.biPlanes = 1; bi.biBitCount = 32; bi.biCompression = BI_RGB;
            fwrite(&fh, sizeof fh, 1, f); fwrite(&bi, sizeof bi, 1, f);
            std::vector<uint8_t> bgra(px); for (size_t i = 0; i < bgra.size(); i += 4) { std::swap(bgra[i], bgra[i + 2]); if (bgra[i + 3] && !(bgra[i] | bgra[i + 1] | bgra[i + 2])) { bgra[i] = bgra[i + 1] = bgra[i + 2] = 0; } }
            fwrite(bgra.data(), 1, bgra.size(), f); fclose(f);
        }
    }
    if (g_trace) {
        size_t nz = 0, cnt = 0, opaque = 0; for (size_t i = 0; i < px.size(); i += 4) { cnt++; if (px[i] | px[i + 1] | px[i + 2]) nz++; if (px[i + 3]) opaque++; }
        printf("  texture %08x %ux%u fmt %u: %zu/%zu texels with colour, %zu with alpha\n", va, w, hgt, fmt, nz, cnt, opaque); fflush(stdout);
    }
    auto it = tex_cache.find(key);
    if (it != tex_cache.end()) { *ok = true; fast_cache[raw_hash ^ ((uint64_t)va << 7)] = it->second; return it->second; }
    if (tex_cache.size() > 3000) { for (auto& p : tex_cache) glDeleteTextures(1, &p.second); tex_cache.clear(); fast_cache.clear(); }
    GLuint t; glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    static int tl = 0; if (tl++ < 6) { printf("texture %08x %ux%u fmt %u first pixels %02x%02x%02x%02x %02x%02x%02x%02x\n", va, w, hgt, fmt, px[0], px[1], px[2], px[3], px[4], px[5], px[6], px[7]); fflush(stdout); }
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, hgt, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    tex_cache[key] = t; fast_cache[raw_hash ^ ((uint64_t)va << 7)] = t; *ok = true; return t;
}

// ------------------------------------------------------------------ drawing
static GLenum blend_factor(unsigned f) {
    switch (f) { case 0: return GL_ZERO; case 1: return GL_ONE; case 2: return GL_SRC_COLOR; case 3: return GL_ONE_MINUS_SRC_COLOR;
        case 4: return GL_DST_COLOR; case 5: return GL_ONE_MINUS_DST_COLOR; case 6: return GL_SRC_ALPHA; case 7: return GL_ONE_MINUS_SRC_ALPHA;
        case 8: return GL_DST_ALPHA; case 9: return GL_ONE_MINUS_DST_ALPHA; case 10: return GL_CONSTANT_COLOR; case 11: return GL_ONE_MINUS_CONSTANT_COLOR;
        case 12: return GL_CONSTANT_ALPHA; case 13: return GL_ONE_MINUS_CONSTANT_ALPHA; default: return GL_SRC_ALPHA_SATURATE; }
}
static GLenum blend_eq(unsigned e) { switch (e) { case 0: return GL_FUNC_ADD; case 1: return GL_FUNC_SUBTRACT; case 2: return GL_FUNC_REVERSE_SUBTRACT; case 3: return GL_MIN; default: return GL_MAX; } }
static GLenum cmp_func(unsigned f) { static const GLenum t[8] = {GL_NEVER, GL_ALWAYS, GL_EQUAL, GL_NOTEQUAL, GL_LESS, GL_LEQUAL, GL_GREATER, GL_GEQUAL}; return t[f & 7]; }
// Uniform locations are looked up once per name and program (names are literals, so the address is the key).
static GLint U(const char* name) {
    static std::unordered_map<GLuint, std::unordered_map<const char*, GLint>> locs;
    auto& m = locs[cur_prog];
    auto it = m.find(name); if (it != m.end()) return it->second;
    return m[name] = glGetUniformLocation(cur_prog, name);
}

// ------------------------------------------------------------------ vertex-shader worker pool
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <functional>
static std::atomic<uint64_t> g_vs_instr_extra{0};
static void vs_instr_add(uint64_t n) { g_vs_instr_extra += n; }
struct VsPool {
    std::vector<std::thread> threads; std::mutex m; std::condition_variable cv_work, cv_done;
    const std::function<void(int, int)>* fn = nullptr; std::atomic<int> next{0}; int total = 0, chunk = 1, busy = 0; unsigned gen = 0; bool quit = false;
    void worker() {
        unsigned seen = 0;
        for (;;) {
            { std::unique_lock<std::mutex> l(m); cv_work.wait(l, [&] { return quit || gen != seen; }); if (quit) return; seen = gen; ++busy; }
            drain();
            { std::unique_lock<std::mutex> l(m); if (--busy == 0) cv_done.notify_all(); }
        }
    }
    void drain() { for (;;) { int b = next.fetch_add(chunk); if (b >= total) break; (*fn)(b, std::min(b + chunk, total)); } }
    void run(int n, int ch, const std::function<void(int, int)>& f) {
        if (threads.empty()) { unsigned c = std::thread::hardware_concurrency(); int w = (int)std::min(std::max(c, 2u) - 1, 7u); for (int i = 0; i < w; ++i) threads.emplace_back([this] { worker(); }); }
        { std::unique_lock<std::mutex> l(m); fn = &f; total = n; chunk = ch; next = 0; ++gen; }
        cv_work.notify_all();
        drain();                                                                  // the calling thread helps
        std::unique_lock<std::mutex> l(m); cv_done.wait(l, [&] { return next.load() >= total && busy == 0; });
    }
};
static VsPool* g_vs_pool = new VsPool;                                            // intentionally leaked: workers outlive static destruction
static void vs_pool_run(int n, int chunk, const std::function<void(int, int)>& f) { g_vs_pool->run(n, chunk, f); }
static uint64_t g_pt[4], g_pverts;                          // DENPA_PROFILE: vertex shading, texture lookup, GL submit (QPC ticks)
static const bool g_prof_on = getenv("DENPA_PROFILE") != nullptr;
static uint64_t qpc() { if (!g_prof_on) return 0; LARGE_INTEGER v; QueryPerformanceCounter(&v); return (uint64_t)v.QuadPart; }
static void prof_report() {
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    g_vm_instructions += g_vs_instr_extra.exchange(0);
    { size_t tot_big = 0; unsigned long long vb = 0, vs = 0; for (auto& kv : g_gpu_vs) { const GpuVs& g = kv.second; if (!g.n_draws) continue; if (g.src_size > 20000) { tot_big++; vb += g.n_verts; } else vs += g.n_verts; }
      printf(" GPU vertex programs: %zu big (>20 KB GLSL) shaded %llu vertices, small ones %llu vertices\n", tot_big, vb, vs); }
    printf(" vm: %llu instructions, %.1f per vertex\n", (unsigned long long)g_vm_instructions, g_pverts ? (double)g_vm_instructions / g_pverts : 0.0);
    printf(" gl profile: vertex shading %.2f s (%llu verts), textures %.2f s, state+submit %.2f s\n", (double)g_pt[0] / f.QuadPart, (unsigned long long)g_pverts, (double)g_pt[1] / f.QuadPart, (double)g_pt[2] / f.QuadPart);
}
void pica_gl_prof_reset() { memset(g_pt, 0, sizeof g_pt); g_pverts = 0; g_vm_instructions = 0; }
void pica_gl_draw(const PicaHost& host, uint32_t trigger) {
    if (!g_ready) return;
    static bool prof_init = false; if (!prof_init) { prof_init = true; if (getenv("DENPA_PROFILE")) atexit(prof_report); }
    uint64_t t_start = qpc(); const uint64_t g_slow_tex0 = g_pt[1];
    const uint32_t* R = host.regs;
    uint32_t count = R[0x228];
    if (g_trace) g_draw_in_frame++;
    uint32_t width = R[0x11E] & 0x7FF, height = ((R[0x11E] >> 12) & 0x3FF) + 1;
    uint32_t cva = host.phys_to_va((R[0x11D] & 0x0FFFFFFF) * 8);
    uint32_t dva = R[0x11C] ? host.phys_to_va((R[0x11C] & 0x0FFFFFFF) * 8) : 0;
    if (!count || count > 0x20000 || !width || !height || width > 1024 || height > 1024 || !host.in_range(cva, width * height * 4)) {
        if (g_trace) { printf("  DRAW REJECTED count %u target %08x (reg %08x) %ux%u in_range %d\n", count, cva, R[0x11D], width, height, (int)host.in_range(cva, width * height * 4)); fflush(stdout); }
        return;
    }
    unsigned colfmt = (R[0x117] >> 16) & 7;
    static bool warned = false; if (colfmt != 0 && !warned) { warned = true; printf("note: colour buffer format %u not handled (RGBA8 only)\n", colfmt); }

    // ---- vertex shader over all referenced vertices
    uint32_t base_phys = (R[0x200] & 0x1FFFFFFF) * 8;
    std::vector<uint32_t> indices(count);
    if (trigger == 0x22F) {
        uint32_t iva = host.phys_to_va(base_phys + (R[0x227] & 0x0FFFFFFF)); bool wide = R[0x227] >> 31;
        if (!host.in_range(iva, count * (wide ? 2 : 1))) return;
        for (uint32_t i = 0; i < count; ++i) indices[i] = wide ? *(const uint16_t*)(host.mem + iva + i * 2) : host.mem[iva + i];
    } else for (uint32_t i = 0; i < count; ++i) indices[i] = R[0x22A] + i;

    // attribute layout
    struct Attr { uint32_t buf_off; uint32_t vert_off; unsigned type, comps; uint32_t stride; bool ok = false; } attr[12];
    for (unsigned b = 0; b < 12; ++b) {
        uint32_t off = R[0x203 + b * 3], lo = R[0x204 + b * 3], hi = R[0x205 + b * 3];
        uint32_t stride = (hi >> 16) & 0xFF, ncomp = hi >> 28;
        uint64_t ids = (uint64_t)lo | ((uint64_t)(hi & 0xFFFF) << 32);
        uint32_t pos = 0;
        for (unsigned k = 0; k < ncomp; ++k) {
            unsigned id = (ids >> (k * 4)) & 15;
            if (id >= 12) { pos += 4 * (id - 11); continue; }
            uint32_t fmtbits = id < 8 ? (R[0x201] >> (id * 4)) & 15 : (R[0x202] >> ((id - 8) * 4)) & 15;
            unsigned type = fmtbits & 3, comps = ((fmtbits >> 2) & 3) + 1, csz = type == 3 ? 4 : type == 2 ? 2 : 1;
            pos = (pos + csz - 1) / csz * csz;
            attr[id] = {off, pos, type, comps, stride, true};
            pos += comps * csz;
        }
    }
    unsigned nattr = (R[0x202] >> 28) + 1; if (nattr > 12) nattr = 12;
    static int trace_draw_l = getenv("DENPA_VS_TRACE_DRAW") ? atoi(getenv("DENPA_VS_TRACE_DRAW")) : -1;
    if (g_trace && g_draw_in_frame == trace_draw_l) {
        printf("    layout: base %08x fmt %08x %08x perm %08x %08x trigger %x idx %08x\n", base_phys, R[0x201], R[0x202], R[0x2BB], R[0x2BC], trigger, R[0x227]);
        for (unsigned b = 0; b < 12; ++b) if (R[0x205 + b * 3] >> 28)
            printf("      buf%u off %08x ids %08x %08x\n", b, R[0x203 + b * 3], R[0x204 + b * 3], R[0x205 + b * 3]);
        for (unsigned a = 0; a < nattr; ++a) printf("      attr%u ok %d off %x+%x type %u comps %u stride %u\n", a, attr[a].ok, attr[a].buf_off, attr[a].vert_off, attr[a].type, attr[a].comps, attr[a].stride);
        printf("      indices:"); for (uint32_t i = 0; i < count && i < 24; ++i) printf(" %u", indices[i]); printf("\n");
    }
    // Validate each attribute's whole index span once (a per-vertex range query is very slow).
    bool attr_valid[12] = {};
    {
        uint32_t lo_i = 0xFFFFFFFFu, hi_i = 0; for (uint32_t i = 0; i < count; ++i) { lo_i = std::min(lo_i, indices[i]); hi_i = std::max(hi_i, indices[i]); }
        for (unsigned a = 0; a < 12; ++a) if (attr[a].ok) {
            const Attr& A = attr[a]; unsigned csz = A.type == 3 ? 4 : A.type == 2 ? 2 : 1;
            uint32_t va0 = host.phys_to_va(base_phys + A.buf_off + lo_i * A.stride + A.vert_off);
            attr_valid[a] = host.in_range(va0, (hi_i - lo_i) * A.stride + A.comps * csz);
        }
    }
    unsigned perm[16]; for (unsigned a = 0; a < 16; ++a) perm[a] = ((a < 8 ? R[0x2BB] >> (a * 4) : R[0x2BC] >> ((a - 8) * 4)) & 15);
    unsigned total_out = R[0x4F] & 15;
    // output semantic map: for each vs output register o, component c -> semantic id
    int sem[16][4]; for (int o = 0; o < 16; ++o) for (int c = 0; c < 4; ++c) sem[o][c] = 0x1F;
    for (unsigned o = 0; o < total_out && o < 7; ++o) for (int c = 0; c < 4; ++c) sem[o][c] = (R[0x50 + o] >> (c * 8)) & 0x1F;

    Vm vm; vm.h = &host; vm.bool_u = R[0x2B0] & 0xFFFF; for (int i = 0; i < 4; ++i) vm.int_u[i] = R[0x2B1 + i];
    float depth_scale = f24(R[0x4D]), depth_off = f24(R[0x4E]);
    std::map<uint32_t, std::array<float, 16>> cache;
    std::vector<float> out_vertices; out_vertices.reserve(count * 16);
    auto finish = [&](const float (*out)[4]) -> std::array<float, 16> {       // shader output registers -> GL vertex
        std::array<float, 16> o{};   // pos(4) color(4) tc01(4) tc2w(4)
        float pos[4] = {0, 0, 0, 1}, col[4] = {1, 1, 1, 1}, tc[3][2] = {{0, 0}, {0, 0}, {0, 0}}, tcw = 1;
        for (unsigned r = 0; r < total_out && r < 7; ++r) for (int c = 0; c < 4; ++c) {
            float v = out[r][c]; int s = sem[r][c];
            if (s <= 3) pos[s] = v; else if (s >= 8 && s <= 11) col[s - 8] = v;
            else if (s == 12) tc[0][0] = v; else if (s == 13) tc[0][1] = v; else if (s == 14) tc[1][0] = v; else if (s == 15) tc[1][1] = v;
            else if (s == 16) tcw = v; else if (s == 22) tc[2][0] = v; else if (s == 23) tc[2][1] = v;
        }
        float w = pos[3];
        float ndcz = w != 0 ? pos[2] / w : 0;
        float d01 = std::max(0.0f, std::min(1.0f, ndcz * depth_scale + depth_off));
        o[0] = pos[0]; o[1] = pos[1]; o[2] = (d01 * 2.0f - 1.0f) * w; o[3] = w;
        for (int c = 0; c < 4; ++c) o[4 + c] = std::max(0.0f, std::min(1.0f, col[c]));
        o[8] = tc[0][0]; o[9] = tc[0][1]; o[10] = tc[1][0]; o[11] = tc[1][1]; o[12] = tc[2][0]; o[13] = tc[2][1]; o[14] = tcw;
        return o;
    };
    auto shade_core = [&](Vm& vm, uint32_t index, size_t ncache) -> std::array<float, 16> {
        memset(&vm.in, 0, sizeof vm.in); memset(&vm.tmp, 0, sizeof vm.tmp); memset(&vm.out, 0, sizeof vm.out);
        vm.ended = vm.broke = false; vm.a0 = vm.a1 = vm.aL = 0; vm.cx = vm.cy = false;
        for (unsigned a = 0; a < nattr; ++a) {
            unsigned reg = perm[a]; if (reg >= 16) continue;
            if (!attr[a].ok || ((R[0x202] >> (16 + a)) & 1)) {      // fixed attribute: constant from regs 0x232-0x235
                memcpy(vm.in[reg], host.fixed_attr[a], sizeof vm.in[reg]); continue;
            }
            const Attr& A = attr[a];
            uint32_t va = host.phys_to_va(base_phys + A.buf_off + index * A.stride + A.vert_off);
            unsigned csz = A.type == 3 ? 4 : A.type == 2 ? 2 : 1;
            vm.in[reg][0] = vm.in[reg][1] = vm.in[reg][2] = 0; vm.in[reg][3] = 1.0f;
            if (!attr_valid[a]) continue;
            for (unsigned c = 0; c < A.comps; ++c) {
                const uint8_t* p = host.mem + va + c * csz; float v;
                switch (A.type) { case 0: v = (float)(int8_t)*p; break; case 1: v = (float)*p; break; case 2: v = (float)*(const int16_t*)p; break; default: memcpy(&v, p, 4); }
                vm.in[reg][c] = v;
            }
        }
        float in0[4]; memcpy(in0, vm.in[0], sizeof in0);
        static int vm_traces = 0;
        static int trace_draw = getenv("DENPA_VS_TRACE_DRAW") ? atoi(getenv("DENPA_VS_TRACE_DRAW")) : -1;
        bool want = g_trace && ncache == 0 && vm_traces < 1;
        vm.run_range(R[0x2BA] & 0xFFFF, 512, 0);
        if (want && (vm.out[0][0] != vm.out[0][0] || g_draw_in_frame == trace_draw)) {   // NaN position or chosen draw: replay with a trace
            vm_traces++;
            printf("    --- VS trace, entry %03x, bool %04x int %08x %08x\n", R[0x2BA] & 0xFFFF, vm.bool_u, vm.int_u[0], vm.int_u[1]);
            for (unsigned a = 0; a < 8; ++a) printf("      in%u %g %g %g %g\n", a, vm.in[a][0], vm.in[a][1], vm.in[a][2], vm.in[a][3]);
            memset(&vm.tmp, 0, sizeof vm.tmp); memset(&vm.out, 0, sizeof vm.out);
            vm.ended = vm.broke = false; vm.a0 = vm.a1 = vm.aL = 0; vm.cx = vm.cy = false; vm.trace = true;
            vm.run_range(R[0x2BA] & 0xFFFF, 512, 0); vm.trace = false;
            for (int u = 0; u < 96; ++u) if (host.uniforms[u][0] || host.uniforms[u][1] || host.uniforms[u][2] || host.uniforms[u][3])
                printf("      c%d %g %g %g %g\n", u, host.uniforms[u][0], host.uniforms[u][1], host.uniforms[u][2], host.uniforms[u][3]);
        }
        if (g_trace && g_draw_in_frame == trace_draw && ncache < 8)
            printf("    v%u in0 %g %g %g in7 %g %g %g %g -> o0 %g %g %g %g\n", index, in0[0], in0[1], in0[2], vm.in[7][0], vm.in[7][1], vm.in[7][2], vm.in[7][3], vm.out[0][0], vm.out[0][1], vm.out[0][2], vm.out[0][3]);
        if (g_trace && ncache == 0) {
            printf("    v%u in0 %.2f %.2f %.2f %.2f -> out0 %.3f %.3f %.3f %.3f\n", index, in0[0], in0[1], in0[2], in0[3], vm.out[0][0], vm.out[0][1], vm.out[0][2], vm.out[0][3]);
            for (int u = 0; u < 8; ++u) printf("    c%d %.5f %.5f %.5f %.5f\n", u, host.uniforms[u][0], host.uniforms[u][1], host.uniforms[u][2], host.uniforms[u][3]);
        }
        return finish(vm.out);
    };
    auto shade = [&](uint32_t index) -> const std::array<float, 16>& {            // serial, memoized
        auto it = cache.find(index); if (it != cache.end()) return it->second;
        std::array<float, 16> o = shade_core(vm, index, cache.size()); g_vm_instructions += vm.ninstr; vm.ninstr = 0;
        return cache[index] = o;
    };
    // Geometry shader (reg 0x229 = 2): every vertex runs the vertex shader, whose outputs feed the geometry shader,
    // which emits finished triangles. Only "point" mode is implemented (a fixed number of inputs per run).
    const bool use_gs = (R[0x229] & 3) == 2;
    if (use_gs) {
        static bool noted = false;
        if (R[0x252] & 3) { if (!noted) { noted = true; printf("note: geometry shader mode %u not handled\n", R[0x252] & 3); } return; }
        const uint32_t entry = R[0x28A] & 0xFFFF;
        if (entry >= 4096 || !host.gs_code[entry]) return;       // shader not uploaded yet (older save state)
        PicaHost gh = host; gh.code = host.gs_code; gh.swizzle = host.gs_swizzle; gh.uniforms = host.gs_uniforms;
        Vm gs; gs.h = &gh; gs.code_size = 4096; gs.bool_u = R[0x280] & 0xFFFF; for (int i = 0; i < 4; ++i) gs.int_u[i] = R[0x281 + i];
        memset(gs.tmp, 0, sizeof gs.tmp); memset(gs.em_buf, 0, sizeof gs.em_buf);
        std::vector<VSOut> tris; gs.emitted = &tris;
        const unsigned want = (R[0x289] & 15) + 1, vs_out = (R[0x24A] & 15) + 1; unsigned have = 0; float in[16][4];
        for (uint32_t idx : indices) {
            shade_core(vm, idx, 1); g_vm_instructions += vm.ninstr; vm.ninstr = 0;
            for (unsigned r = 0, n = 0; r < 16 && n < vs_out && have < want; ++r) if ((R[0x2BD] >> r) & 1) { memcpy(in[have++], vm.out[r], 16); ++n; }
            if (have < want) continue;
            have = 0; memset(gs.in, 0, sizeof gs.in); memset(gs.out, 0, sizeof gs.out);
            for (unsigned a = 0; a < want; ++a) memcpy(gs.in[((a < 8 ? R[0x28B] >> (a * 4) : R[0x28C] >> ((a - 8) * 4)) & 15)], in[a], 16);
            gs.ended = gs.broke = false; gs.a0 = gs.a1 = gs.aL = 0; gs.cx = gs.cy = false;
            gs.run_range(entry, 4096, 0);
            g_vm_instructions += gs.ninstr; gs.ninstr = 0;
        }
        for (const VSOut& t : tris) {
            float packed[16][4] = {}; for (unsigned r = 0, n = 0; r < 16; ++r) if ((R[0x28D] >> r) & 1) memcpy(packed[n++], t.v[r], 16);
            const auto o = finish(packed); out_vertices.insert(out_vertices.end(), o.begin(), o.end());
        }
        if (g_trace) printf("    geometry shader: %u points -> %zu triangles (inputs %u, vs outputs %u mask %x, gs mask %x, entry %03x)\n", count, tris.size() / 3, want, vs_out, R[0x2BD], R[0x28D], entry);
    }
    // primitive assembly
    unsigned prim = (R[0x25E] >> 8) & 3;
    std::vector<uint32_t> tri;
    if (use_gs) {}
    else if (prim == 1) { for (uint32_t i = 0; i + 2 < count; ++i) { if (i & 1) { tri.push_back(indices[i + 1]); tri.push_back(indices[i]); } else { tri.push_back(indices[i]); tri.push_back(indices[i + 1]); } tri.push_back(indices[i + 2]); } }
    else if (prim == 2) { for (uint32_t i = 1; i + 1 < count; ++i) { tri.push_back(indices[0]); tri.push_back(indices[i]); tri.push_back(indices[i + 1]); } }
    else { for (uint32_t i = 0; i + 2 < count; i += 3) { tri.push_back(indices[i]); tri.push_back(indices[i + 1]); tri.push_back(indices[i + 2]); } }
    // ---- vertex shading on the GPU (falls back to the CPU interpreter below when the program cannot be translated)
    GpuVs* gpu = nullptr; std::vector<float> g_attrs; std::vector<uint32_t> g_elems; unsigned g_nattr = 0; unsigned g_slot_mask = 0; unsigned g_slot_pos[16] = {};
    static const bool uvlog_on = getenv("DENPA_UVLOG") != nullptr;
    if (!g_cpu_vs_only && !g_trace && !uvlog_on && !use_gs && !tri.empty() && nattr >= 1)
        gpu = gpu_vs_get(host, R[0x2BA] & 0xFFFF, nattr, perm, total_out, sem);
    if (gpu) {
        for (unsigned a = 0; a < nattr; ++a) if (perm[a] < 16) g_slot_mask |= 1u << perm[a];
        for (unsigned k = 0, n = 0; k < 16; ++k) if (g_slot_mask >> k & 1) g_slot_pos[k] = n++;
        g_nattr = (unsigned)__popcnt(g_slot_mask);
        uint32_t lo = 0xFFFFFFFFu, hi = 0; for (uint32_t idx : tri) { lo = std::min(lo, idx); hi = std::max(hi, idx); }
        std::vector<uint32_t> uniq; g_elems.resize(tri.size());
        if (hi - lo < (1u << 20)) {
            std::vector<int32_t> remap(hi - lo + 1, -1);
            for (size_t i = 0; i < tri.size(); ++i) { int32_t& r = remap[tri[i] - lo]; if (r < 0) { r = (int32_t)uniq.size(); uniq.push_back(tri[i]); } g_elems[i] = (uint32_t)r; }
        } else {
            std::unordered_map<uint32_t, uint32_t> seen;
            for (size_t i = 0; i < tri.size(); ++i) { auto r = seen.emplace(tri[i], (uint32_t)uniq.size()); if (r.second) uniq.push_back(tri[i]); g_elems[i] = r.first->second; }
        }
        g_attrs.assign(uniq.size() * g_nattr * 4, 0.0f);
        for (size_t u = 0; u < uniq.size(); ++u) for (unsigned a = 0; a < nattr; ++a) {
            if (perm[a] >= 16) continue;
            float* d = &g_attrs[(u * g_nattr + g_slot_pos[perm[a]]) * 4]; d[0] = d[1] = d[2] = 0.0f; d[3] = 1.0f;
            if (!attr[a].ok || ((R[0x202] >> (16 + a)) & 1)) { memcpy(d, host.fixed_attr[a], 16); continue; }
            if (!attr_valid[a]) continue;
            const Attr& A = attr[a];
            uint32_t va = host.phys_to_va(base_phys + A.buf_off + uniq[u] * A.stride + A.vert_off);
            unsigned csz = A.type == 3 ? 4 : A.type == 2 ? 2 : 1;
            for (unsigned c = 0; c < A.comps; ++c) {
                const uint8_t* q = host.mem + va + c * csz; float v;
                switch (A.type) { case 0: v = (float)(int8_t)*q; break; case 1: v = (float)*q; break; case 2: v = (float)*(const int16_t*)q; break; default: memcpy(&v, q, 4); }
                d[c] = v;
            }
        }
        g_pverts += uniq.size(); gpu->n_draws++; gpu->n_verts += uniq.size();
    }
    if (!gpu && !g_trace && tri.size() >= 128) {                                   // data-parallel vertex shading
        std::vector<uint32_t> uniq; { std::unordered_map<uint32_t, uint32_t> seen; seen.reserve(tri.size()); for (uint32_t idx : tri) if (seen.emplace(idx, 0).second) uniq.push_back(idx); }
        if (uniq.size() >= 64) {
            std::vector<std::array<float, 16>> res(uniq.size());
            vs_pool_run((int)uniq.size(), 16, [&](int b, int e) {
                Vm w; w.h = &host; w.bool_u = vm.bool_u; memcpy(w.int_u, vm.int_u, sizeof w.int_u);
                for (int i = b; i < e; ++i) res[i] = shade_core(w, uniq[i], 1);
                vs_instr_add(w.ninstr);
            });
            for (size_t i = 0; i < uniq.size(); ++i) cache[uniq[i]] = res[i];
        }
    }
    if (!gpu) for (uint32_t idx : tri) { const auto& o = shade(idx); out_vertices.insert(out_vertices.end(), o.begin(), o.end()); }
    g_pt[0] += qpc() - t_start; if (!gpu) g_pverts += cache.size();
    if (gpu ? g_elems.empty() : out_vertices.empty()) return;
    uint64_t t_gl = qpc();

    // ---- GL state
    Target* tg = get_target(cva, width, height, dva, host);
    glBindFramebuffer(GL_FRAMEBUFFER, tg->fbo);
    uint32_t vpw = (uint32_t)(f24(R[0x41]) * 2), vph = (uint32_t)(f24(R[0x43]) * 2);
    if (!vpw || !vph) { vpw = width; vph = height; }
    const uint32_t S = (uint32_t)g_scale;
    glViewport((R[0x68] & 0x3FF) * S, ((R[0x68] >> 16) & 0x3FF) * S, vpw * S, vph * S);
    if ((R[0x65] & 3) == 3) { uint32_t x1 = R[0x66] & 0x3FF, y1 = (R[0x66] >> 16) & 0x3FF, x2 = R[0x67] & 0x3FF, y2 = (R[0x67] >> 16) & 0x3FF; glEnable(GL_SCISSOR_TEST); glScissor(x1 * S, y1 * S, (x2 - x1 + 1) * S, (y2 - y1 + 1) * S); }
    else glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    uint32_t dtest = R[0x107];
    if (dva && (dtest & 1)) { glEnable(GL_DEPTH_TEST); glDepthFunc(cmp_func((dtest >> 4) & 7)); glDepthMask((dtest >> 12) & 1 ? GL_TRUE : GL_FALSE); }
    else glDisable(GL_DEPTH_TEST);
    glColorMask((dtest >> 8) & 1, (dtest >> 9) & 1, (dtest >> 10) & 1, (dtest >> 11) & 1);
    if ((R[0x100] >> 8) & 1) {
        uint32_t bf = R[0x101]; glEnable(GL_BLEND);
        glBlendEquationSeparate(blend_eq(bf & 7), blend_eq((bf >> 8) & 7));
        glBlendFuncSeparate(blend_factor((bf >> 16) & 15), blend_factor((bf >> 20) & 15), blend_factor((bf >> 24) & 15), blend_factor((bf >> 28) & 15));
        uint32_t bc = R[0x103]; glBlendColor((bc & 255) / 255.0f, (bc >> 8 & 255) / 255.0f, (bc >> 16 & 255) / 255.0f, (bc >> 24) / 255.0f);
    } else glDisable(GL_BLEND);

    cur_prog = gpu ? gpu->prog : prog; glUseProgram(cur_prog);
    const bool enhance_tex = g_filter > 0 && dva && (R[0x107] & 1);
    // textures
    int tex_en[3]; static const uint32_t TB[3] = {0x81, 0x91, 0x99}, TA[3] = {0x85, 0x95, 0x9D}, TF[3] = {0x8E, 0x96, 0x9E};
    for (int t = 0; t < 3; ++t) {
        tex_en[t] = (R[0x80] >> t) & 1;
        glActiveTexture(GL_TEXTURE0 + t);
        if (!tex_en[t]) continue;
        uint32_t dim = R[TB[t] + 1], cfg = R[TB[t] + 2];
        uint32_t tw = (dim >> 16) & 0x7FF, th = dim & 0x7FF;
        uint32_t tva = host.phys_to_va(R[TA[t]] * 8); unsigned tf = R[TF[t]] & 15;
        uint64_t t_tex = qpc();
        bool ok; GLuint id = get_texture(host, tva, tw, th, tf, &ok);
        g_pt[1] += qpc() - t_tex;
        if (!ok) { tex_en[t] = 0; continue; }
        glBindTexture(GL_TEXTURE_2D, id);
        auto wrap = [](unsigned m) { return m == 0 ? GL_CLAMP_TO_EDGE : m == 1 ? GL_CLAMP_TO_BORDER : m == 3 ? GL_MIRRORED_REPEAT : GL_REPEAT; };
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap((cfg >> 12) & 3)); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap((cfg >> 8) & 3));
        bool lin_mag = (cfg >> 1) & 1, lin_min = (cfg >> 2) & 1;
        if (enhance_tex) {                                      // 3D draws only: menus and text keep the game's own sampling
            lin_mag = lin_min = true;
            if (g_filter >= 2) {
                static std::set<GLuint> mipped; if (mipped.insert(id).second) p_glGenerateMipmap(GL_TEXTURE_2D);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
                if (g_aniso_max > 1.0f) glTexParameterf(GL_TEXTURE_2D, 0x84FE, std::min(g_aniso_max, 16.0f));
            }
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, lin_mag ? GL_LINEAR : GL_NEAREST);
        if (!(enhance_tex && g_filter >= 2)) { glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, lin_min ? GL_LINEAR : GL_NEAREST); if (g_aniso_max > 1.0f) glTexParameterf(GL_TEXTURE_2D, 0x84FE, 1.0f); }
    }
    // DENPA_UVLOG=1: for draws sampling a 512x512 ETC1A4 texture (the Denpa Man part atlases), print each quad's
    // screen box and the atlas rectangle it uses (atlas pixels, top-left origin).
    if (static bool uvlog = getenv("DENPA_UVLOG") != nullptr; uvlog) {
        for (int t = 0; t < 3; ++t) {
            if (!tex_en[t]) continue;
            uint32_t dim = R[TB[t] + 1]; if (((dim >> 16) & 0x7FF) != 512 || (dim & 0x7FF) != 512 || (R[TF[t]] & 15) != 13) continue;
            int tcs = t == 2 && !((R[0x80] >> 13) & 1) ? 2 : t;
            size_t nv = out_vertices.size() / 16;
            printf("UV tgt %08x unit %d tex %08x verts %zu\n", cva, t, R[TA[t]] * 8, nv);
            for (size_t q = 0; q + 6 <= nv && q < 600; q += 6) {
                float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, u0 = 1e9f, v0 = 1e9f, u1 = -1e9f, v1 = -1e9f;
                for (size_t k = q; k < q + 6; ++k) {
                    const float* o = &out_vertices[k * 16]; float w = o[3] ? o[3] : 1;
                    float sx = (o[0] / w * 0.5f + 0.5f) * vpw, sy = (o[1] / w * 0.5f + 0.5f) * vph;
                    float u = tcs == 0 ? o[8] : tcs == 1 ? o[10] : o[12], v = tcs == 0 ? o[9] : tcs == 1 ? o[11] : o[13];
                    x0 = std::min(x0, sx); x1 = std::max(x1, sx); y0 = std::min(y0, sy); y1 = std::max(y1, sy);
                    u0 = std::min(u0, u * 512); u1 = std::max(u1, u * 512); v0 = std::min(v0, (1 - v) * 512); v1 = std::max(v1, (1 - v) * 512);
                }
                printf("  quad scr %.0f,%.0f-%.0f,%.0f atlas %.1f,%.1f-%.1f,%.1f\n", x0, y0, x1, y1, u0, v0, u1, v1);
                static bool verts = getenv("DENPA_UVLOG")[0] == '2';
                if (verts) for (size_t k = q; k < q + 6; ++k) {
                    const float* o = &out_vertices[k * 16]; float w = o[3] ? o[3] : 1;
                    float u = tcs == 0 ? o[8] : tcs == 1 ? o[10] : o[12], v = tcs == 0 ? o[9] : tcs == 1 ? o[11] : o[13];
                    printf("    v %.3f %.3f %.3f %.3f\n", (o[0] / w * 0.5f + 0.5f) * vpw, (o[1] / w * 0.5f + 0.5f) * vph, u * 512, (1 - v) * 512);
                }
            }
        }
    }
    glUniform1iv(U("tex_en"), 3, tex_en);
    { static int dm = getenv("DENPA_GL_DEBUG") ? atoi(getenv("DENPA_GL_DEBUG")) : 0; glUniform1i(U("dbg_mode"), dm); }
    glUniform1i(U("tex0"), 0); glUniform1i(U("tex1"), 1); glUniform1i(U("tex2"), 2);
    glUniform1i(U("tex2_uses_tc1"), (R[0x80] >> 13) & 1);
    // TEV
    static const uint32_t TS[6] = {0xC0, 0xC8, 0xD0, 0xD8, 0xF0, 0xF8};
    int csrc[18], cmod[18], asrc[18], amod[18], cop[6], aop[6], csc[6], asc[6], upc[6] = {}, upa[6] = {}; float tconst[24];
    for (int s = 0; s < 6; ++s) {
        uint32_t src = R[TS[s]], mod = R[TS[s] + 1], ops = R[TS[s] + 2], cc = R[TS[s] + 3], sc = R[TS[s] + 4];
        for (int k = 0; k < 3; ++k) { csrc[s * 3 + k] = (src >> (k * 4)) & 15; asrc[s * 3 + k] = (src >> (16 + k * 4)) & 15; cmod[s * 3 + k] = (mod >> (k * 4)) & 15; amod[s * 3 + k] = (mod >> (12 + k * 4)) & 7; }
        cop[s] = ops & 15; aop[s] = (ops >> 16) & 15; csc[s] = std::min<uint32_t>(sc & 3, 2); asc[s] = std::min<uint32_t>((sc >> 16) & 3, 2);
        for (int c = 0; c < 4; ++c) tconst[s * 4 + c] = ((cc >> (c * 8)) & 255) / 255.0f;
        if (s < 4) { upc[s] = (R[0xE0] >> (8 + s)) & 1; upa[s] = (R[0xE0] >> (12 + s)) & 1; }
    }
    glUniform1iv(U("csrc"), 18, csrc); glUniform1iv(U("cmod"), 18, cmod); glUniform1iv(U("asrc"), 18, asrc); glUniform1iv(U("amod"), 18, amod);
    glUniform1iv(U("cop"), 6, cop); glUniform1iv(U("aop"), 6, aop); glUniform1iv(U("cscale"), 6, csc); glUniform1iv(U("ascale"), 6, asc);
    glUniform4fv(U("tconst"), 6, tconst); glUniform1iv(U("upd_c"), 6, upc); glUniform1iv(U("upd_a"), 6, upa);
    glUniform1i(U("light_en"), !(R[0x8F] & 1) ? 0 : 1);   // 0x8F bit 0: fragment lighting enable
    uint32_t bc = R[0xFD]; glUniform4f(U("tbuf"), (bc & 255) / 255.0f, (bc >> 8 & 255) / 255.0f, (bc >> 16 & 255) / 255.0f, (bc >> 24) / 255.0f);
    uint32_t at = R[0x104]; glUniform1i(U("atest_en"), at & 1); glUniform1i(U("atest_fn"), (at >> 4) & 7); glUniform1f(U("atest_ref"), ((at >> 8) & 255) / 255.0f);
    if (gpu) {
        glUniform4fv(gpu->u_fu, 96, &host.uniforms[0][0]);
        glUniform1i(gpu->u_bu, (int)(R[0x2B0] & 0xFFFF));
        int iu[4]; for (int i = 0; i < 4; ++i) iu[i] = (int)R[0x2B1 + i];
        glUniform1iv(gpu->u_iu, 4, iu);
        glUniform4f(gpu->u_dep, depth_scale, depth_off, 0.0f, 0.0f);
        if (!g_gpu_vao) { glGenVertexArrays(1, &g_gpu_vao); glGenBuffers(1, &g_gpu_vbo); glGenBuffers(1, &g_gpu_ebo); }
        glBindVertexArray(g_gpu_vao); glBindBuffer(GL_ARRAY_BUFFER, g_gpu_vbo);
        glBufferData(GL_ARRAY_BUFFER, g_attrs.size() * 4, g_attrs.data(), GL_STREAM_DRAW);
        for (unsigned i = 0; i < 16; ++i) {
            if (g_slot_mask >> i & 1) { glEnableVertexAttribArray(i); glVertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, g_nattr * 16, (void*)(uintptr_t)(g_slot_pos[i] * 16)); }
            else glDisableVertexAttribArray(i);
        }
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_gpu_ebo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, g_elems.size() * 4, g_elems.data(), GL_STREAM_DRAW);
        glDrawElements(GL_TRIANGLES, (GLsizei)g_elems.size(), GL_UNSIGNED_INT, nullptr);
    } else {
        glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, out_vertices.size() * 4, out_vertices.data(), GL_STREAM_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(out_vertices.size() / 16));
    }
    tg->dirty = true; tg->stamp = ++g_stamp;
    g_pt[2] += qpc() - t_gl;
    if (g_prof_on) {
        LARGE_INTEGER qf; QueryPerformanceFrequency(&qf); double tot = (double)(qpc() - t_start) * 1000.0 / qf.QuadPart;
        if (tot > 40.0) printf("SLOW DRAW %.1f ms: shading %.1f, textures %.1f, gl submit %.1f (gpu %d, %zu elements, %zu cpu verts)\n", tot, (double)(t_gl - t_start) * 1000.0 / qf.QuadPart,
            (double)(g_pt[1] - g_slow_tex0) * 1000.0 / qf.QuadPart, (double)(qpc() - t_gl) * 1000.0 / qf.QuadPart, gpu ? 1 : 0, g_elems.size(), out_vertices.size() / 16);
    }
    if (g_trace) {
        float mnx = 1e9f, mxx = -1e9f, mny = 1e9f, mxy = -1e9f;
        for (size_t i = 0; i < out_vertices.size() / 16; ++i) { const float* v = &out_vertices[i * 16]; float w = v[3] ? v[3] : 1; mnx = std::min(mnx, v[0] / w); mxx = std::max(mxx, v[0] / w); mny = std::min(mny, v[1] / w); mxy = std::max(mxy, v[1] / w); }
        uint32_t d0 = R[TB[0] + 1];
        float u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f;
        for (size_t i = 0; i < out_vertices.size() / 16; ++i) { const float* v = &out_vertices[i * 16]; u0 = std::min(u0, v[8]); u1 = std::max(u1, v[8]); v0 = std::min(v0, v[9]); v1 = std::max(v1, v[9]); }
        printf("    uv0 u[%.3f,%.3f] v[%.3f,%.3f] scissor %08x %08x %08x\n", u0, u1, v0, v1, R[0x65], R[0x66], R[0x67]);
        printf("  DRAW tgt %08x %ux%u verts %zu ndc x[%.2f,%.2f] y[%.2f,%.2f] tex %d%d%d t0 %ux%u fmt %u addr %08x blend %u TEV0 %08x/%08x/%08x atest %u mask %x depth %x\n",
            cva, width, height, out_vertices.size() / 16, mnx, mxx, mny, mxy, tex_en[0], tex_en[1], tex_en[2], (d0 >> 16) & 0x7FF, d0 & 0x7FF, R[TF[0]] & 15,
            host.phys_to_va(R[TA[0]] * 8), (R[0x100] >> 8) & 1, R[0xC0], R[0xC1], R[0xC2], R[0x104] & 1, (R[0x107] >> 8) & 15, R[0x107] & 1);
        printf("    tev:"); for (int s = 0; s < 6; ++s) printf(" [%08x %08x %08x %08x %x]", R[TS[s]], R[TS[s] + 1], R[TS[s] + 2], R[TS[s] + 3], R[TS[s] + 4]);
        printf(" upd %08x bufc %08x lighting %x\n", R[0xE0], R[0xFD], R[0x8F]);
        fflush(stdout);
    }
    { static int errs = 0; GLenum e = glGetError(); if (e && errs++ < 10) { printf("GL error %04x after draw\n", e); fflush(stdout); } }
    static unsigned dbg = 0;
    if (getenv("DENPA_GL_TRACE") && ++dbg == 150) {
        printf("--- GL draw detail: prim %u count %u trigger %x vp %ux%u corner %x tgt %ux%u dva %08x\n", prim, count, trigger, vpw, vph, R[0x68], width, height, dva);
        for (size_t i = 0; i < std::min<size_t>(out_vertices.size() / 16, 6); ++i) {
            const float* v = &out_vertices[i * 16];
            printf("  v%zu pos %.3f %.3f %.3f %.3f col %.2f %.2f %.2f %.2f tc0 %.3f %.3f tc1 %.3f %.3f\n", i, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11]);
        }
        for (int s = 0; s < 6; ++s) printf("  TEV%d src %08x mod %08x op %08x const %08x scale %08x\n", s, R[TS[s]], R[TS[s] + 1], R[TS[s] + 2], R[TS[s] + 3], R[TS[s] + 4]);
        printf("  regs: 0x80=%08x 0x100=%08x 0x101=%08x 0x104=%08x 0x107=%08x 0xE0=%08x cull=%x\n", R[0x80], R[0x100], R[0x101], R[0x104], R[0x107], R[0xE0], R[0x40]);
        for (int t = 0; t < 1; ++t) {
            uint32_t dim = R[TB[t] + 1], tva = host.phys_to_va(R[TA[t]] * 8);
            printf("  tex%d dim %08x cfg %08x addr %08x fmt %u first texels %08x %08x\n", t, dim, R[TB[t] + 2], tva, R[TF[t]] & 15, host.in_range(tva, 8) ? *(const uint32_t*)(host.mem + tva) : 0, host.in_range(tva, 8) ? *(const uint32_t*)(host.mem + tva + 4) : 0);
        }
        printf("  vs outputs total %u map %08x %08x %08x; attrs %u fmt %08x %08x buf0 off %08x %08x %08x\n", total_out, R[0x50], R[0x51], R[0x52], nattr, R[0x201], R[0x202], R[0x203], R[0x204], R[0x205]);
        fflush(stdout);
    }
    static unsigned n = 0; if (n++ < 3 || n % 150 == 0) { printf("GL draw #%u: %u verts, target %08x %ux%u, textures %d%d%d\n", n, (unsigned)(out_vertices.size() / 16), cva, width, height, tex_en[0], tex_en[1], tex_en[2]); fflush(stdout); }
}
