// Loader, cooperative scheduler, SVC and service (IPC) emulation. Hand-written; no game data.
#define _CRT_SECURE_NO_WARNINGS
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>
#include <cstdio>
#include <cstdlib>
#include <io.h>
#include <chrono>
#include <cmath>
#include <array>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <algorithm>
#include <deque>
#include <future>
#include <filesystem>
#include "rt.h"
#include "pica_gl.h"
#include "options.h"
#include "warp.h"
#include "override.h"

extern const unsigned TEXT_BASE, TEXT_CHUNKS, CHUNK_BYTES;
extern void (*const CHUNKS[])(CPU&);

uint8_t* M;

// ---------------------------------------------------------------- memory
// One flag per 4 KB page of the 4 GB guest space: committed or not. Range checks (hundreds of thousands per
// second while rendering) read this instead of calling VirtualQuery, which is very slow.
static uint8_t page_committed[1u << 20];
static void mark_pages(uint32_t addr, uint32_t size, uint8_t value) {
    if (!size) return;
    uint64_t first = addr >> 12, last = ((uint64_t)addr + size - 1) >> 12;
    for (uint64_t p = first; p <= last && p < (1u << 20); ++p) page_committed[p] = value;
}
static void commit(uint32_t addr, uint32_t size) {
    if (size && !VirtualAlloc(M + addr, size, MEM_COMMIT, PAGE_READWRITE)) {
        printf("commit failed %08x +%x\n", addr, size); exit(1);
    }
    mark_pages(addr, size, 1);
}

// ---------------------------------------------------------------- kernel objects
enum Kind { EVENT, MUTEX, SEMAPHORE, THREAD, ARBITER, SHMEM, SESSION, OTHER };
struct Obj {
    Kind kind; bool signaled = false; int reset = 0;       // events: 0 oneshot, 1 sticky, 2 pulse
    int owner = 0, count = 0, max = 0;
    std::string name;
};
static std::map<uint32_t, Obj*> handles;
static uint32_t next_handle = 0x100;
static uint32_t new_handle(Obj* o) { uint32_t h = next_handle++; handles[h] = o; return h; }
static uint32_t make(Kind k, const std::string& name = "") { Obj* o = new Obj{k}; o->name = name; return new_handle(o); }
static Obj* get(uint32_t h) { auto it = handles.find(h); return it == handles.end() ? nullptr : it->second; }

struct Thread {
    CPU cpu{}; int prio = 0x30; Obj* self = nullptr; bool done = false;
    int core = 0;               // 0 = app core; 1 = system core (runs in parallel on hardware)
    // wait state
    bool waiting = false; std::vector<Obj*> objs; bool waitAll = false, waitN = false;
    int64_t wake = -1;          // ns, -1 = none
    uint32_t arb_addr = 0;      // waiting on address arbiter
};
static std::vector<Thread*> threads;
static Thread* cur;
static int64_t now_ns = 0, next_vblank = 16666667;
static uint32_t g_fps_extra_vt = 0;   // testing: DENPA_FPS_SCENE=<vtable hex> adds a scene to the 60 fps list
static uint32_t g_fps_obj = 0, g_scene_vt = 0, g_fps_scene_vt = 0;   // g_fps_scene_vt: the one scene (game 1: dungeon walking) that is verified for 60 fps
static std::vector<uint32_t> g_skip_pcs; static uint32_t g_watch_addr = 0, g_watch_val = 0; static int g_watch_n = 0;
static uint32_t g_fps_loop_lr = 0, g_fps_cmp_off = 0; static bool g_fps60 = false;   // per-game: where the game spins for its 30 fps target (set at start-up)
static uint32_t vblanks = 0;
static const uint32_t TLS_BASE = 0x1FF82000;
static int64_t next_dsp_tick = 4888000;
static unsigned pica_lists = 0, pica_draws = 0, audio_frames = 0;
static bool dsp_initialized = false;
static HWAVEOUT audio_device = nullptr;
struct AudioSlot { WAVEHDR header{}; int16_t samples[320]{}; bool prepared = false; };
static AudioSlot audio_slots[64];
static unsigned audio_slot_index = 0, audio_dropped = 0;
static bool dsp_source_logged[24]{};
static std::vector<int16_t> title_audio_pcm;
static size_t title_audio_cursor = 0;
static uint32_t title_audio_loop_start = 0;
static uint32_t audio_sample_rate = 32728;
static bool title_audio_loop = false;
static uint64_t auto_press_until = 0;
static unsigned gsp_reg_write_count = 0;

static Thread* spawn(uint32_t pc, uint32_t arg, uint32_t sp, int prio) {
    Thread* t = new Thread; t->prio = prio; t->cpu.pc = pc; t->cpu.r[0] = arg; t->cpu.r[13] = sp;
    t->cpu.id = (uint32_t)threads.size() + 1; t->cpu.tls = TLS_BASE + (uint32_t)threads.size() * 0x200;
    t->cpu.fpscr = 0x03000000;
    threads.push_back(t); return t;
}

static Obj* get(uint32_t h);
static Thread* thread_of(uint32_t h) {          // thread handle (or 0xFFFF8000 = current thread) -> Thread
    if (h == 0xFFFF8000) return cur;
    Obj* o = get(h); if (!o) return nullptr;
    for (Thread* t : threads) if (t->self == o) return t;
    return nullptr;
}
static bool try_acquire(Obj* o, Thread* t, bool take) {
    switch (o->kind) {
    case EVENT: if (!o->signaled) return false; if (take && o->reset == 0) o->signaled = false; return true;
    case MUTEX: if (o->count && o->owner != (int)t->cpu.id) return false; if (take) { o->owner = t->cpu.id; o->count++; } return true;
    case SEMAPHORE: if (o->count <= 0) return false; if (take) o->count--; return true;
    case THREAD: return o->signaled;
    default: return true;
    }
}

static bool poll_wait(Thread* t) {
    if (!t->waiting) return true;
    if (t->arb_addr) {
        if (t->wake >= 0 && now_ns >= t->wake) { t->arb_addr = 0; t->waiting = false; t->cpu.r[0] = 0x09401BFE; return true; }
        return false;
    }
    if (!t->objs.empty()) {
        if (t->waitAll) {
            bool all = true; for (Obj* o : t->objs) all &= try_acquire(o, t, false);
            if (all) { for (Obj* o : t->objs) try_acquire(o, t, true); t->waiting = false; t->cpu.r[0] = 0; return true; }
        } else for (size_t i = 0; i < t->objs.size(); i++)
            if (try_acquire(t->objs[i], t, true)) { t->waiting = false; t->cpu.r[0] = 0; if (t->waitN) t->cpu.r[1] = (uint32_t)i; return true; }
    }
    if (t->wake >= 0 && now_ns >= t->wake) {
        if (!t->objs.empty()) t->cpu.r[0] = 0x09401BFE;   // timeout
        t->waiting = false; return true;
    }
    return false;
}

static void signal_event(uint32_t h) { Obj* o = get(h); if (o) o->signaled = true; }

// ---------------------------------------------------------------- tracing
static std::map<std::string, int> seen;
static uint32_t recent_pc[32]; static unsigned recent_pos = 0, recent_count = 0;
static void trace_once(const std::string& s) { if (seen[s]++ == 0) { printf("[%6.3fs t%u] %s\n", now_ns / 1e9, cur ? cur->cpu.id : 0, s.c_str()); fflush(stdout); } }
static std::string fmt(const char* f, ...) { char b[512]; va_list a; va_start(a, f); vsnprintf(b, sizeof b, f, a); va_end(a); return b; }

// Sampling profiler (DENPA_SAMPLE=1): a helper thread samples the emulator thread's instruction pointer.
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
static std::map<uint64_t, unsigned> sample_hist; static volatile bool sampler_run = false; static HANDLE sampler_thread = nullptr, main_thread_handle = nullptr;
static DWORD WINAPI sampler_main(void*) {
    while (sampler_run) {
        Sleep(1);
        if (SuspendThread(main_thread_handle) == (DWORD)-1) continue;
        CONTEXT ctx{}; ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(main_thread_handle, &ctx)) sample_hist[ctx.Rip]++;
        ResumeThread(main_thread_handle);
    }
    return 0;
}
static void sampler_start() {
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &main_thread_handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
    sampler_run = true; sampler_thread = CreateThread(nullptr, 0, sampler_main, nullptr, 0, nullptr);
}
static void sampler_report() {
    if (!sampler_thread) return;
    sampler_run = false; WaitForSingleObject(sampler_thread, 2000);
    HANDLE proc = GetCurrentProcess(); SymSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_LINES); SymInitialize(proc, nullptr, TRUE);
    std::map<std::string, unsigned> by_function; unsigned total = 0;
    for (auto& kv : sample_hist) {
        char buf[sizeof(SYMBOL_INFO) + 256]; SYMBOL_INFO* sym = (SYMBOL_INFO*)buf; sym->SizeOfStruct = sizeof(SYMBOL_INFO); sym->MaxNameLen = 255; DWORD64 disp = 0;
        std::string name = SymFromAddr(proc, kv.first, &disp, sym) ? sym->Name : fmt("?%llx", (unsigned long long)kv.first);
        by_function[name] += kv.second; total += kv.second;
    }
    std::vector<std::pair<unsigned, std::string>> top; for (auto& kv : by_function) top.push_back({kv.second, kv.first});
    std::sort(top.rbegin(), top.rend());
    printf(" sampled %u points\n", total);
    for (size_t i = 0; i < top.size() && i < 30; ++i) printf("  %5.1f%%  %s\n", 100.0 * top[i].first / std::max(total, 1u), top[i].second.c_str());
}

// Wall-clock profile (DENPA_PROFILE=1): where the host time goes.
static uint64_t prof_ticks[12], prof_calls[12];
static const char* const prof_names[12] = {"guest code", "gpu draw", "gpu flush/readback", "gpu memfill", "vblank/present", "dsp", "gx queue (total)", "display transfer",
    "gx cmd list (total)", "gx dma copy", "gx memory fill", "gx texture copy"};
static const bool prof_on = getenv("DENPA_PROFILE") != nullptr;
static std::vector<std::pair<uint32_t, unsigned>> prof_order;   // first-seen order of block entries (pc, vblank)
static std::map<uint32_t, uint64_t> prof_count;
static std::set<uint32_t> prof_entries; static bool prof_entries_on = getenv("DENPA_ENTRIES_FILE") != nullptr;   // distinct block entry addresses (DENPA_ENTRIES_FILE=<path> dumps them at exit)
static std::map<uint32_t, std::pair<uint64_t, uint64_t>> prof_chunks;   // code address >> 8 -> (ticks, calls)
struct ProfScope {
    int k; LARGE_INTEGER t0;
    explicit ProfScope(int kind) : k(kind) { if (prof_on) QueryPerformanceCounter(&t0); }
    ~ProfScope() { if (!prof_on) return; LARGE_INTEGER t1; QueryPerformanceCounter(&t1); prof_ticks[k] += t1.QuadPart - t0.QuadPart; prof_calls[k]++; }
};
static void frame_stats_report();
static void report() {
    if (getenv("DENPA_COUNT_PAGES")) { unsigned n = 0; for (unsigned p = 0; p < (1u << 20); ++p) n += page_committed[p]; printf("committed pages: %u (%u MB)\n", n, n / 256); }
    if (prof_entries_on) { if (FILE* f = fopen(getenv("DENPA_ENTRIES_FILE"), "w")) { for (auto& e : prof_order) fprintf(f, "%08x %u %llu\n", e.first, e.second, (unsigned long long)prof_count[e.first]); fclose(f); } }
    printf("\n--- stopped at emulated %.3fs, %u vblanks, %zu threads ---\n", now_ns / 1e9, vblanks, threads.size());
    sampler_report();
    frame_stats_report();
    if (audio_dropped) printf(" audio frames dropped (queue full): %u\n", audio_dropped);
    if (getenv("DENPA_PROFILE")) {
        LARGE_INTEGER f; QueryPerformanceFrequency(&f);
        for (int k = 0; k < 12; ++k) printf(" profile %-20s %8.2f s  (%llu calls)\n", prof_names[k], (double)prof_ticks[k] / f.QuadPart, (unsigned long long)prof_calls[k]);
        std::vector<std::pair<uint64_t, uint32_t>> top; for (auto& kv : prof_chunks) top.push_back({kv.second.first, kv.first});
        std::sort(top.rbegin(), top.rend());
        for (size_t i = 0; i < top.size() && i < 14; ++i) printf(" hot code %08x: %.2f s (%llu calls)\n", top[i].second << 8, (double)top[i].first / f.QuadPart, (unsigned long long)prof_chunks[top[i].second].second);
    }
    for (Thread* t : threads) {
        printf(" thread %u prio %d pc %08x lr %08x sp %08x %s%s", t->cpu.id, t->prio, t->cpu.pc, t->cpu.r[14], t->cpu.r[13],
               t->done ? "done" : t->waiting ? "waiting on " : "ready",
               t->waiting ? (t->arb_addr ? fmt("arbiter %08x value %08x", t->arb_addr, LD32(t->arb_addr)).c_str() : t->objs.empty() ? "sleep" : fmt("kind %d %s", t->objs[0]->kind, t->objs[0]->name.c_str()).c_str()) : "");
        if (t->waiting && !t->arb_addr && !t->objs.empty()) printf(" event=%u", t->objs[0]->signaled ? 1u : 0u);
        printf("\n");
    }
    extern uint64_t svc_counts[64][128];
    for (Thread* t : threads) {
        printf(" svcs thread %u:", t->cpu.id);
        for (int s = 0; s < 128; ++s) if (svc_counts[t->cpu.id & 63][s]) printf(" %02x:%llu", s, svc_counts[t->cpu.id & 63][s]);
        printf("\n");
    }
    printf("repeated calls:\n");
    printf("graphics: %u PICA lists, %u draw triggers; audio: %u DSP frames\n", pica_lists, pica_draws, audio_frames);
    std::vector<std::pair<int, std::string>> v; for (auto& p : seen) v.push_back({p.second, p.first});
    std::sort(v.rbegin(), v.rend());
    for (size_t i = 0; i < v.size() && i < 12; i++) printf(" %8d x %s\n", v[i].first, v[i].second.c_str());
    printf("recent guest PCs:");
    for (unsigned i = 0; i < recent_count; ++i) printf(" %08x", recent_pc[(recent_pos + 32 - recent_count + i) % 32]);
    printf("\n");
    fflush(stdout);
}

[[noreturn]] void unimpl(CPU& c, uint32_t addr, uint32_t word) { printf("UNIMPLEMENTED instruction %08x at %08x (lr %08x)\n", word, addr, c.r[14]); report(); exit(2); }
[[noreturn]] void bad_pc(CPU& c) { printf("bad pc %08x (lr %08x)\n", c.pc, c.r[14]); report(); exit(3); }
void probe(CPU& c, uint32_t addr) {
    static unsigned hits = 0;
    if (++hits > 40) return;
    printf("probe %08x thread %u:", addr, c.id);
    for (int i = 0; i < 15; ++i) printf(" r%d=%08x", i, c.r[i]);
    printf("\n  s:");
    for (int i = 0; i < 32; ++i) printf(" %d=%g", i, c.s.f[i]);
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(M + c.r[4], &mbi, sizeof mbi) && mbi.State == MEM_COMMIT) { printf("\n  [r4]f:"); for (int i = 0; i < 24; ++i) { float f; uint32_t v = LD32(c.r[4] + i * 4); memcpy(&f, &v, 4); printf(" %x=%g", i * 4, f); } }
    printf("\n");
}
uint32_t cp15_read(CPU& c, uint32_t, uint32_t crn, uint32_t, uint32_t opc2) { return (crn == 13 && opc2 == 3) ? c.tls : 0; }

// ---------------------------------------------------------------- files (RomFS of the CXI)
static FILE* cxi; static uint64_t image_base, romfs_base, romfs_size;
static uint32_t file_read(uint64_t off, uint32_t len, uint32_t dst) {
    if (off >= romfs_size) return 0;
    if (off + len > romfs_size) len = (uint32_t)(romfs_size - off);
    _fseeki64(cxi, romfs_base + off, SEEK_SET);
    std::vector<uint8_t> b(len); size_t n = fread(b.data(), 1, len, cxi);
    memcpy(M + dst, b.data(), n); return (uint32_t)n;
}

// ---------------------------------------------------------------- services
static uint32_t gsp_event = 0, gsp_shmem = 0, gsp_shaddr = 0, hid_shmem = 0, hid_shaddr = 0, dsp_sem_event = 0, dsp_pipe_event = 0, cecd_info_event = 0;
static std::vector<uint8_t> dsp_audio_pipe;
static uint32_t gpu_regs[0x420000 / 4]{};
static uint32_t pica_regs[0x10000]{};
static uint32_t pica_shader_code[512]{};
static uint32_t pica_shader_code_index = 0;
static uint32_t pica_swizzle_data[128]{};
static uint32_t pica_swizzle_index = 0;
static float pica_uniforms[96][4]{};
// Geometry shader unit (point sprites of the particle effects): registers 0x280-0x2AD mirror 0x2B0-0x2DD.
// Unless reg 0x244 bit 0 is set, whatever is uploaded to the vertex shader units goes to this one as well.
static struct PicaGs {
    uint32_t code[4096], swizzle[128]; float uniforms[96][4];
    uint32_t code_index, swizzle_index, uniform_index, uniform_f32, uniform_words[4], uniform_count;
} pica_gs{};
static float pica_f24(uint32_t b);
static void pica_gs_write(uint32_t r, uint32_t v) {          // r = 0x280-0x2AD
    PicaGs& g = pica_gs;
    if (r == 0x29B) g.code_index = v & 0xFFF;
    else if (r >= 0x29C && r <= 0x2A3) g.code[g.code_index++ & 0xFFF] = v;
    else if (r == 0x2A5) g.swizzle_index = v & 0x7F;
    else if (r >= 0x2A6 && r <= 0x2AD) g.swizzle[g.swizzle_index++ & 0x7F] = v;
    else if (r == 0x290) { g.uniform_index = v & 0x7F; g.uniform_count = 0; g.uniform_f32 = v >> 31; }
    else if (r >= 0x291 && r <= 0x298) {
        uint32_t* w = g.uniform_words; w[g.uniform_count++] = v;
        if (g.uniform_count < (g.uniform_f32 ? 4u : 3u)) return;
        float f[4];
        if (g.uniform_f32) for (int k = 0; k < 4; ++k) memcpy(&f[3 - k], &w[k], 4);
        else { f[3] = pica_f24(w[0] >> 8); f[2] = pica_f24(((w[0] & 0xFF) << 16) | (w[1] >> 16)); f[1] = pica_f24(((w[1] & 0xFFFF) << 8) | (w[2] >> 24)); f[0] = pica_f24(w[2] & 0xFFFFFF); }
        if (g.uniform_index < 96) memcpy(g.uniforms[g.uniform_index], f, 16);
        g.uniform_index++; g.uniform_count = 0;
    }
}
static float pica_fixed_attr[16][4]{};        // fixed vertex attributes (reg 0x232 index, 0x233-0x235 packed float24 w,z,y,x)
static uint32_t pica_fixed_index = 0, pica_fixed_words[3], pica_fixed_count = 0;
static float pica_f24(uint32_t b) {
    b &= 0xFFFFFF; if (!(b & 0x7FFFFF)) return (b & 0x800000) ? -0.0f : 0.0f;
    uint32_t s = (b >> 23) & 1, e = (b >> 16) & 0x7F, m = b & 0xFFFF, bits = (s << 31) | ((e - 63 + 127) << 23) | (m << 7);
    float f; memcpy(&f, &bits, 4); return f;
}
static uint32_t pica_uniform_index = 0;
static uint32_t pica_uniform_words[4]{};
static unsigned pica_uniform_word_count = 0;
static uint32_t pica_uniform_f32 = 0;
static HWND display_hwnd = nullptr;
static bool host_running = true;
static uint32_t hid_previous = 0, hid_index = 0, hid_last_keys = 0;
static std::vector<uint32_t> display_pixels(400 * 480);
static bool gl_presented = false;
static std::vector<uint32_t> hires_pixels; static int hires_scale = 1;      // window image when the internal resolution is above 1x (400S x 480S)
static bool gx_range(uint32_t a, uint32_t n);

static float cam_yaw = 0, cam_pitch = 0;
static float cam_target_yaw = 0, cam_target_pitch = 0; static bool cam_mouse_used = false;   // mouse moves the target; the device follows at a human speed                 // virtual camera direction in degrees (turned by right-drag)
static bool cam_dragging = false; static int cam_last_x = 0, cam_last_y = 0;
static bool touch_down = false; static int touch_x = 0, touch_y = 0;      // bottom-screen touch from the left mouse button
static void touch_from_window(HWND w, LPARAM lp) {
    RECT r; GetClientRect(w, &r); if (r.right <= 0 || r.bottom <= 0) return;
    int sx = (short)LOWORD(lp) * 400 / r.right, sy = (short)HIWORD(lp) * 480 / r.bottom;   // position inside the 400x480 frame
    touch_x = std::clamp(sx - 40, 0, 319); touch_y = std::clamp(sy - 240, 0, 239);
    touch_down = sy >= 240;
}
static LRESULT CALLBACK display_proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_LBUTTONDOWN) { SetCapture(w); touch_from_window(w, lp); return 0; }
    if (m == WM_LBUTTONUP) { touch_down = false; if (!cam_dragging) ReleaseCapture(); return 0; }
    if (m == WM_MOUSEMOVE && (wp & MK_LBUTTON)) touch_from_window(w, lp);
    // right mouse button + drag = turn the virtual camera
    if (m == WM_RBUTTONDOWN) { cam_dragging = true; cam_last_x = (short)LOWORD(lp); cam_last_y = (short)HIWORD(lp); SetCapture(w); return 0; }
    if (m == WM_RBUTTONUP) { cam_dragging = false; ReleaseCapture(); return 0; }
    if (m == WM_MOUSEMOVE && cam_dragging) {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        if (!cam_mouse_used) { cam_mouse_used = true; cam_target_yaw = cam_yaw; cam_target_pitch = cam_pitch; }
        cam_target_yaw += (x - cam_last_x) * 0.25f; cam_target_pitch = std::clamp(cam_target_pitch + (cam_last_y - y) * 0.25f, -60.0f, 80.0f);
        cam_last_x = x; cam_last_y = y; return 0;
    }
    if (m == WM_INITMENUPOPUP) { denpa_import_menu_opening(); warp_menu_opening((HMENU)wp); }
    if (m == WM_COMMAND && options_on_command(w, wp)) return 0;
    if ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN) && !(lp & (1 << 30)) && options_on_key(w, m, wp)) return 0;
    if (m == WM_CLOSE) { host_running = false; DestroyWindow(w); display_hwnd = nullptr; return 0; }
    if (m == WM_PAINT) {
        PAINTSTRUCT ps; HDC dc = BeginPaint(w, &ps);
        if (gl_presented) { EndPaint(w, &ps); return 0; }          // the GPU draws the window
        RECT r; GetClientRect(w, &r);
        const int S = hires_scale > 1 && hires_pixels.size() == (size_t)400 * 480 * hires_scale * hires_scale ? hires_scale : 1;
        const std::vector<uint32_t>& img = S > 1 ? hires_pixels : display_pixels;
        BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = 400 * S;
        bi.bmiHeader.biHeight = -480 * S; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        SetStretchBltMode(dc, S > 1 ? HALFTONE : COLORONCOLOR); SetBrushOrgEx(dc, 0, 0, nullptr);       // downscaling a large image: average, do not drop pixels
        StretchDIBits(dc, 0, 0, r.right, r.bottom, 0, 0, 400 * S, 480 * S, img.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
        EndPaint(w, &ps); return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}
static void display_init() {
    WNDCLASSEXW wc{}; wc.cbSize = sizeof(wc); wc.lpfnWndProc = display_proc;
    wc.hInstance = GetModuleHandleW(nullptr); wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.lpszClassName = L"DenpaNativeWindow";
    RegisterClassExW(&wc);
    RECT r{0,0,800,960}; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, TRUE);
    display_hwnd = CreateWindowExW(0, wc.lpszClassName, L"Denpa Men PC Port", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, r.right-r.left, r.bottom-r.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (display_hwnd) options_attach_menu(display_hwnd);
    if (display_hwnd && !getenv("DENPA_HEADLESS")) { ShowWindow(display_hwnd, SW_SHOW); UpdateWindow(display_hwnd); }
}
// Fast-forward: held key (game window focused) runs without frame pacing.
bool cheats_mem_ok(uint32_t a, uint32_t n) { return n && (uint64_t)a + n <= 0x100000000ull && page_committed[a >> 12] && page_committed[(a + n - 1) >> 12]; }
static bool fast_forward_active() {
    static bool forced = getenv("DENPA_FAST") != nullptr;
    if (forced) return true;
    static int ff_from = -1, ff_to = -1; static bool ff_parsed = false;   // testing: DENPA_FF_RANGE=<from>:<to> vblanks
    if (!ff_parsed) { ff_parsed = true; if (const char* e = getenv("DENPA_FF_RANGE")) sscanf(e, "%d:%d", &ff_from, &ff_to); }
    if (ff_from >= 0 && (int)vblanks >= ff_from && (int)vblanks < ff_to) return true;
    const int vk = g_opt.hotkey[HK_FAST_FORWARD];
    return vk && display_hwnd && GetForegroundWindow() == display_hwnd && (GetAsyncKeyState(vk) & 0x8000);
}
static ULONGLONG title_status_until = 0;
static void show_status(const std::wstring& text) {
    if (!display_hwnd) return;
    SetWindowTextW(display_hwnd, (L"Denpa Men PC Port - " + text).c_str()); title_status_until = GetTickCount64() + 2500;
}
static void title_tick() {
    if (title_status_until && GetTickCount64() > title_status_until) { title_status_until = 0; if (display_hwnd) SetWindowTextW(display_hwnd, L"Denpa Men PC Port"); }
}
static void host_update_input() {
    static const bool headless = getenv("DENPA_HEADLESS") != nullptr;
    static const bool scripted = getenv("DENPA_INPUT") || getenv("DENPA_TOUCH") || getenv("DENPA_CAM_SWEEP");
    const bool focused = display_hwnd && GetForegroundWindow() == display_hwnd;
    if (!display_hwnd || (!headless && !focused && !scripted)) return;
    uint32_t keys = 0;
    if (!headless && focused) {
        for (int i = 0; i < PAD_COUNT; ++i) if (g_opt.pad[i] && (GetAsyncKeyState(g_opt.pad[i]) & 0x8000)) keys |= 1u << i;
    }
    if (GetTickCount64() < auto_press_until) keys |= 1u << 0;
    // scripted input for headless testing: DENPA_INPUT="700:A,900:DOWN,960:A" holds each button for 8 vblanks
    static std::vector<std::pair<unsigned, uint32_t>> script; static bool parsed = false;
    if (!parsed) {
        parsed = true;
        if (const char* s = getenv("DENPA_INPUT")) {
            static const char* names[12] = {"A", "B", "SELECT", "START", "RIGHT", "LEFT", "UP", "DOWN", "R", "L", "X", "Y"};
            std::string all = s; size_t p = 0;
            while (p < all.size()) {
                size_t q = all.find(',', p); if (q == std::string::npos) q = all.size();
                std::string tok = all.substr(p, q - p); size_t c = tok.find(':');
                if (c != std::string::npos) for (int b = 0; b < 12; ++b) if (tok.substr(c + 1) == names[b]) script.push_back({(unsigned)atoi(tok.c_str()), 1u << b});
                p = q + 1;
            }
        }
    }
    for (auto& e : script) if (vblanks >= e.first && vblanks < e.first + 8) keys |= e.second;
    // headless testing: DENPA_TOUCH="800:160:120,..." touches (x,y) of the bottom screen for 8 vblanks from that vblank;
    // DENPA_CAM_SWEEP="1500" turns the virtual camera continuously from that vblank on
    if (const char* ts = getenv("DENPA_TOUCH")) {
        std::string all = ts; size_t p = 0;
        while (p < all.size()) {
            size_t q = all.find(',', p); if (q == std::string::npos) q = all.size();
            unsigned v = 0, x = 0, y = 0; if (sscanf(all.substr(p, q - p).c_str(), "%u:%u:%u", &v, &x, &y) == 3 && vblanks >= v && vblanks < v + 8) { touch_down = true; touch_x = x; touch_y = y; }
            else if (vblanks == v + 8) touch_down = false;
            p = q + 1;
        }
    }
    if (const char* sw = getenv("DENPA_CAM_SWEEP")) if (vblanks >= (unsigned)atoi(sw) && vblanks < (getenv("DENPA_CAM_SWEEP_UNTIL") ? (unsigned)atoi(getenv("DENPA_CAM_SWEEP_UNTIL")) : ~0u)) {
        static const float step = getenv("DENPA_SWEEP_STEP") ? (float)atof(getenv("DENPA_SWEEP_STEP")) : 1.0f, amp = getenv("DENPA_SWEEP_PITCH") ? (float)atof(getenv("DENPA_SWEEP_PITCH")) : 10.0f;
        cam_yaw += step; cam_pitch = amp * std::sin(vblanks * 0.02f);
    }
    if (getenv("DENPA_AUTOAIM")) {      // test autopilot: look for the Denpa Man's body colour on the top screen and centre him
        static int centred = 0; double sx = 0, sy = 0; int n = 0;
        for (int y = 0; y < 240; ++y) for (int x = 0; x < 400; ++x) {
            uint32_t p = display_pixels[y * 400 + x]; int r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
            if (r < 85 && g >= 160 && g <= 200 && b >= 200 && b - r > 120) { sx += x; sy += y; ++n; }
        }
        if (n >= 60) {
            float ex = (float)(sx / n - 200.0) / 400.0f * 64.0f, ey = (float)(120.0 - sy / n) / 240.0f * 38.4f;
            cam_yaw += std::clamp(ex * 0.25f, -2.0f, 2.0f); cam_pitch = std::clamp(cam_pitch + std::clamp(ey * 0.25f, -2.0f, 2.0f), -60.0f, 80.0f);
            if (fabsf(ex) < 3 && fabsf(ey) < 3) { if (++centred == 30) printf("[autoaim] Denpa Man centred at vblank %u (%d px)\n", vblanks, n); } else centred = 0;
        } else { centred = 0; static const float spin = getenv("DENPA_AUTOAIM_SPIN") ? (float)atof(getenv("DENPA_AUTOAIM_SPIN")) : -0.6f; cam_yaw += spin; cam_pitch += (8.0f - cam_pitch) * 0.02f; }
    }
    if (cam_mouse_used) {                                            // follow the mouse target: exponential smoothing, at most 6 degrees per vblank
        auto follow = [](float& v, float target) { float d = (target - v) * 0.3f; d = std::clamp(d, -6.0f, 6.0f); if (fabsf(target - v) < 0.02f) d = target - v; v += d; };
        follow(cam_yaw, cam_target_yaw); follow(cam_pitch, cam_target_pitch);
    }
    if (touch_down) keys |= 1u << 20;                              // KEY_TOUCH
    if (hid_shaddr) {
        // Touch screen (0xA8): header 0x20, 8 entries of {x u16, y u16, valid u8, pad}
        static uint32_t touch_index = 0; uint32_t ti = touch_index++ & 7;
        ST32(hid_shaddr + 0xA8 + 0x10, ti);
        { uint32_t te = hid_shaddr + 0xA8 + 0x20 + ti * 8; ST16(te, (uint16_t)touch_x); ST16(te + 2, (uint16_t)touch_y); ST32(te + 4, touch_down ? 1 : 0); }
        // Accelerometer (0x108) and gyroscope (0x158): header 0x20, 8 entries of 3 x s16. The virtual camera's
        // right-drag turns the "device": gravity follows the pitch and the gyro reports the turn rate.
        static float last_yaw = 0, last_pitch = 0;
        float yaw_rate = (cam_yaw - last_yaw) * 60.0f, pitch_rate = (cam_pitch - last_pitch) * 60.0f; last_yaw = cam_yaw; last_pitch = cam_pitch;
        const float pitch_rad = cam_pitch * 0.0174533f;
        // 3DS motion axes: x to the right, y out of the back (where the outer camera looks), z up along the screen.
        // Lying flat the accelerometer reads (0, -512, 0) (Citra's rest value: it reports the reaction to gravity).
        // Held upright and tilted up by theta: the reaction (world up) is (0, sin, cos) in device axes; turning about
        // world up is a rotation about that same vector, and tilting up is a positive rotation about x.
        // The game's camera code uses the gyro's x (pitch) and z (yaw) angles and ignores y.
        static const float yaw_sign = getenv("DENPA_GYRO_YAWSIGN") ? (float)atof(getenv("DENPA_GYRO_YAWSIGN")) : -1.0f;
        static const float pitch_sign = getenv("DENPA_GYRO_PITCHSIGN") ? (float)atof(getenv("DENPA_GYRO_PITCHSIGN")) : -1.0f;   // measured: +1 moved the Denpa Man the wrong way
        const float sp = std::sin(pitch_rad), cp = std::cos(pitch_rad);
        int16_t acc[3] = {0, (int16_t)(512 * sp), (int16_t)(512 * cp)};
        auto clamp_raw = [](float v) { return (int16_t)std::clamp(v * 14.375f, -32000.0f, 32000.0f); };
        int16_t gyro[3] = {clamp_raw(pitch_sign * pitch_rate), clamp_raw(yaw_sign * yaw_rate * sp), clamp_raw(yaw_sign * yaw_rate * cp)};
        {   // Sensor noise, as on hardware. Perfectly clean data makes a steady turn look like gyro drift: the SDK's
            // zero-drift correction then learns the turn as bias, cancels it, and swings the view back when it stops.
            // (applied per sample in the ring writer below)
        }
        // Only while turning: at rest the data stays clean, so the view does not jitter or wander.
        static const float noise_level = getenv("DENPA_GYRO_NOISE") ? (float)atof(getenv("DENPA_GYRO_NOISE")) : 200.0f;
        const float motion_noise = (abs(gyro[0]) + abs(gyro[1]) + abs(gyro[2]) > 7) ? noise_level : 0.0f;
        static uint32_t noise_seed = 12345;
        auto noise_rnd = [&]() { noise_seed = noise_seed * 1664525u + 1013904223u; return (float)((noise_seed >> 8) & 0xFFFF) / 32768.0f - 1.0f; };
        if (getenv("DENPA_SHAKE")) { for (int k = 0; k < 3; ++k) { acc[k] += (int16_t)((rand() % 801) - 400); gyro[k] += (int16_t)((rand() % 6001) - 3000); } }   // test: shaking device
        {   // Rings as the HID module writes them: the accelerometer has 8 entries sampled at ~104 Hz, the gyroscope 32
            // entries at ~101 Hz. The header ticks (current, previous) change only when the index wraps to 0; the SDK
            // derives the sample period from them. Each ring also has a "raw" entry at +0x18.
            struct Ring { uint32_t base, entries; double hz; double due; uint32_t index; };
            static Ring rings[2] = {{0x108, 8, 104.0, 0, 7}, {0x158, 32, 101.0, 0, 31}};
            const double t = (double)now_ns * 1e-9; const uint64_t tick = (uint64_t)((double)now_ns * 0.268111856);
            for (int r = 0; r < 2; ++r) {
                Ring& g = rings[r]; const int16_t* v = r == 0 ? acc : gyro;
                if (g.due == 0) g.due = t;
                for (int guard = 0; g.due <= t && guard < 16; ++guard, g.due += 1.0 / g.hz) {
                    g.index = (g.index + 1) % g.entries;
                    if (g.index == 0) {
                        ST32(hid_shaddr + g.base + 8, LD32(hid_shaddr + g.base)); ST32(hid_shaddr + g.base + 12, LD32(hid_shaddr + g.base + 4));
                        ST32(hid_shaddr + g.base, (uint32_t)tick); ST32(hid_shaddr + g.base + 4, (uint32_t)(tick >> 32));
                    }
                    for (int k = 0; k < 3; ++k) {
                        float nv = v[k] + noise_rnd() * motion_noise * (r == 0 ? 0.05f : 1.0f);
                        ST16(hid_shaddr + g.base + 0x20 + g.index * 6 + k * 2, (uint16_t)(int16_t)std::clamp(nv, -32000.0f, 32000.0f));
                    }
                    ST32(hid_shaddr + g.base + 0x10, g.index);
                }
                if (g.due <= t) g.due = t;              // fell far behind (paused): do not burst
            }
            // raw entries (Citra's hardware-measured relation for the accelerometer)
            ST16(hid_shaddr + 0x108 + 0x18, (uint16_t)(-2 * acc[0])); ST16(hid_shaddr + 0x108 + 0x1A, (uint16_t)(-2 * acc[2])); ST16(hid_shaddr + 0x108 + 0x1C, (uint16_t)(2 * acc[1]));
            for (int k = 0; k < 3; ++k) ST16(hid_shaddr + 0x158 + 0x18 + k * 2, (uint16_t)gyro[k]);
        }
        uint32_t idx = hid_index++ & 7, e = hid_shaddr + 0x28 + idx * 0x10;
        ST32(hid_shaddr + 0x10, idx); ST32(hid_shaddr + 0x1C, keys); hid_last_keys = keys;
        ST32(e, keys); ST32(e + 4, keys & ~hid_previous); ST32(e + 8, hid_previous & ~keys); ST32(e + 12, 0);
        hid_previous = keys;
    }
}
static volatile bool g_gfx_pending = false;
static void apply_graphics_now() {
    int scale = g_opt.res_scale; if (const char* e = getenv("DENPA_SCALE")) scale = std::max(1, std::min(5, atoi(e)));
    int filt = g_opt.tex_filter; if (const char* e = getenv("DENPA_FILTER")) filt = std::max(0, std::min(2, atoi(e)));
    pica_gl_set_filter(filt); pica_gl_set_scale(scale);
    int fps = g_opt.fps60; if (const char* e = getenv("DENPA_FPS60")) fps = atoi(e);
    g_fps60 = fps != 0; g_gfx_pending = false;
    if (!g_fps60 && g_fps_obj && page_committed[g_fps_obj >> 12] && LD32(g_fps_obj + 0x114) == 0x3c888889 && LD8(g_fps_obj + 0x11a) == 30) LD32(g_fps_obj + 0x114) = 0x3d088889;   // option switched off: back to 1/30
}
static void apply_graphics_options() { g_gfx_pending = true; }      // from the menu: applied by the emulation thread at the next vblank (it owns the GL context)
static void display_update() {
    auto draw = [&](uint32_t phys, uint32_t xoff, uint32_t yoff, uint32_t w, uint32_t h) {
        // LCD registers contain physical addresses. VRAM's process-visible alias starts at 0x1F000000.
        // FCRAM (0x20000000+) is visible to the title as the linear heap at 0x14000000.
        uint32_t va = phys >= 0x18000000 && phys < 0x18600000 ? 0x1F000000 + phys - 0x18000000
                    : phys >= 0x20000000 && phys < 0x28000000 ? 0x14000000 + phys - 0x20000000 : phys;
        if (!gx_range(va, w * h * 3)) { static int warned = 0; if (warned++ < 4) printf("display: framebuffer %08x not mapped\n", phys); return; }
        for (uint32_t y = 0; y < h; ++y) for (uint32_t x = 0; x < w; ++x) {
            // The LCD framebuffer is stored sideways: 240 rows of 400 pixels on top,
            // and 240 rows of 320 pixels on the bottom.
            uint8_t* p = M + va + (x * h + (h - 1 - y)) * 3;   // each LCD column is stored bottom-to-top
            display_pixels[(y + yoff) * 400 + x + xoff] = 0xFF000000u | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
        }
    };
    std::fill(display_pixels.begin(), display_pixels.end(), 0xFF101018u);
    draw(gpu_regs[0x00400468/4], 0, 0, 400, 240);
    draw(gpu_regs[0x00400568/4], 40, 240, 320, 240);
    const int S = pica_gl_ready() ? pica_gl_scale() : 1;
    gl_presented = false;
    if (S > 1 && display_hwnd && !getenv("DENPA_HEADLESS") && !getenv("DENPA_DUMP_FRAME")) {      // normal play: the GPU shows the picture, nothing is read back
        auto to_va = [](uint32_t phys) { return phys >= 0x18000000 && phys < 0x18600000 ? 0x1F000000 + phys - 0x18000000 : phys >= 0x20000000 && phys < 0x28000000 ? 0x14000000 + phys - 0x20000000 : phys; };
        gl_presented = pica_gl_present(display_hwnd, to_va(gpu_regs[0x00400468/4]), to_va(gpu_regs[0x00400568/4]));
    }
    if (S > 1 && !gl_presented) {                                                   // compose the window image at S times the size
        const size_t HW = 400u * S, HH = 480u * S;
        hires_pixels.assign(HW * HH, 0xFF101018u);
        auto to_va = [](uint32_t phys) { return phys >= 0x18000000 && phys < 0x18600000 ? 0x1F000000 + phys - 0x18000000 : phys >= 0x20000000 && phys < 0x28000000 ? 0x14000000 + phys - 0x20000000 : phys; };
        auto screen = [&](uint32_t reg, uint32_t xoff, uint32_t yoff, uint32_t w) {
            uint32_t* dst = &hires_pixels[((size_t)yoff * S) * HW + (size_t)xoff * S];
            if (pica_gl_read_screen(to_va(gpu_regs[reg / 4]), w, dst, HW)) return;
            for (uint32_t y = 0; y < 240u * S; ++y) for (uint32_t x = 0; x < w * (uint32_t)S; ++x) dst[(size_t)y * HW + x] = display_pixels[(size_t)(y / S + yoff) * 400 + x / S + xoff];   // no high-resolution copy: enlarge the native pixels
        };
        screen(0x00400468, 0, 0, 400); screen(0x00400568, 40, 240, 320);
        hires_scale = S;
    } else hires_scale = 1;
    // DENPA_DUMP_FRAME=<path.bmp>, DENPA_DUMP_VBLANK=<n>[,<n>...]: every listed vblank is written as <path>_<n>.bmp (a single one as <path>)
    static std::vector<unsigned> dump_at; static bool dump_parsed = false; static size_t dump_next = 0; static bool dumped = false;
    const char* dump_path = getenv("DENPA_DUMP_FRAME");
    if (!dump_parsed) {
        dump_parsed = true;
        const char* v = getenv("DENPA_DUMP_VBLANK");
        if (v) { for (const char* p = v; *p; ) { dump_at.push_back((unsigned)atoi(p)); while (*p && *p != ',') ++p; if (*p) ++p; } }
        else dump_at.push_back(getenv("DENPA_EARLY_DUMP") ? 35 : 60);
    }
    if (dump_path && dump_next < dump_at.size() && vblanks >= dump_at[dump_next]) {
        std::string path = dump_path;
        if (dump_at.size() > 1) { size_t dot = path.rfind('.'); path = path.substr(0, dot) + fmt("_%u", dump_at[dump_next]) + (dot == std::string::npos ? "" : path.substr(dot)); }
        dump_next++; dumped = false;
        FILE* f = fopen(path.c_str(), "wb");
        if (f) {
            BITMAPFILEHEADER fh{}; BITMAPINFOHEADER bi{};
            fh.bfType = 0x4D42; fh.bfOffBits = sizeof(fh) + sizeof(bi);
            fh.bfSize = fh.bfOffBits + (DWORD)(display_pixels.size() * sizeof(uint32_t));
            const bool hi = hires_scale > 1 && getenv("DENPA_DUMP_HIRES");
            const std::vector<uint32_t>& dimg = hi ? hires_pixels : display_pixels;
            fh.bfSize = fh.bfOffBits + (DWORD)(dimg.size() * sizeof(uint32_t));
            bi.biSize = sizeof(bi); bi.biWidth = hi ? 400 * hires_scale : 400; bi.biHeight = hi ? -480 * hires_scale : -480;
            bi.biPlanes = 1; bi.biBitCount = 32; bi.biCompression = BI_RGB;
            fwrite(&fh, sizeof(fh), 1, f); fwrite(&bi, sizeof(bi), 1, f);
            fwrite(dimg.data(), sizeof(uint32_t), dimg.size(), f); fclose(f);
            dumped = true;
            uint32_t top = gpu_regs[0x00400468/4], va = top >= 0x18000000 && top < 0x18600000 ? 0x1F000000 + top - 0x18000000 : top;
            trace_once(fmt("LCD dump %s top %08x mapped %08x first bytes %02x %02x %02x", dump_path, top, va,
                gx_range(va, 3) ? LD8(va) : 0, gx_range(va, 3) ? LD8(va+1) : 0, gx_range(va, 3) ? LD8(va+2) : 0));
        }
    }
    if (display_hwnd) InvalidateRect(display_hwnd, nullptr, FALSE);
}

static uint32_t gx_mem(uint32_t a) {
    // The title's heap and VRAM addresses are already in the guest's 4 GB map.
    return a;
}
static bool gx_range(uint32_t a, uint32_t n) {
    if (!n || a >= 0x100000000ull || n > 0x100000000ull - a) return false;
    uint64_t first = a >> 12, last = ((uint64_t)a + n - 1) >> 12;     // every page of the range must be committed
    for (uint64_t p = first; p <= last; ++p) if (!page_committed[p]) return false;
    return true;
}
static void gx_interrupt(uint8_t id) {
    if (!gsp_shaddr) return;
    uint32_t q = gsp_shaddr;
    uint8_t at = LD8(q), count = LD8(q + 1);
    if (count < 0x34) { LD8(q + 0xC + (at + count) % 0x34) = id; LD8(q + 1) = count + 1; }
    signal_event(gsp_event);
}
static void gx_update_framebuffer(uint32_t off, uint32_t reg) {
    uint32_t base = gsp_shaddr + off;
    if (!gsp_shaddr || !LD8(base + 1)) return;
    uint32_t entry = base + 4 + (LD8(base) & 1) * 0x1C;
    // FrameBufferInfo: active_fb (which of the LCD's two buffer slots), address_left, address_right (3D right eye), stride, format
    uint32_t active = LD32(entry), left = LD32(entry + 4), right = LD32(entry + 8);
    gpu_regs[(reg + (active & 1 ? 0x6C : 0x68)) / 4] = left;
    gpu_regs[(reg + (active & 1 ? 0x98 : 0x94)) / 4] = right;
    gpu_regs[(reg + 0x78) / 4] = active & 1;                       // buffer select
    gpu_regs[(reg + 0x68) / 4] = left;                             // the display code reads slot 0: keep it on the shown buffer
    gpu_regs[(reg + 0x74) / 4] = (LD32(entry + 12) & 0xFFFF) | ((LD32(entry + 16) & 7) << 16);
    LD8(base + 1) = 0;
}

static uint32_t pica_phys_to_va(uint32_t p) {
    if (p >= 0x20000000 && p < 0x28000000) return 0x14000000 + p - 0x20000000;
    if (p >= 0x18000000 && p < 0x18600000) return 0x1F000000 + p - 0x18000000;
    return p;
}
static uint32_t pica_tiled_pixel(uint32_t x, uint32_t y, uint32_t width, bool block32) {
    static uint16_t spread[32]; static bool init = false;          // bit i of the input -> bit 2i of the output
    if (!init) { for (uint32_t v = 0; v < 32; ++v) { uint32_t s = 0; for (uint32_t b = 0; b < 5; ++b) s |= ((v >> b) & 1) << (b * 2); spread[v] = (uint16_t)s; } init = true; }
    uint32_t shift = block32 ? 5 : 3, mask = (1u << shift) - 1;
    uint32_t tiles_per_row = (width + mask) >> shift;
    uint32_t tile = (((y >> shift) * tiles_per_row + (x >> shift)) << (shift * 2));
    return tile + (spread[x & mask] | (spread[y & mask] << 1));
}
static float pica_read_float(uint32_t a) { float f = 0; if (gx_range(a, 4)) memcpy(&f, M + a, 4); return f; }
static bool pica_run_vertex(uint32_t vertex, float output[16][4], float input_copy[16][4] = nullptr) {
    float input[16][4]{};
    float temp[16][4]{};
    uint32_t base_phys = (pica_regs[0x200] & 0x1FFFFFFF) * 8;
    uint32_t base = pica_phys_to_va(base_phys);
    uint32_t attrs = ((pica_regs[0x202] >> 28) & 15) + 1;
    if (attrs > 16) attrs = 16;
    uint32_t perm[16]{};
    for (unsigned a = 0; a < 8; ++a) perm[a] = (pica_regs[0x2BB] >> (a * 4)) & 15;
    for (unsigned a = 8; a < 16; ++a) perm[a] = (pica_regs[0x2BC] >> ((a - 8) * 4)) & 15;
    for (uint32_t a = 0; a < attrs; ++a) {
        uint32_t input_reg = perm[a];
        if (input_reg >= 16) continue;
        uint32_t f = (pica_regs[0x201] >> (a * 4)) & 15;
        unsigned type = f & 3, components = ((f >> 2) & 3) + 1;
        unsigned component_bytes = (type == 0 || type == 1) ? 1 : (type == 2 ? 2 : 4);
        uint32_t stride = (pica_regs[0x205 + a * 3] >> 16) & 0xFF;
        uint32_t address = pica_phys_to_va(base_phys + pica_regs[0x203 + a * 3] + vertex * stride);
        if (!stride || !gx_range(address, components * component_bytes)) continue;
        input[input_reg][3] = 1.0f;
        for (unsigned c = 0; c < components; ++c) {
            uint32_t at = address + c * component_bytes;
            if (type == 3) input[input_reg][c] = pica_read_float(at);
            else if (type == 2) input[input_reg][c] = (int16_t)LD16(at) / 32768.0f;
            else if (type == 1) input[input_reg][c] = LD8(at) / 255.0f;
            else input[input_reg][c] = (int8_t)LD8(at) / 127.0f;
        }
    }
    if (input_copy) memcpy(input_copy, input, sizeof input);
    for (unsigned i = 0; i < 16; ++i) for (unsigned c = 0; c < 4; ++c) output[i][c] = 0.0f;
    uint32_t pc = pica_regs[0x2BA] & 0xFFFF;
    for (unsigned step = 0; step < 128 && pc < 512; ++step, ++pc) {
        uint32_t ins = pica_shader_code[pc];
        unsigned op = ins >> 26;
        if (op == 34) return true; // END
        unsigned dst = (ins >> 21) & 31, src1id = (ins >> 12) & 127, src2id = (ins >> 7) & 31;
        uint32_t desc = pica_swizzle_data[ins & 127];
        float a[4]{}, b[4]{};
        auto source = [&](unsigned id, float v[4]) {
            const float* q = id < 16 ? input[id] : id < 32 ? temp[id - 16] : pica_uniforms[id - 32];
            unsigned selectors = (desc >> 5) & 255;
            bool negate = (desc >> 4) & 1;
            for (unsigned c = 0; c < 4; ++c) {
                unsigned component = (selectors >> ((3 - c) * 2)) & 3;
                v[c] = q[component] * (negate ? -1.0f : 1.0f);
            }
        };
        source(src1id, a);
        if (op == 0 || op == 1 || op == 2 || op == 3 || op == 8 || op == 9 || op == 10 || op == 11) {
            const float* q = src2id < 16 ? input[src2id] : temp[src2id - 16];
            unsigned selectors = (desc >> 14) & 255;
            bool negate = (desc >> 13) & 1;
            for (unsigned c = 0; c < 4; ++c) {
                unsigned component = (selectors >> ((3 - c) * 2)) & 3;
                b[c] = q[component] * (negate ? -1.0f : 1.0f);
            }
        }
        float result[4]{};
        switch (op) {
        case 0: for (int c=0;c<4;c++) result[c]=a[c]+b[c]; break; // ADD
        case 1: { float d=0; for (int c=0;c<3;c++) d+=a[c]*b[c]; for (float& v:result) v=d; break; } // DP3
        case 2: { float d=0; for (int c=0;c<4;c++) d+=a[c]*b[c]; for (float& v:result) v=d; break; } // DP4
        case 3: { float d=b[3]; for (int c=0;c<3;c++) d+=a[c]*b[c]; for (float& v:result) v=d; break; } // DPH
        case 8: for (int c=0;c<4;c++) result[c]=a[c]*b[c]; break; // MUL
        case 19: memcpy(result, a, sizeof result); break; // MOV
        default:
            static std::set<unsigned> unknown_ops;
            if (unknown_ops.insert(op).second) trace_once(fmt("PICA software vertex shader opcode %u not yet implemented", op));
            continue;
        }
        float* dest = dst < 16 ? output[dst] : temp[dst - 16];
        unsigned mask = desc & 15;
        for (unsigned c = 0; c < 4; ++c) if (mask & (1u << (3 - c))) dest[c] = result[c];
    }
    return false;
}
static void pica_draw_software() {
    uint32_t count = pica_regs[0x228];
    uint32_t width = pica_regs[0x11E] & 0x7FF;
    uint32_t height = ((pica_regs[0x11E] >> 12) & 0x3FF) + 1;
    uint32_t target = pica_phys_to_va((pica_regs[0x11D] & 0x0FFFFFFF) * 8);
    static unsigned draw_diagnostics = 0;
    unsigned diagnostic_id = draw_diagnostics++;
    if (getenv("DENPA_DUMP_PICA") && diagnostic_id < 12) {
        printf("PICA software draw #%u target=%08x size=%ux%u count=%u index=%08x fmt=%08x\n", diagnostic_id,
            target,width,height,count,pica_regs[0x227],pica_regs[0x117]); fflush(stdout);
    }
    if (!count || count > 0x10000 || !width || !height || width > 2048 || height > 2048 || !gx_range(target, width * height * 4)) return;
    std::vector<std::array<float, 10>> verts;
    verts.reserve(count);
    uint32_t base_phys = (pica_regs[0x200] & 0x1FFFFFFF) * 8;
    uint32_t index_va = pica_phys_to_va(base_phys + (pica_regs[0x227] & 0x0FFFFFFF));
    if (!gx_range(index_va, count * ((pica_regs[0x227] >> 31) ? 2u : 1u))) return;
    static bool first_output_logged = false;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t index = (pica_regs[0x227] >> 31) ? LD16(index_va + i * 2) : LD8(index_va + i);
        float out[16][4]{}, in[16][4]{};
        pica_run_vertex(index, out, in);
        if (getenv("DENPA_DUMP_PICA") && diagnostic_id == 0 && i == 0) {
            printf("PICA first vertex payload: i0 %.6f %.6f %.6f %.6f i1 %.6f %.6f %.6f %.6f o0 %.6f %.6f %.6f %.6f o1 %.6f %.6f %.6f %.6f\n",
                in[0][0],in[0][1],in[0][2],in[0][3],in[1][0],in[1][1],in[1][2],in[1][3],
                out[0][0],out[0][1],out[0][2],out[0][3],out[1][0],out[1][1],out[1][2],out[1][3]); fflush(stdout);
        }
        float w = out[0][3]; if (std::abs(w) < 0.00001f) w = 1.0f;
        float x = (out[0][0] / w + 1.0f) * width * 0.5f;
        float y = (1.0f - out[0][1] / w) * height * 0.5f;
        verts.push_back({x, y, out[0][2] / w, out[1][0], out[1][1], w,
            in[0][0], in[0][1], out[1][2], out[1][3]});
        if (!first_output_logged && i < 6)
            trace_once(fmt("PICA software vertex %u -> clip %.4f %.4f %.4f %.4f screen %.2f %.2f uv %.4f %.4f", index,
                out[0][0],out[0][1],out[0][2],out[0][3],x,y,out[1][0],out[1][1]));
    }
    if (!first_output_logged) first_output_logged = true;
    float min_y = 1e30f, max_y = -1e30f;
    for (auto& v : verts) { min_y = std::min(min_y, v[1]); max_y = std::max(max_y, v[1]); }
    if (max_y - min_y < 0.01f && verts.size() >= 3) {
        for (auto& v : verts) { v[0] = width - v[7]; v[1] = v[6]; }
        static bool fallback_logged = false;
        if (!fallback_logged) { fallback_logged = true; trace_once("PICA software renderer recovered the title's rotated screen quad from source vertices"); }
    }
    // The top-screen render target is later transferred with the PICA 32x32
    // block flag; the lower-resolution UI target uses the ordinary 8x8 tiles.
    uint32_t block32 = (pica_regs[0x11B] & 1) || width >= 400;
    uint64_t written_pixels = 0;
    auto put_pixel = [&](int x, int y, const uint8_t rgba[4]) {
        if (x < 0 || y < 0 || x >= (int)width || y >= (int)height) return;
        uint32_t off = pica_tiled_pixel((uint32_t)x, (uint32_t)y, width, block32 != 0) * 4;
        uint32_t at = target + off;
        // PICA's RGBA8 render target stores the components in reverse byte order.
        M[at+0] = rgba[3]; M[at+1] = rgba[2]; M[at+2] = rgba[1]; M[at+3] = rgba[0];
        written_pixels++;
    };
    for (size_t i = 0; i + 2 < verts.size(); i += 3) {
        auto& a = verts[i]; auto& b = verts[i+1]; auto& c = verts[i+2];
        float area = (b[0]-a[0])*(c[1]-a[1]) - (b[1]-a[1])*(c[0]-a[0]);
        if (std::abs(area) < 0.00001f) continue;
        int x0 = std::max(0, (int)std::floor(std::min({a[0],b[0],c[0]})));
        int y0 = std::max(0, (int)std::floor(std::min({a[1],b[1],c[1]})));
        int x1 = std::min((int)width-1, (int)std::ceil(std::max({a[0],b[0],c[0]})));
        int y1 = std::min((int)height-1, (int)std::ceil(std::max({a[1],b[1],c[1]})));
        for (int y=y0;y<=y1;y++) for (int x=x0;x<=x1;x++) {
            float px=x+0.5f, py=y+0.5f;
            float e0=(b[0]-a[0])*(py-a[1])-(b[1]-a[1])*(px-a[0]);
            float e1=(c[0]-b[0])*(py-b[1])-(c[1]-b[1])*(px-b[0]);
            float e2=(a[0]-c[0])*(py-c[1])-(a[1]-c[1])*(px-c[0]);
            if ((area > 0 && e0 >= -0.01f && e1 >= -0.01f && e2 >= -0.01f) ||
                (area < 0 && e0 <= 0.01f && e1 <= 0.01f && e2 <= 0.01f)) {
                float wa = e1 / area, wb = e2 / area, wc = e0 / area;
                uint8_t color[4]{};
                for (unsigned channel = 0; channel < 4; ++channel) {
                    unsigned component = channel == 2 ? 8 : channel;
                    float value = wa * a[3 + component] + wb * b[3 + component] + wc * c[3 + component];
                    color[channel] = (uint8_t)std::clamp(value * 255.0f, 0.0f, 255.0f);
                }
                put_pixel(x,y,color);
            }
        }
    }
    if (getenv("DENPA_DUMP_PICA") && diagnostic_id < 12) {
        uint32_t sample = target + pica_tiled_pixel(width / 2, height / 2, width, block32 != 0) * 4;
        printf("PICA software framebuffer #%u %08x %ux%u block32=%u wrote %llu pixels top=%02x%02x%02x%02x center=%02x%02x%02x%02x\n", diagnostic_id,
            target, width, height, block32, (unsigned long long)written_pixels,
            M[target], M[target+1], M[target+2], M[target+3], M[sample], M[sample+1], M[sample+2], M[sample+3]); fflush(stdout);
    }
}
static PicaHost pica_host() {
    PicaHost h; h.mem = M; h.regs = pica_regs; h.code = pica_shader_code; h.swizzle = pica_swizzle_data;
    h.uniforms = pica_uniforms; h.fixed_attr = pica_fixed_attr; h.phys_to_va = pica_phys_to_va; h.in_range = gx_range;
    h.gs_code = pica_gs.code; h.gs_swizzle = pica_gs.swizzle; h.gs_uniforms = pica_gs.uniforms; return h;
}
static void gx_process_queue_inner();
static void gx_process_queue() { ProfScope ps(6); gx_process_queue_inner(); }
static void gx_process_queue_inner() {
    if (!gsp_shaddr) return;
    uint32_t q = gsp_shaddr + 0x800;
    for (unsigned loop = 0; loop < 15 && LD8(q + 1) && !(LD8(q + 3) & 1); ++loop) {
        uint8_t index = LD8(q), count = LD8(q + 1);
        uint32_t e = q + 0x20 + (index % 15) * 0x20;
        uint32_t cmd = LD32(e) & 0xFF, a = LD32(e + 4), b = LD32(e + 8), c = LD32(e + 12);
        LD8(q + 1) = count - 1; LD8(q) = (index + 1) % 15;
        { static unsigned counts[8]; static unsigned total = 0; if (cmd < 8) counts[cmd]++;
          if (++total % 2000 == 0) printf("GX command totals: dma %u fill %u list %u transfer %u texcopy %u\n", counts[0], counts[2], counts[1], counts[3], counts[4]); }
        if (const char* w = getenv("DENPA_WATCH")) {           // log every GX command that writes into a watched address
            uint32_t watch = strtoul(w, nullptr, 16);
            auto hit = [&](uint32_t s, uint32_t e2) { return s && watch >= s && watch < e2; };
            bool h = cmd == 0 ? hit(b, b + c)
                   : cmd == 2 ? hit(a, c) || hit(LD32(e + 16), LD32(e + 24))
                   : cmd == 3 ? hit(b, b + (LD32(e + 16) & 0xFFFF) * (LD32(e + 16) >> 16) * 4)
                   : cmd == 4 ? hit(b, b + c) : false;
            if (h) printf("[vblank %u] GX cmd %u %08x -> %08x c %08x e16 %08x e20 %08x writes watched %08x\n", vblanks, cmd, a, b, c, LD32(e + 16), LD32(e + 20), watch);
        }
        if (cmd == 0) { // DMA copy
            ProfScope dma_scope(9);
            if (pica_gl_ready()) { ProfScope ps(2); pica_gl_flush(pica_host(), a, c); }
            if (gx_range(a, c) && gx_range(b, c)) memcpy(M + gx_mem(b), M + gx_mem(a), c);
            gx_interrupt(6);
        } else if (cmd == 1) { // PICA command list
            ProfScope list_scope(8);
            uint32_t addr = a, size = b;
            trace_once(fmt("GX command list %08x size %x first %08x %08x %08x %08x", addr, size,
                gx_range(addr, std::min<uint32_t>(size, 16)) ? LD32(addr) : 0,
                gx_range(addr, std::min<uint32_t>(size, 16)) ? LD32(addr + 4) : 0,
                gx_range(addr, std::min<uint32_t>(size, 16)) ? LD32(addr + 8) : 0,
                gx_range(addr, std::min<uint32_t>(size, 16)) ? LD32(addr + 12) : 0));
            if (size <= 0x1000000 && !(size & 7) && gx_range(addr, size)) {
                uint32_t off = 0; unsigned draws = 0, writes = 0, jumps = 0; int jump_channel = -1;
                while (off + 8 <= size) {
                    uint32_t value = LD32(addr + off), h = LD32(addr + off + 4);
                    uint32_t reg = h & 0xFFFF, mask = (h >> 16) & 15, extra = (h >> 20) & 0x7FF;
                    if ((uint64_t)off + 8 + (uint64_t)extra * 4 > size) {
                        trace_once(fmt("truncated PICA command at +%x extra %u size %x", off, extra, size)); break;
                    }
                    if (reg < 0x10000) {
                        uint32_t n = extra + 1;
                        for (uint32_t i = 0; i < n; ++i) {
                            uint32_t v = i ? LD32(addr + off + 8 + (i - 1) * 4) : value;
                            uint32_t r = (h & 0x80000000) ? (reg + i) : reg;
                            if (r >= 0x10000) continue;
                            uint32_t old = pica_regs[r], merged = old;
                            for (unsigned byte = 0; byte < 4; ++byte) if (mask & (1u << byte))
                                merged = (merged & ~(0xFFu << (byte * 8))) | (v & (0xFFu << (byte * 8)));
                            pica_regs[r] = merged; writes++;
                            if (r >= 0x280 && r <= 0x2AD) pica_gs_write(r, merged);
                            else if (r >= 0x2B0 && r <= 0x2DD && r != 0x2B9 && r != 0x2BA && r != 0x2BB && r != 0x2BC && r != 0x2BD && !(pica_regs[0x244] & 1)) {
                                if (r <= 0x2B4) pica_regs[r - 0x30] = merged;
                                pica_gs_write(r - 0x30, merged);
                            }
                            if (r == 0x2CB) pica_shader_code_index = merged & 0xFFF;
                            else if (r >= 0x2CC && r <= 0x2D3) {
                                if (pica_shader_code_index < 512) pica_shader_code[pica_shader_code_index] = merged;
                                pica_shader_code_index = (pica_shader_code_index + 1) & 0xFFF;
                            }
                            if (r == 0x2D5) pica_swizzle_index = merged & 0x7F;
                            else if (r >= 0x2D6 && r <= 0x2DD)
                                pica_swizzle_data[pica_swizzle_index++ & 0x7F] = merged;
                            if (r == 0x2C0) { pica_uniform_index = merged & 0x7F; pica_uniform_word_count = 0; pica_uniform_f32 = merged >> 31; }
                            else if (r >= 0x2C1 && r <= 0x2C8) {
                                // float32 mode: 4 words (w,z,y,x). float24 mode: 96 packed bits (w,z,y,x, 24 bits each)
                                pica_uniform_words[pica_uniform_word_count++] = merged;
                                if (pica_uniform_word_count == (pica_uniform_f32 ? 4u : 3u)) {
                                    float v[4];
                                    auto f24 = [](uint32_t b) {
                                        b &= 0xFFFFFF; if (!(b & 0x7FFFFF)) return 0.0f;
                                        uint32_t s = (b >> 23) & 1, e = (b >> 16) & 0x7F, m = b & 0xFFFF, bits = (s << 31) | ((e - 63 + 127) << 23) | (m << 7);
                                        float f; memcpy(&f, &bits, 4); return f; };
                                    if (pica_uniform_f32) for (int k = 0; k < 4; ++k) memcpy(&v[3 - k], &pica_uniform_words[k], 4);
                                    else {
                                        uint32_t* w = pica_uniform_words;
                                        v[3] = f24(w[0] >> 8); v[2] = f24(((w[0] & 0xFF) << 16) | (w[1] >> 16));
                                        v[1] = f24(((w[1] & 0xFFFF) << 8) | (w[2] >> 24)); v[0] = f24(w[2] & 0xFFFFFF);
                                    }
                                    if (pica_uniform_index < 96) memcpy(pica_uniforms[pica_uniform_index], v, 16);
                                    pica_uniform_index++; pica_uniform_word_count = 0;
                                }
                            }
                            if (r == 0x232) { pica_fixed_index = merged & 15; pica_fixed_count = 0; }
                            else if (r >= 0x233 && r <= 0x235) {
                                pica_fixed_words[pica_fixed_count++] = merged;
                                if (pica_fixed_count == 3) {
                                    uint32_t* w = pica_fixed_words; float* v = pica_fixed_attr[pica_fixed_index & 15];
                                    v[3] = pica_f24(w[0] >> 8); v[2] = pica_f24(((w[0] & 0xFF) << 16) | (w[1] >> 16));
                                    v[1] = pica_f24(((w[1] & 0xFFFF) << 8) | (w[2] >> 24)); v[0] = pica_f24(w[2] & 0xFFFFFF);
                                    pica_fixed_count = 0;
                                    if (pica_fixed_index < 15) pica_fixed_index++;   // index 15 = immediate-mode vertex data (not handled)
                                }
                            }
                            if (r == 0x22E || r == 0x22F) {
                                draws++;
                                static bool dumped_draw_state = false;
                                if (getenv("DENPA_DUMP_PICA") && !dumped_draw_state) {
                                    dumped_draw_state = true;
                                    printf("PICA first draw trigger reg %03x=%08x\n", r, merged);
                                    for (uint32_t q = 0x200; q < 0x300; ++q)
                                        if (pica_regs[q]) printf("  PICA %03x=%08x\n", q, pica_regs[q]);
                                    for (uint32_t q = 0x040; q <= 0x11E; ++q)
                                        if (pica_regs[q]) printf("  PICA %03x=%08x\n", q, pica_regs[q]);
                                    printf("PICA vertex shader first 32 words:");
                                    for (uint32_t q = 0; q < 32; ++q) printf(" %08x", pica_shader_code[q]);
                                    printf("\n");
                                    printf("PICA first 8 swizzles:");
                                    for (uint32_t q = 0; q < 8; ++q) printf(" %08x", pica_swizzle_data[q]);
                                    printf("\nPICA uniforms c0-c7:\n");
                                    for (uint32_t q = 0; q < 8; ++q) printf("  c%u %.6f %.6f %.6f %.6f\n", q,
                                        pica_uniforms[q][0], pica_uniforms[q][1], pica_uniforms[q][2], pica_uniforms[q][3]);
                                    auto paddr_to_va = [](uint32_t p) {
                                        if (p >= 0x20000000 && p < 0x28000000) return 0x14000000 + p - 0x20000000;
                                        if (p >= 0x18000000 && p < 0x18600000) return 0x1F000000 + p - 0x18000000;
                                        return p;
                                    };
                                    uint32_t base_phys = (pica_regs[0x200] & 0x1FFFFFFF) * 8;
                                    uint32_t index_va = paddr_to_va(base_phys + (pica_regs[0x227] & 0x0FFFFFFF));
                                    printf("PICA vertex/index samples base=%08x index=%08x count=%u:\n", base_phys, index_va, pica_regs[0x228]);
                                    for (uint32_t q = 0; q < std::min<uint32_t>(pica_regs[0x228], 12); ++q) {
                                        uint32_t vertex = (pica_regs[0x227] >> 31) ? LD16(index_va + q * 2) : LD8(index_va + q);
                                        uint32_t a0va = paddr_to_va(base_phys + pica_regs[0x203] + vertex * ((pica_regs[0x205] >> 16) & 0xFF));
                                        uint32_t a1va = paddr_to_va(base_phys + pica_regs[0x206] + vertex * ((pica_regs[0x208] >> 16) & 0xFF));
                                        float p0[2]{}, p1[2]{};
                                        if (gx_range(a0va, 8)) memcpy(p0, M + a0va, 8);
                                        if (gx_range(a1va, 8)) memcpy(p1, M + a1va, 8);
                                        printf("  v%u=%u pos %.4f %.4f uv %.4f %.4f\n", q, vertex, p0[0], p0[1], p1[0], p1[1]);
                                    }
                                    printf("PICA c95 %.6f %.6f %.6f %.6f\n", pica_uniforms[95][0], pica_uniforms[95][1], pica_uniforms[95][2], pica_uniforms[95][3]);
                                }
                                if (pica_gl_ready()) { ProfScope ps(1); pica_gl_draw(pica_host(), r); } else pica_draw_software();
                            }
                            if (r == 0x23C || r == 0x23D) jump_channel = (int)(r - 0x23C);   // command-buffer jump
                        }
                    }
                    // PICA entries are padded to 8-byte boundaries. Without this,
                    // any odd parameter count shifts every later register write.
                    off += (8 + extra * 4 + 7) & ~7u;
                    if (jump_channel >= 0) {               // continue in the buffer set up by 0x238/0x23A (ch 0) or 0x239/0x23B (ch 1)
                        uint32_t naddr = pica_phys_to_va((pica_regs[0x23A + jump_channel] & 0x0FFFFFFF) * 8);
                        uint32_t nsize = (pica_regs[0x238 + jump_channel] & 0xFFFFF) * 8;
                        jump_channel = -1;
                        if (++jumps > 4096 || !nsize || nsize > 0x1000000 || !gx_range(naddr, nsize)) {
                            trace_once(fmt("PICA jump to %08x size %x ignored", naddr, nsize)); break;
                        }
                        addr = naddr; size = nsize; off = 0;
                    }
                }
                pica_lists++; pica_draws += draws;
                trace_once(fmt("PICA list %08x decoded %u writes, draw triggers %u, shader=%08x/%08x", addr, writes, draws,
                    pica_regs[0x2C0], pica_regs[0x2C1]));
            }
            gx_interrupt(5);
        } else if (cmd == 2) { // memory fill
            ProfScope fill_scope(10);
            uint32_t starts[2] = {a, LD32(e + 16)}, vals[2] = {b, LD32(e + 20)}, ends[2] = {c, LD32(e + 24)};
            for (int k = 0; k < 2; ++k) if (starts[k] && ends[k] >= starts[k] && ends[k] - starts[k] < 0x10000000 && gx_range(starts[k], ends[k] - starts[k])) {
                if (getenv("DENPA_DUMP_PICA")) trace_once(fmt("GX memory fill %08x-%08x value %08x", starts[k], ends[k], vals[k]));
                for (uint32_t p = starts[k]; p + 4 <= ends[k]; p += 4) ST32(p, vals[k]);
                if (pica_gl_ready()) { ProfScope ps(3); pica_gl_memfill(starts[k], ends[k], vals[k]); }
            }
            gx_interrupt(0);
        } else if (cmd == 3) { // display transfer; tiled source to linear destination
            ProfScope xfer_scope(7);
            uint32_t outdim = LD32(e + 16), flags = LD32(e + 20);
            uint32_t iw = c & 0xFFFF, ih = c >> 16, ow = outdim & 0xFFFF, oh = outdim >> 16;
            unsigned infmt = (flags >> 8) & 7, outfmt = (flags >> 12) & 7;
            unsigned inbpp = (infmt == 0 ? 4 : infmt == 1 ? 3 : infmt <= 4 ? 2 : 0);
            unsigned outbpp = (outfmt == 0 ? 4 : outfmt == 1 ? 3 : outfmt <= 4 ? 2 : 0);
            uint64_t srcsz = (uint64_t)iw * ih * inbpp, dstsz = (uint64_t)ow * oh * outbpp;
            trace_once(fmt("GX display transfer %08x -> %08x %ux%u to %ux%u fmt %u/%u flags %08x", a,b,iw,ih,ow,oh,infmt,outfmt,flags));
            if (pica_gl_ready()) { ProfScope ps(2); pica_gl_flush(pica_host(), a, (uint32_t)srcsz); }
            if (pica_gl_ready() && pica_gl_scale() > 1) { if (iw == ow && ih == oh && !((flags >> 24) & 3)) pica_gl_capture(a, iw, ih, b, (flags & 1) != 0); else pica_gl_invalidate_capture(b); }
            bool rgba_to_rgb = infmt == 0 && outfmt == 1;
            if (iw && ih && ow && oh && inbpp && (inbpp == outbpp || rgba_to_rgb) && srcsz <= 0x1000000 && dstsz <= 0x1000000 && gx_range(a, (uint32_t)srcsz) && gx_range(b, (uint32_t)dstsz)) {
                bool block32 = (flags & 0x00010000) != 0;
                unsigned scale = (flags >> 24) & 3;
                uint32_t sxscale = (scale & 1) ? 2 : 1, syscale = (scale & 2) ? 2 : 1;
                uint32_t effective_w = std::min(ow, iw / sxscale), effective_h = std::min(oh, ih / syscale);
                const bool unscaled = sxscale == 1 && syscale == 1;
                if (unscaled && (inbpp == 4 || inbpp == 3)) {                  // fast path: per-column offsets computed once per transfer
                    static uint16_t spread[32]; static bool sp_init = false;
                    if (!sp_init) { for (uint32_t v = 0; v < 32; ++v) { uint32_t q = 0; for (uint32_t k = 0; k < 5; ++k) q |= ((v >> k) & 1) << (k * 2); spread[v] = (uint16_t)q; } sp_init = true; }
                    const uint32_t shift = block32 ? 5 : 3, mask = (1u << shift) - 1, tpr = (iw + mask) >> shift;
                    static std::vector<uint32_t> xo; xo.resize(effective_w);
                    for (uint32_t x = 0; x < effective_w; ++x) xo[x] = ((x >> shift) << (shift * 2)) + spread[x & mask];
                    for (uint32_t y = 0; y < effective_h; ++y) {
                        uint32_t sy = (flags & 1) ? ih - 1 - y : y;
                        uint32_t rowbase = (((sy >> shift) * tpr) << (shift * 2)) + (spread[sy & mask] << 1);
                        uint8_t* d = M + b + (size_t)y * effective_w * outbpp; const uint8_t* src = M + a;
                        if (rgba_to_rgb) for (uint32_t x = 0; x < effective_w; ++x) { const uint8_t* p = src + (size_t)(rowbase + xo[x]) * 4; d[0] = p[1]; d[1] = p[2]; d[2] = p[3]; d += 3; }
                        else if (inbpp == 4) for (uint32_t x = 0; x < effective_w; ++x) { memcpy(d, src + (size_t)(rowbase + xo[x]) * 4, 4); d += 4; }
                        else for (uint32_t x = 0; x < effective_w; ++x) { const uint8_t* p = src + (size_t)(rowbase + xo[x]) * 3; d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d += 3; }
                    }
                } else
                for (uint32_t y = 0; y < effective_h; ++y) for (uint32_t x = 0; x < effective_w; ++x) {
                    uint32_t sy = y * syscale, sx = x * sxscale;
                    if (flags & 1) sy = ih - syscale - sy;
                    uint32_t si = pica_tiled_pixel(sx, sy, iw, block32) * inbpp, di = (y * effective_w + x) * outbpp;
                    if (unscaled) {                          // single sample: plain copy (no averaging needed)
                        if (rgba_to_rgb) { M[b + di] = M[a + si + 1]; M[b + di + 1] = M[a + si + 2]; M[b + di + 2] = M[a + si + 3]; }
                        else for (unsigned channel = 0; channel < inbpp; ++channel) M[b + di + channel] = M[a + si + channel];
                        continue;
                    }
                    uint32_t si2 = pica_tiled_pixel(sx + sxscale - 1, sy + syscale - 1, iw, block32) * inbpp;
                    if (rgba_to_rgb) { // RGBA8 source bytes are A,B,G,R; LCD RGB8 memory is B,G,R.
                        for (unsigned channel = 0; channel < 3; ++channel)
                            M[b + di + channel] = (uint8_t)(((unsigned)M[a + si + channel + 1] + M[a + si2 + channel + 1]) / 2);
                    }
                    else for (unsigned channel = 0; channel < inbpp; ++channel)
                        M[b + di + channel] = (uint8_t)(((unsigned)M[a + si + channel] + M[a + si2 + channel]) / 2);
                }
                if (getenv("DENPA_DUMP_PICA") && a == 0x1F08CA00 && b == 0x1F300000)
                    trace_once(fmt("PICA transfer check source=%02x%02x%02x%02x dest=%02x%02x%02x center=%02x%02x%02x",
                        M[a],M[a+1],M[a+2],M[a+3],M[b],M[b+1],M[b+2],M[b+(effective_h/2*effective_w+effective_w/2)*outbpp],
                        M[b+(effective_h/2*effective_w+effective_w/2)*outbpp+1],M[b+(effective_h/2*effective_w+effective_w/2)*outbpp+2]));
            }
            gx_update_framebuffer(0x200, 0x00400400); gx_update_framebuffer(0x240, 0x00400500);
            gx_interrupt(4);
        } else if (cmd == 4) { // texture copy
            ProfScope tcopy_scope(11);
            // TextureCopy: lines of <width> bytes separated by <gap> bytes on each side (units of 16 bytes)
            uint32_t size = c & ~15u, indim = LD32(e + 16), outdim = LD32(e + 20);
            uint32_t in_w = (indim & 0xFFFF) * 16, in_gap = (indim >> 16) * 16, out_w = (outdim & 0xFFFF) * 16, out_gap = (outdim >> 16) * 16;
            if (pica_gl_ready()) { ProfScope ps(2); pica_gl_flush(pica_host(), a, size + (in_w ? size / in_w * in_gap : 0)); }
            if (size && size <= 0x1000000 && in_w && out_w) {
                uint32_t src = a, dst = b, in_run = 0, out_run = 0, left = size;
                while (left) {
                    uint32_t n = std::min({in_w - in_run, out_w - out_run, left});
                    if (gx_range(src, n) && gx_range(dst, n)) memcpy(M + dst, M + src, n);
                    src += n; dst += n; in_run += n; out_run += n; left -= n;
                    if (in_run == in_w) { src += in_gap; in_run = 0; }
                    if (out_run == out_w) { dst += out_gap; out_run = 0; }
                }
            } else if (size && size <= 0x1000000 && gx_range(a, size) && gx_range(b, size)) memcpy(M + b, M + a, size);
            gx_interrupt(4);
        } else if (cmd == 5) { // flush data cache (coherent host memory)
        } else trace_once(fmt("unsupported GX command %u", cmd));
    }
}

// Host-backed save data / extdata (kept beside the exe, never inside the game image)
static std::string save_root = "saves/default";
static std::map<uint32_t, std::string> archives;
static uint32_t console_region = 1, console_language = 1, console_country = 49;   // USA/English by default; set from the product code
std::string game_dir;                        // extracted/<n>, holds exefs_icon, exefs_banner ...
static std::set<uint32_t> selfncch_archives;        // archive handles opened with id 3 (the game's own ExeFS/RomFS)
static uint32_t next_archive = 1;
static std::map<uint32_t, FILE*> host_files;
static std::map<FILE*, std::pair<std::string, bool>> host_file_info;   // path, writable (save states reopen files)
static void host_mkdirs(const std::string& p) {
    for (size_t i = 0; i <= p.size(); i++)
        if (i == p.size() || p[i] == '/' || p[i] == '\\') { std::string d = p.substr(0, i); if (!d.empty()) CreateDirectoryA(d.c_str(), nullptr); }
}

// Decode an FS path (1 empty, 2 binary, 3 ascii, 4 utf16) for logging
static std::string fs_path(uint32_t type, uint32_t size, uint32_t ptr) {
    std::string s;
    if (!ptr || !gx_range(ptr, size)) return "<none>";
    if (type == 4) for (uint32_t i = 0; i + 1 < size; i += 2) { uint16_t ch = LD16(ptr + i); if (!ch) break; s += ch < 128 ? (char)ch : '?'; }
    else if (type == 3) for (uint32_t i = 0; i < size && LD8(ptr + i); i++) s += (char)LD8(ptr + i);
    else for (uint32_t i = 0; i < size && i < 16; i++) s += fmt("%02x", LD8(ptr + i));
    return s;
}

// ---------------------------------------------------------------- virtual camera (cam:u) and YUV->RGB converter (y2r:u)
// No real webcam: the camera shows a generated panorama; holding the right mouse button and dragging turns it.
struct CamPort { uint32_t dst = 0, size = 0, recv_event = 0, vsync_event = 0, error_event = 0, transfer_bytes = 0; bool pending = false, capturing = false; };
static CamPort cam_ports[2];
static uint32_t cam_w = 512, cam_h = 384;

// Panorama: dark purple sphere with grid lines every 15 degrees (brighter horizon).
// It is rendered once into a table (8 samples per degree, azimuth 0..360, elevation -64..+90) and each camera frame
// just samples that table for the current yaw/pitch.
static const int PANO_PPD = 8, PANO_W = 360 * PANO_PPD, PANO_EL_MIN = -64, PANO_EL_MAX = 90, PANO_H = (PANO_EL_MAX - PANO_EL_MIN) * PANO_PPD;
static std::shared_future<void> pano_job;                 // started at launch so the first camera frame does not stall
static std::vector<uint8_t> pano_yuv;                     // PANO_W * PANO_H * 3 (Y, U, V), row 0 = top (highest elevation)
static void pano_build() {
    pano_yuv.assign((size_t)PANO_W * PANO_H * 3, 0);
    for (int py = 0; py < PANO_H; ++py) {
        float el = PANO_EL_MAX - (py + 0.5f) / PANO_PPD;
        // grid lines every 15 degrees of elevation (the horizon a little brighter); line width ~0.5 degree, soft edges
        auto line_k = [](float deg, float step, float half) { float m = std::fmod(deg + 3600.0f, step); float dist = std::min(m, step - m); return std::clamp(1.0f - (dist - half) / 0.25f, 0.0f, 1.0f); };
        const float el_line = line_k(el, 15.0f, 0.25f), horizon = line_k(el, 360.0f, 0.4f);
        const float cos_el = std::cos(el * 0.0174533f);
        for (int px = 0; px < PANO_W; ++px) {
            float az = (px + 0.5f) / PANO_PPD;
            // dark purple, slightly lighter towards the horizon
            float t = 1.0f - std::min(std::fabs(el) / 70.0f, 1.0f);
            float r = 34 + 16 * t, g = 16 + 8 * t, b = 52 + 22 * t;
            // azimuth lines: keep them ~0.5 degree wide on screen (they converge towards the poles)
            float az_line = 0.0f;
            if (cos_el > 0.05f) { float m = std::fmod(az, 15.0f); float dist = std::min(m, 15.0f - m) * cos_el; az_line = std::clamp(1.0f - (dist - 0.25f) / 0.25f, 0.0f, 1.0f); }
            float k = std::max(el_line * 0.75f, az_line * 0.75f);
            if (horizon > 0) k = std::max(k, horizon);
            r += (150 - r) * k; g += (110 - g) * k; b += (220 - b) * k;
            uint8_t* o = &pano_yuv[((size_t)py * PANO_W + px) * 3];
            o[0] = (uint8_t)std::clamp(16 + 0.257f * r + 0.504f * g + 0.098f * b, 0.0f, 255.0f);
            o[1] = (uint8_t)std::clamp(128 - 0.148f * r - 0.291f * g + 0.439f * b, 0.0f, 255.0f);
            o[2] = (uint8_t)std::clamp(128 + 0.439f * r - 0.368f * g - 0.071f * b, 0.0f, 255.0f);
        }
    }
}
static void cam_render_yuyv(std::vector<uint8_t>& out, uint32_t w, uint32_t h) {
    if (pano_job.valid()) pano_job.wait(); else if (pano_yuv.empty()) pano_build();
    out.resize((size_t)w * h * 2);
    const float hfov = 64.0f, vfov = hfov * h / w;
    std::vector<int> col(w);                               // panorama column for each output column
    for (uint32_t x = 0; x < w; ++x) {
        float az = cam_yaw + ((x + 0.5f) / w - 0.5f) * hfov; az -= 360.0f * std::floor(az / 360.0f);
        col[x] = std::min((int)(az * PANO_PPD), PANO_W - 1);
    }
    for (uint32_t y = 0; y < h; ++y) {
        float el = cam_pitch + (0.5f - (y + 0.5f) / h) * vfov;
        int py = std::clamp((int)((PANO_EL_MAX - el) * PANO_PPD), 0, PANO_H - 1);
        const uint8_t* row = &pano_yuv[(size_t)py * PANO_W * 3]; uint8_t* o = &out[(size_t)y * w * 2];
        for (uint32_t x = 0; x < w; x += 2) {
            const uint8_t* p0 = row + col[x] * 3; const uint8_t* p1 = row + col[x + 1] * 3;
            o[0] = p0[0]; o[1] = (uint8_t)((p0[1] + p1[1]) >> 1); o[2] = p1[0]; o[3] = (uint8_t)((p0[2] + p1[2]) >> 1); o += 4;
        }
    }
}
// Called every vblank: the camera runs at 30 fps while capturing.
static void cam_tick() {
    static unsigned phase = 0; if (++phase & 1) return;
    std::vector<uint8_t> frame; bool rendered = false;
    for (CamPort& p : cam_ports) {
        if (!p.capturing) continue;
        if (p.vsync_event) signal_event(p.vsync_event);
        if (!p.pending || !p.dst) continue;
        if (!rendered) { cam_render_yuyv(frame, cam_w, cam_h); rendered = true; }
        uint32_t n = std::min<uint32_t>(p.size, (uint32_t)frame.size());
        if (gx_range(p.dst, n)) memcpy(M + p.dst, frame.data(), n);
        p.pending = false; if (p.recv_event) signal_event(p.recv_event);
    }
}
struct Y2R { uint32_t src = 0, src_size = 0, dst = 0, dst_size = 0, in_fmt = 4, out_fmt = 1, align = 1, width = 0, lines = 0, alpha = 255, event = 0; };
static Y2R y2r;
static void y2r_convert() {
    // supported: YUV422 batch (YUYV) in -> RGB24 out; 8x8 block alignment is the GPU's tiled texture layout
    uint32_t w = y2r.width, h = y2r.lines;
    if (!w || !h || !y2r.src || !y2r.dst) return;
    uint32_t bpp = y2r.out_fmt == 0 ? 4 : y2r.out_fmt == 1 ? 3 : 2;           // 0 RGB32, 1 RGB24, 2/3 RGB555/565
    if (!gx_range(y2r.src, std::min<uint32_t>(y2r.src_size, w * h * 2)) || !gx_range(y2r.dst, w * h * bpp)) return;
    const uint8_t* s = M + y2r.src;
    if (y2r.out_fmt == 1 && y2r.align == 1 && !(w & 7) && !(h & 7)) {         // fast path: RGB24, 8x8 tiles, integer math
        static uint8_t tx[64], ty[64]; static bool init = false;
        if (!init) { for (int m = 0; m < 64; ++m) { int x = 0, y = 0; for (int b = 0; b < 3; ++b) { x |= ((m >> (b * 2)) & 1) << b; y |= ((m >> (b * 2 + 1)) & 1) << b; } tx[m] = (uint8_t)x; ty[m] = (uint8_t)y; } init = true; }
        uint8_t* d = M + y2r.dst;
        for (uint32_t by = 0; by < h; by += 8) for (uint32_t bx = 0; bx < w; bx += 8) for (int m = 0; m < 64; ++m) {
            uint32_t x = bx + tx[m], y = by + ty[m]; const uint8_t* q = s + ((size_t)y * w + (x & ~1u)) * 2;
            int c = 298 * ((x & 1 ? q[2] : q[0]) - 16), u = q[1] - 128, v = q[3] - 128;
            int r = (c + 409 * v + 128) >> 8, g = (c - 100 * u - 208 * v + 128) >> 8, b = (c + 516 * u + 128) >> 8;
            d[0] = (uint8_t)std::clamp(b, 0, 255); d[1] = (uint8_t)std::clamp(g, 0, 255); d[2] = (uint8_t)std::clamp(r, 0, 255); d += 3;
        }
        return;
    }
    for (uint32_t y = 0; y < h; ++y) for (uint32_t x = 0; x < w; ++x) {
        const uint8_t* q = s + ((size_t)y * w + (x & ~1u)) * 2;
        float Y = (1.164f * ((x & 1 ? q[2] : q[0]) - 16)), U = q[1] - 128.0f, V = q[3] - 128.0f;
        int r = (int)std::clamp(Y + 1.596f * V, 0.0f, 255.0f), g = (int)std::clamp(Y - 0.392f * U - 0.813f * V, 0.0f, 255.0f), b = (int)std::clamp(Y + 2.017f * U, 0.0f, 255.0f);
        uint32_t index = y2r.align == 1 ? pica_tiled_pixel(x, y, w, false) : y * w + x;
        uint8_t* d = M + y2r.dst + (size_t)index * bpp;
        if (bpp == 3) { d[0] = (uint8_t)b; d[1] = (uint8_t)g; d[2] = (uint8_t)r; }
        else if (bpp == 4) { d[0] = (uint8_t)y2r.alpha; d[1] = (uint8_t)b; d[2] = (uint8_t)g; d[3] = (uint8_t)r; }
        else { uint16_t v = y2r.out_fmt == 3 ? (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)) : (uint16_t)(((r >> 3) << 11) | ((g >> 3) << 6) | ((b >> 3) << 1) | 1); memcpy(d, &v, 2); }
    }
}

// APT parameter channel between the title and (HLE) applets; the first message is the launch "wakeup"
struct AptParam { uint32_t sender, signal; std::vector<uint8_t> buf; };
static std::vector<AptParam> params{{0x300, 1, {}}};
static uint32_t param_event = 0, apt_lock = 0;
static int64_t ipc_delay_ns = 0;   // set by a handler whose request blocks the caller for a while on hardware
static void ipc(const std::string& svcname, uint32_t handle) {
    uint32_t cb = cur->cpu.tls + 0x80;
    uint32_t hdr = LD32(cb), id = hdr >> 16;
    uint32_t a1 = LD32(cb + 4), a2 = LD32(cb + 8), a3 = LD32(cb + 12), a4 = LD32(cb + 16), a5 = LD32(cb + 20);
    uint32_t a6 = LD32(cb + 24), a7 = LD32(cb + 28);
    auto reply = [&](std::initializer_list<uint32_t> vals, int translate = 0) {
        int normal = (int)vals.size() + 1 - translate;
        ST32(cb, (id << 16) | (normal << 6) | translate);
        ST32(cb + 4, 0); int i = 8; for (uint32_t v : vals) { ST32(cb + i, v); i += 4; }
    };
    trace_once(fmt("ipc %s cmd %04x header %08x", svcname.c_str(), id, hdr));

    if (svcname == "srv:") {
        if (id == 2) { reply({0, make(SEMAPHORE, "srv-notify")}, 2); return; }
        if (id == 5) {
            char n[9] = {0}; memcpy(n, M + cb + 4, 8);
            trace_once(fmt("get service '%s'", n));
            reply({0, make(SESSION, n)}, 2); return;
        }
    } else if (svcname.rfind("APT:", 0) == 0) {
        if (id == 1) { if (!apt_lock) apt_lock = make(MUTEX, "apt-lock"); reply({0, 0, 0, apt_lock}, 2); return; }     // GetLockHandle
        // parameter channel between the title and (HLE) applets; the first message is the launch "wakeup"
        if (id == 2) {                                             // Initialize -> notification event, parameter event
            uint32_t notify = make(EVENT, "apt-signal"); param_event = make(EVENT, "apt-resume");
            reply({0x04000000, notify, param_event}, 3); signal_event(param_event); return;
        }
        if (id == 9) { reply({1}); return; }                       // IsRegistered(appid)
        if (id == 6) { reply({1}); return; }                       // GetAppletInfo (minimal)
        if (id == 0xD || id == 0xE) {                              // Receive/GlanceParameter(appid, size)
            if (params.empty()) { ST32(cb, (id << 16) | (1 << 6)); ST32(cb + 4, 0xC8A0CFEFu); return; }   // no parameter waiting
            AptParam pr = params.front();
            uint32_t want = a2, dst = LD32(cb + 0x104), n = std::min<uint32_t>(want, (uint32_t)pr.buf.size());
            if (n && gx_range(dst, n)) memcpy(M + dst, pr.buf.data(), n);
            trace_once(fmt("APT %s sender %03x signal %u size %u", id == 0xD ? "ReceiveParameter" : "GlanceParameter", pr.sender, pr.signal, n));
            reply({pr.sender, pr.signal, n, 0, 0, (n << 14) | 2, dst}, 4);
            if (id == 0xD) { params.erase(params.begin()); if (!params.empty() && param_event) signal_event(param_event); }
            return;
        }
        if (id == 0xC) { reply({}); return; }                      // SendParameter (to an applet): accepted
        if (id == 0x1E) {                                          // StartLibraryApplet(appid, size, handle, buffer)
            uint32_t appid = a1, size = std::min<uint32_t>(a2, 0x10000), ptr = a6;
            AptParam pr{appid, 0xA, std::vector<uint8_t>(size)};   // the applet closes at once: WakeupByExit with the same buffer
            if (size && gx_range(ptr, size)) memcpy(pr.buf.data(), M + ptr, size);
            params.push_back(pr);
            trace_once(fmt("APT StartLibraryApplet %03x (HLE: closes immediately, %u-byte buffer returned)", appid, size));
            if (param_event) signal_event(param_event);
            reply({}); return;
        }
    } else if (svcname.rfind("fs:", 0) == 0) {
        if (id == 0x803) { reply({0, make(SESSION, "romfs-file")}, 2); trace_once("OpenFileDirectly (self RomFS)"); return; }
        if (id == 0x80C) {                                         // OpenArchive(id, pathType, pathSize, path)
            std::string p = fs_path(a2, a3, LD32(cb + 0x14));
            trace_once(fmt("fs OpenArchive id %08x pathType %u '%s'", a1, a2, p.c_str()));
            // 4 = SaveData, 6 = ExtSaveData, 8 = SystemSaveData, 9 = SDMC; all backed by host folders
            std::string dir = save_root + fmt("/a%x", a1);
            if (a1 == 6 || a1 == 7) {                               // ExtSaveData: one folder per id; must have been created
                dir += "/" + p;
                if (!std::filesystem::exists(dir)) { trace_once("  -> ExtSaveData not found"); reply({0xC8A04478u}); return; }
            }
            uint32_t h = next_archive++; archives[h] = dir;
            if (a1 == 3) selfncch_archives.insert(h);
            host_mkdirs(archives[h]);
            reply({h, 0}); return;                                  // 64-bit archive handle (low, high)
        }
        if (id == 0x851 || id == 0x852) {                           // CreateExtSaveData / DeleteExtSaveData (info struct in the command)
            // ExtSaveDataInfo: media type (u8), padding, save id (u64), ...; build the same path string OpenArchive sees
            uint32_t media = LD8(cb + 4), lo = LD32(cb + 8), hi = LD32(cb + 0xC);
            std::string p = fmt("%02x000000%02x%02x%02x%02x%02x%02x%02x%02x", media,
                lo & 0xFF, (lo >> 8) & 0xFF, (lo >> 16) & 0xFF, lo >> 24, hi & 0xFF, (hi >> 8) & 0xFF, (hi >> 16) & 0xFF, hi >> 24);
            std::string dir = save_root + "/a6/" + p;
            if (id == 0x851) host_mkdirs(dir);
            else if (dir.rfind(save_root, 0) == 0) { std::error_code ec; std::filesystem::remove_all(dir, ec); }
            trace_once(fmt("fs %s ExtSaveData %s", id == 0x851 ? "Create" : "Delete", p.c_str()));
            reply({}); return;
        }
        if (id == 0x817 || id == 0x818) { reply({0, 1}); return; }                  // IsSdmcDetected / IsSdmcWritable
        if (id == 0x805 || id == 0x80A) {                                           // RenameFile / RenameDirectory
            auto host_of = [&](uint32_t ah, uint32_t tp, uint32_t sz, uint32_t ptr) {
                auto ar = archives.find(ah); std::string rel = fs_path(tp, sz, ptr);
                return (ar == archives.end() ? save_root : ar->second) + "/" + (rel.size() && rel[0] == '/' ? rel.substr(1) : rel);
            };
            std::string from = host_of(a2, a4, a5, LD32(cb + 0x2C)), to = host_of(a6, LD32(cb + 0x20), LD32(cb + 0x24), LD32(cb + 0x34));
            host_mkdirs(to.substr(0, to.find_last_of('/')));
            BOOL ok = MoveFileExA(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING);
            trace_once(fmt("fs Rename '%s' -> '%s' %s", from.c_str(), to.c_str(), ok ? "ok" : "failed"));
            if (!ok) { ST32(cb, (id << 16) | (1 << 6)); ST32(cb + 4, 0xC8804470u); return; }
            reply({0}); return;
        }
        if (id == 0x806 || id == 0x807) {                                           // DeleteDirectory / DeleteDirectoryRecursively
            auto ar = archives.find(a2); std::string rel = fs_path(a4, a5, LD32(cb + 0x1C));
            std::string host = (ar == archives.end() ? save_root : ar->second) + "/" + (rel.size() && rel[0] == '/' ? rel.substr(1) : rel);
            // only ever delete inside the save folder
            if (host.compare(0, save_root.size(), save_root) == 0 && host.find("..") == std::string::npos && host.size() > save_root.size() + 4) {
                std::error_code ec;
                if (id == 0x807) std::filesystem::remove_all(host, ec); else std::filesystem::remove(host, ec);
            }
            reply({0}); return;
        }
        if (id == 0x802 || id == 0x808 || id == 0x804 || id == 0x809 || id == 0x80B) {
            // path-based commands: layout differs slightly per command
            uint32_t ah = a2, tp = 0, sz = 0, ptr = 0;
            if (id == 0x802) { tp = a4; sz = a5; ptr = LD32(cb + 0x24); }
            else if (id == 0x808) { tp = a4; sz = a5; ptr = LD32(cb + 0x28); }
            else if (id == 0x809) { tp = a4; sz = a5; ptr = LD32(cb + 0x20); }
            else if (id == 0x80B) { ah = a1; tp = a3; sz = a4; ptr = LD32(cb + 0x18); }   // OpenDirectory(archive(2), type, size)
            else { tp = a4; sz = a5; ptr = LD32(cb + 0x1C); }   // delete file
            auto ar = archives.find(ah);
            std::string rel = fs_path(tp, sz, ptr);
            std::string host = (ar == archives.end() ? save_root : ar->second) + "/" + (rel.size() && rel[0] == '/' ? rel.substr(1) : rel);
            if (id == 0x802 && selfncch_archives.count(ah)) {       // the game's own container: binary path = u32 type (2 = ExeFS) + 8-char name
                std::string name;
                if (rel.size() >= 24 && rel.compare(0, 8, "02000000") == 0)
                    for (size_t i = 8; i + 1 < 24; i += 2) { char c = (char)strtol(rel.substr(i, 2).c_str(), nullptr, 16); if (!c) break; name += c; }
                std::string file = game_dir + "/exefs_" + name;
                FILE* f = name.empty() ? nullptr : fopen(file.c_str(), "rb");
                trace_once(fmt("fs OpenFile self-ExeFS '%s' -> %s", name.c_str(), f ? "ok" : "not found"));
                if (!f) { ST32(cb, (id << 16) | (1 << 6)); ST32(cb + 4, 0xC8804470u); return; }
                uint32_t fh = make(SESSION, "hostfile"); host_files[fh] = f; host_file_info[f] = {file, false};
                reply({0, fh}, 2); return;
            }
            if (id == 0x802) {                                      // OpenFile: flags bit0 read, bit1 write, bit2 create
                bool create = a6 & 4, write = a6 & 2;
                host_mkdirs(host.substr(0, host.find_last_of('/')));
                FILE* f = fopen(host.c_str(), write ? "r+b" : "rb");
                if (!f && create) f = fopen(host.c_str(), "w+b");
                trace_once(fmt("fs OpenFile '%s' flags %x archive %x -> %s", rel.c_str(), a6, ah, f ? "ok" : "not found"));
                if (!f) { ST32(cb, (id << 16) | (1 << 6)); ST32(cb + 4, 0xC8804470u); return; }
                uint32_t fh = make(SESSION, "hostfile"); host_files[fh] = f; host_file_info[f] = {host, write || create};
                reply({0, fh}, 2); return;
            }
            if (id == 0x808) {                                      // CreateFile(size = a7 low)
                host_mkdirs(host.substr(0, host.find_last_of('/')));
                FILE* f = fopen(host.c_str(), "wb");
                if (f) { std::vector<uint8_t> z(std::min<uint32_t>(a7, 0x1000000)); fwrite(z.data(), 1, z.size(), f); fclose(f); }
                trace_once(fmt("fs CreateFile '%s' size %x", rel.c_str(), a7));
                reply({0}); return;
            }
            if (id == 0x804) { remove(host.c_str()); reply({0}); return; }          // DeleteFile
            if (id == 0x809) { host_mkdirs(host); reply({0}); return; }            // CreateDirectory
            reply({0}); return;
        }
        if (id == 0x84C || id == 0x845 || id == 0x80E) { reply({0}); return; }     // Format / init / CloseArchive
    } else if (svcname == "hostfile") {
        auto it = host_files.find(handle);
        FILE* f = it == host_files.end() ? nullptr : it->second;
        if (id == 0x802 && f) {                                    // Read(offset64, size, desc, ptr)
            uint64_t off = a1 | ((uint64_t)a2 << 32);
            _fseeki64(f, off, SEEK_SET);
            std::vector<uint8_t> b(a3); size_t n = fread(b.data(), 1, a3, f);
            if (n && gx_range(a5, (uint32_t)n)) memcpy(M + a5, b.data(), n);
            { auto fi = host_file_info.find(f); if (fi != host_file_info.end()) denpa_import_on_save_read(fi->second.first, off, a5); }
            if (getenv("DENPA_FS_LOG")) { auto fi = host_file_info.find(f); printf("[v%u] fs read %s off %llx size %x -> %08x (thread %u lr %08x)\n", vblanks, fi == host_file_info.end() ? "?" : fi->second.first.c_str(), (unsigned long long)off, a3, a5, cur ? cur->cpu.id : 0, cur ? cur->cpu.r[14] : 0); fflush(stdout); }
            reply({(uint32_t)n, a4, a5}, 2); return;
        }
        if (id == 0x803 && f) {                                    // Write(offset64, size, writeoption, desc, ptr)
            uint64_t off = a1 | ((uint64_t)a2 << 32);
            _fseeki64(f, off, SEEK_SET);
            size_t n = gx_range(a6, a3) ? fwrite(M + a6, 1, a3, f) : 0; fflush(f);
            if (getenv("DENPA_FS_LOG")) { auto fi = host_file_info.find(f); printf("[v%u] fs write %s off %llx size %x <- %08x (lr %08x)\n", vblanks, fi == host_file_info.end() ? "?" : fi->second.first.c_str(), (unsigned long long)off, a3, a6, cur ? cur->cpu.r[14] : 0); fflush(stdout); }
            reply({(uint32_t)n, a5, a6}, 2); return;
        }
        if (id == 0x804 && f) { _fseeki64(f, 0, SEEK_END); uint64_t s = _ftelli64(f); reply({(uint32_t)s, (uint32_t)(s >> 32)}); return; }
        if (id == 0x805 && f) { reply({0}); return; }              // SetSize (no-op)
        if (id == 0x806) { reply({0, 0}); return; }                // GetAttributes
        if (id == 0x808) {                                         // Close (the FILE* is shared by link handles)
            if (f) { host_files.erase(handle); bool shared = false; for (auto& kv : host_files) if (kv.second == f) shared = true; if (!shared) { host_file_info.erase(f); fclose(f); } }
            reply({}); return;
        }
        if (id == 0x80C && f) { uint32_t nh = make(SESSION, "hostfile"); host_files[nh] = f; reply({0, nh}, 2); return; }   // OpenLinkFile
        if (id == 0x809 && f) { fflush(f); reply({}); return; }
    } else if (svcname == "romfs-file") {
        if (id == 0x802) {                                         // Read(offset64, size, buffer)
            uint64_t off = a1 | ((uint64_t)a2 << 32);
            uint32_t n = file_read(off, a3, a5);
            if (getenv("DENPA_TRACE_READ") && a3 >= (getenv("DENPA_TRACE_READ_ALL") ? 0u : 0x1000u)) printf("romfs read off %llx len %x -> %08x (%x)\n", (unsigned long long)off, a3, a5, n);
            reply({n, a4, a5}, 2); return;
        }
        if (id == 0x804) { reply({(uint32_t)romfs_size, (uint32_t)(romfs_size >> 32)}); return; }
        if (id == 0x808) { reply({}); return; }
        if (id == 0x80C) { reply({0, make(SESSION, "romfs-file")}, 2); return; }   // OpenLinkFile: another handle to the same file
        if (id == 0x80A) { reply({}); return; }                    // SetPriority
        if (id == 0x80B) { reply({0}); return; }                   // GetPriority
    } else if (svcname == "gsp::Gpu") {
        if (id == 0x13) {                                          // RegisterInterruptRelayQueue(flags, 0, event)
            gsp_event = a3; if (!gsp_shmem) gsp_shmem = make(SHMEM, "gsp-shared");
            reply({0, 0, gsp_shmem}, 2); LD32(cb + 4) = 0x2A07; return;
        }
        if (id == 1 || id == 2) {                                  // WriteHWRegs / WriteHWRegsWithMask
            uint32_t reg = a1, size = a2, data = a4, mask = a6;
            if (gsp_reg_write_count++ < 40)
                trace_once(fmt("GSP register write %08x size %x first %08x", reg, size, gx_range(data, 4) ? LD32(data) : 0));
            if (size <= 0x80 && !(size & 3) && !(reg & 3) && reg <= sizeof(gpu_regs) - size) {
                for (uint32_t i = 0; i < size; i += 4) {
                    uint32_t v = LD32(data + i);
                    if (id == 2) { uint32_t m = LD32(mask + i); v = (gpu_regs[(reg + i) / 4] & ~m) | (v & m); }
                    gpu_regs[(reg + i) / 4] = v;
                }
                if (reg <= 0x00400468 && reg + size > 0x00400468)
                    trace_once(fmt("GPU top FB regs %08x %08x %08x", gpu_regs[0x00400468/4], gpu_regs[0x0040046c/4], gpu_regs[0x00400474/4]));
                if (reg <= 0x00400568 && reg + size > 0x00400568)
                    trace_once(fmt("GPU bottom FB regs %08x %08x %08x", gpu_regs[0x00400568/4], gpu_regs[0x0040056c/4], gpu_regs[0x00400574/4]));
            } else trace_once(fmt("invalid GPU register write reg %08x size %x", reg, size));
            reply({0}); return;
        }
        if (id == 0x0C) {
            gx_process_queue();
            reply({0}); return;
        }                                                              // TriggerCmdReqQueue
    } else if (svcname == "cam:u") {
        auto port_index = [](uint32_t mask) { return (mask & 2) && !(mask & 1) ? 1 : 0; };
        auto each_port = [&](uint32_t mask, auto fn) { for (int i = 0; i < 2; ++i) if (mask & (1u << i)) fn(cam_ports[i]); };
        switch (id) {
        case 0x01: each_port(a1, [](CamPort& p) { p.capturing = true; }); reply({0}); return;                    // StartCapture
        case 0x02: each_port(a1, [](CamPort& p) { p.capturing = false; p.pending = false; }); reply({0}); return;   // StopCapture
        case 0x03: reply({0}); return;                                                                            // IsBusy
        case 0x05: { CamPort& p = cam_ports[port_index(a1)]; if (!p.vsync_event) p.vsync_event = make(EVENT, "cam-vsync"); reply({0, p.vsync_event}, 2); return; }
        case 0x06: { CamPort& p = cam_ports[port_index(a1)]; if (!p.error_event) p.error_event = make(EVENT, "cam-error"); reply({0, p.error_event}, 2); return; }
        case 0x07: {                                                                                              // SetReceiving(dst, port, size, unit)
            CamPort& p = cam_ports[port_index(a2)];
            p.dst = a1; p.size = a3; p.pending = true; p.recv_event = make(EVENT, "cam-recv");
            reply({0, p.recv_event}, 2); return;
        }
        case 0x08: reply({1}); return;                                                                         // IsFinishedReceiving
        case 0x0A: { uint32_t w = a1 ? a1 : 1, h = a2 ? a2 : 1, lines = h; while (lines > 1 && (lines * w * 2 > 10240 || h % lines)) --lines; reply({lines}); return; }   // GetMaxLines
        case 0x0B: each_port(a1, [&](CamPort& p) { p.transfer_bytes = a2; }); reply({0}); return;                  // SetTransferBytes
        case 0x0C: reply({cam_ports[port_index(a1)].transfer_bytes ? cam_ports[port_index(a1)].transfer_bytes : 8192}); return;   // GetTransferBytes
        case 0x0D: { uint32_t w = a1 ? a1 : 1, h = a2 ? a2 : 1, lines = h; while (lines > 1 && (lines * w * 2 > 10240 || h % lines)) --lines; reply({lines * w * 2}); return; }   // GetMaxBytes
        case 0x09: case 0x0E: case 0x0F: case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: case 0x17: case 0x18:
        case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E: case 0x1F: case 0x20: case 0x21: case 0x22: case 0x39: case 0x3A:
            reply({0}); return;                                                                                   // configuration: accepted
        case 0x04: reply({0}); return;                                                                            // ClearBuffer
        }
    } else if (svcname == "y2r:u") {
        switch (id) {
        case 0x01: y2r.in_fmt = a1; reply({0}); return;                                                           // SetInputFormat
        case 0x02: reply({y2r.in_fmt}); return;
        case 0x03: y2r.out_fmt = a1; reply({0}); return;                                                          // SetOutputFormat
        case 0x05: case 0x09: case 0x0B: case 0x0D: case 0x15: case 0x1F: case 0x21: case 0x23: case 0x25: reply({0}); return;   // rotation, dithering, interrupt, ...
        case 0x07: y2r.align = a1; reply({0}); return;                                                            // SetBlockAlignment (1 = 8x8 blocks)
        case 0x0F: if (!y2r.event) y2r.event = make(EVENT, "y2r-end"); reply({0, y2r.event}, 2); return;           // GetTransferEndEvent
        case 0x13: y2r.src = a1; y2r.src_size = a2; reply({0}); return;                                           // SetSendingYUYV
        case 0x18: y2r.dst = a1; y2r.dst_size = a2; reply({0}); return;                                           // SetReceiving
        case 0x1A: y2r.width = a1; reply({0}); return;                                                            // SetInputLineWidth
        case 0x1C: y2r.lines = a1; reply({0}); return;                                                            // SetInputLines
        case 0x20: case 0x1E: reply({0}); return;                                                                 // coefficients
        case 0x22: y2r.alpha = a1; reply({0}); return;                                                            // SetAlpha
        case 0x26: y2r_convert(); if (y2r.event) signal_event(y2r.event); reply({0}); return;                     // StartConversion
        case 0x27: reply({0}); return;                                                                            // StopConversion
        case 0x28: reply({0}); return;                                                                         // IsBusyConversion
        case 0x2B: case 0x2C: reply({0}); return;                                                                 // DriverInitialize/Finalize
        }
    } else if (svcname == "cecd:u") {
        if (id == 0x0F) {                                          // GetCecInfoEventHandle
            if (!cecd_info_event) cecd_info_event = make(EVENT, "cecd-info");
            reply({0, cecd_info_event}, 2); return;
        }
    } else if (svcname == "dsp::DSP") {
        if (id == 0x11) {                                            // LoadComponent: HLE the DSP firmware load handshake
            uint32_t descriptor = a4, buffer = a5;
            trace_once(fmt("DSP LoadComponent size %x masks %x/%x buffer %08x", a1, a2, a3, buffer));
            reply({1, descriptor, buffer}, 2); return;
        }
        if (id == 0x12) { reply({}); return; }                       // UnloadComponent
        if (id == 0x15) {                                           // RegisterInterruptEvents
            if (a1 == 2 && a2 == 2) dsp_pipe_event = a4;
            reply({}); return;
        }
        if (id == 0x16) {                                           // GetSemaphoreEventHandle
            if (!dsp_sem_event) dsp_sem_event = make(EVENT, "dsp-semaphore");
            reply({0, dsp_sem_event}, 2); return;
        }
        if (id == 0x09 || id == 0x0A || id == 0x17) { reply({}); return; }
        if (id == 0x08) { reply({0}); return; }                     // GetSemaphore
        if (id == 0x0B) { reply({0}); return; }                     // CheckSemaphoreRequest
        if (id == 0x0D) {                                           // WriteProcessPipe
            uint32_t buffer = a4;
            trace_once(fmt("DSP WriteProcessPipe pipe %u size %u data %04x buffer %08x", a1, a2, a2 >= 2 ? LD16(buffer) : 0, buffer));
            if (a1 == 2 && a2 >= 2 && LD16(buffer) == 0) {
                dsp_audio_pipe.clear();
                auto push16 = [&](uint16_t v) { dsp_audio_pipe.push_back((uint8_t)v); dsp_audio_pipe.push_back((uint8_t)(v >> 8)); };
                static const uint16_t structures[15] = {
                    0xBFFF, 0x9E92, 0x8680, 0xA792, 0x9430, 0x8400, 0x8540, 0x9492,
                    0x8710, 0x8410, 0xA912, 0xAA12, 0xAAD2, 0xAC52, 0xAC5C
                };
                push16(15);
                for (uint16_t addr : structures) push16(addr);
                dsp_initialized = true;
                Obj* ev = get(dsp_pipe_event); if (ev) ev->signaled = true;
            } else if (a1 == 2 && a2 >= 2 && LD16(buffer) == 1) {
                dsp_initialized = false;
            }
            reply({}); return;
        }
        if (id == 0x0F) { reply({0x20}); return; }                  // GetPipeReadableSize
        if (id == 0x10) {                                           // ReadPipeIfPossible
            uint32_t requested = a3 & 0xFFFF, desc = LD32(cb + 0x100), dst = LD32(cb + 0x104);
            uint32_t capacity = desc >> 14;
            uint32_t actual = (uint32_t)std::min<size_t>(std::min(requested, capacity), dsp_audio_pipe.size());
            if (actual && gx_range(dst, actual)) {
                memcpy(M + dst, dsp_audio_pipe.data(), actual);
                dsp_audio_pipe.erase(dsp_audio_pipe.begin(), dsp_audio_pipe.begin() + actual);
            } else actual = 0;
            trace_once(fmt("DSP ReadPipeIfPossible channel %u peer %u size %u -> %u dst %08x", a1, a2, requested, actual, dst));
            reply({actual}); return;
        }
        if (id == 0x07) { if (a1 & 0x4000) { signal_event(dsp_sem_event); Obj* ev = get(dsp_pipe_event); if (ev) ev->signaled = true; } reply({}); return; }
        if (id == 0x0C) { uint32_t out = (a1 << 1) + 0x1FF40000; trace_once(fmt("DSP ConvertProcessAddress %08x -> %08x", a1, out)); reply({out}); return; }
        if (id == 0x18 || id == 0x19) { reply({a1}); return; }
        if (id == 0x13 || id == 0x14) { reply({}); return; }      // cache maintenance
        if (id == 0x1F) { reply({1}); return; }                     // headphone plugged
        if (id == 0x21) { reply({1}); return; }                     // DSP is available
    } else if (svcname.rfind("hid:", 0) == 0) {
        if (id == 0x15) { float coefficient = 14.375f; uint32_t bits; memcpy(&bits, &coefficient, 4); reply({bits}); return; }   // GetGyroscopeLowRawToDpsCoefficient
        if (id == 0x11 || id == 0x12 || id == 0x13 || id == 0x14) { reply({0}); return; }                                           // Enable/DisableAccelerometer/Gyroscope
        if (id == 0x16) {                                           // GetGyroscopeLowCalibrateParam: per axis {zero, +unit, -unit} s16
            const uint32_t u = 6700, m = (uint16_t)(int16_t)-6700;  // hardware-typical unit; zeros left the SDK dividing by 0
            reply({u << 16, m, u | (m << 16), u << 16, m}); return;
        }
        if (id == 0xA) {
            if (!hid_shmem) hid_shmem = make(SHMEM, "hid-shared");
            reply({0x14000000, hid_shmem, make(EVENT, "hid0"), make(EVENT, "hid1"), make(EVENT, "hid2"), make(EVENT, "hid3"), make(EVENT, "hid4")}, 7); return;
        }
    } else if (svcname.rfind("cfg:", 0) == 0) {
        if (id == 1 || id == 0x401) {                              // GetConfigInfoBlk2/8(size, blk, ptr)
            uint32_t size = a1, blk = a2, ptr = id == 1 ? a4 : LD32(cb + 0x14);
            if (!gx_range(ptr, size)) { reply({}); return; }
            memset(M + ptr, 0, size);
            if (blk == 0x000A0002) LD8(ptr) = (uint8_t)console_language;
            if (blk == 0x000B0000 && size >= 4) { LD8(ptr + 2) = 2; LD8(ptr + 3) = (uint8_t)console_country; }   // state, country
            if (blk == 0x000D0000 && size >= 2) { LD8(ptr) = 0xFF; LD8(ptr + 1) = 0xFF; }   // agreed EULA version: newest
            if (blk == 0x00050005 && size >= 0x20) {    // stereo display settings (retail console values); zero makes cameras NaN
                const float st[8] = {62.0f, 289.0f, 76.80000305f, 46.08000183f, 10.0f, 5.0f, 55.58000183f, 21.56999969f};
                memcpy(M + ptr, st, sizeof st);
            }
            if (blk == 0x000A0000 && size >= 0x1C) {    // user name (UTF-16)
                const char* n = "Player"; for (int i = 0; n[i]; ++i) ST16(ptr + i * 2, n[i]);
            }
            if (blk == 0x00070001 && size >= 1) LD8(ptr) = 1;   // sound output: stereo
            trace_once(fmt("cfg block %08x size %x", blk, size));
            reply({}); return;
        }
        if (id == 2) { reply({console_region}); return; }          // GetRegion
        if (id == 3) { reply({0x12345678u, 0}); return; }           // GenHashConsoleUnique
        if (id == 4) { reply({console_region == 1 ? 1u : 0u}); return; }   // GetRegionCanadaUSA
        if (id == 5) { reply({0}); return; }                       // GetSystemModel: original 3DS
    }
    if (svcname == "ac:u" || svcname == "ac:i") {
        if (id == 0x1D) {   // ScanAPs(size, pid): fills the caller's static receive buffer 0 with 52-byte access-point entries
            // Entry layout (from the game's parser): +0 u32 SSID length, +4 SSID[32], +36 BSSID[6], +44 u16 channel,
            // +46 u8 signal strength, +47 u8 security. The virtual "radio waves" are seeded by the date (new ones each day,
            // like walking somewhere new) unless DENPA_AP_SEED is set; DENPA_AP_COUNT sets how many (default 8, max 32).
            const uint32_t sb_desc = LD32(cur->cpu.tls + 0x180), sb_ptr = LD32(cur->cpu.tls + 0x184);
            uint32_t size = std::min(a1, sb_desc >> 14);
            uint32_t seed;
            if (const char* s = getenv("DENPA_AP_SEED")) seed = (uint32_t)strtoul(s, nullptr, 0);
            else { time_t t = time(nullptr); struct tm lt; localtime_s(&lt, &t); seed = (uint32_t)((lt.tm_year + 1900) * 10000 + (lt.tm_mon + 1) * 100 + lt.tm_mday); }
            uint32_t want = getenv("DENPA_AP_COUNT") ? (uint32_t)atoi(getenv("DENPA_AP_COUNT")) : 8u;
            uint32_t count = std::min({want, size / 52u, 32u});
            uint32_t rng = seed * 2654435761u + 0x9E3779B9u;
            auto next = [&]() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; };
            static const char* names[] = {"Home", "Cafe", "Library", "Station", "Office", "Park", "School", "Shop", "Hotel", "Arcade", "Bakery", "Museum"};
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t e = sb_ptr + i * 52; memset(M + e, 0, 52);
                char ssid[33]; int n = snprintf(ssid, sizeof ssid, "%s-%04X", names[next() % 12], next() & 0xFFFF);
                ST32(e, (uint32_t)n); memcpy(M + e + 4, ssid, n);
                uint32_t r1 = next(), r2 = next();
                uint8_t mac[6] = {(uint8_t)(r1 & 0xFC), (uint8_t)(r1 >> 8), (uint8_t)(r1 >> 16), (uint8_t)(r1 >> 24), (uint8_t)r2, (uint8_t)(r2 >> 8)};   // unicast, globally administered
                memcpy(M + e + 36, mac, 6);
                ST16(e + 44, (uint16_t)(1 + next() % 11));       // channel 1-11
                ST8(e + 46, (uint8_t)(1 + next() % 3));          // signal 1-3 bars
                ST8(e + 47, (uint8_t)(next() % 4));              // security type
            }
            trace_once(fmt("ScanAPs: %u virtual access points (seed %u)", count, seed));
            ipc_delay_ns = 1500000000;   // a real scan blocks ~1-2 s; the game discards results that come back in under 1 s
            reply({count, (size << 14) | 2, sb_ptr}, 2); return;
        }
    }
    // default: success with zeros, so the trace shows what is needed next
    trace_once(fmt("  (stubbed %s %04x args %08x %08x %08x %08x %08x %08x)", svcname.c_str(), id, a1, a2, a3, a4, a5, a6));
    reply({0, 0, 0});
}

// ---------------------------------------------------------------- system calls
static uint32_t heap_top = 0, linear_top = 0x14000000;

uint64_t svc_counts[64][128];                     // per thread id, per SVC number (debug report)
static uint64_t svc_serial = 0;                   // bumps on every SVC: the scheduler only re-scans threads after one
bool svc(CPU& c, uint32_t imm) {
    uint32_t* r = c.r;
    svc_counts[c.id & 63][imm & 127]++; ++svc_serial;
    auto ok = [&] { r[0] = 0; };
    auto wait = [&](std::vector<uint32_t> hs, bool all, int64_t timeout, bool isN) {
        cur->objs.clear(); for (uint32_t h : hs) { Obj* o = get(h); if (o) cur->objs.push_back(o); }
        cur->waitAll = all; cur->waitN = isN; cur->waiting = true; cur->arb_addr = 0;
        cur->wake = timeout < 0 ? -1 : now_ns + timeout;
        if (cur->objs.empty() && timeout < 0) { cur->waiting = false; r[0] = 0; }
    };
    // 60 fps option. In battles and dungeons the game targets 30 fps: after each frame it spins on the system tick until the vblank
    // counter has moved on once more. The patch ends that spin early so the next frame starts at the very next vblank.
    if (imm == 0x28 && g_fps60 && g_fps_loop_lr && r[14] == g_fps_loop_lr) {
        g_fps_obj = r[4];
        if (g_scene_vt == g_fps_scene_vt || (g_fps_extra_vt && g_scene_vt == g_fps_extra_vt)) {                                      // only scenes checked for 60 fps; everything else stays at the game's 30 fps
            LD32(r[4] + g_fps_cmp_off) ^= 1;
            if (LD32(r[4] + 0x114) == 0x3d088889) LD32(r[4] + 0x114) = 0x3c888889;   // the game's nominal frame time (hero walking) 1/30 s -> 1/60 s
        } else if (LD32(r[4] + 0x114) == 0x3c888889 && LD8(r[4] + 0x11a) == 30) LD32(r[4] + 0x114) = 0x3d088889;   // left such a scene: back to 1/30
    }
    now_ns += 2000;
    switch (imm) {
    case 0x01: {                                   // ControlMemory
        uint32_t op = r[0], a0 = r[1], a1 = r[2], size = r[3], out = a0;
        switch (op & 0xFF) {
        case 3: {                                   // allocate/commit
            if (op & 0x10000) { out = a0 ? a0 : linear_top; linear_top = std::max(linear_top, out + size); }
            else { if (!a0) out = heap_top ? heap_top : 0x08000000; heap_top = std::max(heap_top, out + size); }
            commit(out, size);
            break;
        }
        case 4: {                                   // mirror/map: make destination accessible
            if (a0) {
                commit(a0, size);
                if (a1) {
                    MEMORY_BASIC_INFORMATION mi{};
                    if (VirtualQuery(M + a1, &mi, sizeof mi) && mi.State == MEM_COMMIT)
                        memcpy(M + a0, M + a1, size);
                }
            }
            break;
        }
        case 1:                                     // free/unmap
        case 5:                                     // unmap mirror
            if (a0 && size) { VirtualFree(M + a0, size, MEM_DECOMMIT); mark_pages(a0, size, 0); }
            break;
        case 2: case 6:                             // reserve/protect: host pages remain RW
            break;
        }
        trace_once(fmt("ControlMemory op %x addr %08x peer %08x size %x perm %x -> %08x", op, a0, a1, size, r[4], out));
        ok(); r[1] = out; return false;
    }
    case 0x02: {                                   // QueryMemory
        MEMORY_BASIC_INFORMATION mi; uint32_t a = r[2];
        VirtualQuery(M + a, &mi, sizeof mi);
        r[0] = 0; r[1] = a & ~0xFFF; r[2] = (uint32_t)std::min<size_t>(mi.RegionSize, 0x10000000);
        r[3] = mi.State == MEM_COMMIT ? 3 : 0; r[4] = mi.State == MEM_COMMIT ? 5 : 0; r[5] = 0; return false;
    }
    case 0x03: printf("ExitProcess\n"); report(); exit(0);
    case 0x08: {                                   // CreateThread
        Thread* t = spawn(r[1], r[2], r[3], (int)r[0]);
        uint32_t h = make(THREAD); t->self = get(h);
        t->core = (int)r[4] == 1 ? 1 : 0;           // -2 default (app core), -1 any, 0, 1
        trace_once(fmt("CreateThread entry %08x prio %d core %d", r[1], (int)r[0], (int)r[4]));
        ok(); r[1] = h; return true;
    }
    case 0x09: cur->done = true; if (cur->self) cur->self->signaled = true; return true;
    case 0x0A: { int64_t ns = (int64_t)(r[0] | ((uint64_t)r[1] << 32)); cur->objs.clear(); cur->arb_addr = 0; cur->waiting = true; cur->wake = now_ns + std::max<int64_t>(ns, 1000); return true; }
    case 0x0B: { Thread* t = thread_of(r[1]); ok(); r[1] = t ? t->prio : cur->prio; return false; }   // GetThreadPriority
    case 0x0C: { Thread* t = thread_of(r[0]);                                                          // SetThreadPriority
        trace_once(fmt("SetThreadPriority handle %08x -> thread %d prio %d (from thread %u lr %08x)", r[0], t ? (int)t->cpu.id : -1, (int)r[1], c.id, r[14]));
        if (t) t->prio = (int)r[1]; ok(); return true; }
    case 0x13: { uint32_t h = make(MUTEX); if (r[1]) { get(h)->owner = c.id; get(h)->count = 1; } ok(); r[1] = h; return false; }
    case 0x14: { Obj* o = get(r[0]); if (o && o->count) o->count--; ok(); return true; }
    case 0x15: { uint32_t h = make(SEMAPHORE); get(h)->count = r[1]; get(h)->max = r[2]; ok(); r[1] = h; return false; }
    case 0x16: { Obj* o = get(r[1]); int prev = 0; if (o) { prev = o->count; o->count += r[2]; } ok(); r[1] = prev; return true; }
    case 0x17: { uint32_t h = make(EVENT); get(h)->reset = r[1]; ok(); r[1] = h; return false; }
    case 0x18: signal_event(r[0]); ok(); return true;
    case 0x19: { Obj* o = get(r[0]); if (o) o->signaled = false; ok(); return false; }
    case 0x1E: { uint32_t h = make(SHMEM); ok(); r[1] = h; return false; }
    case 0x1F: {                                   // MapMemoryBlock(handle, addr, ...)
        Obj* o = get(r[0]); commit(r[1], 0x3000);
        if (o && o->name == "gsp-shared") gsp_shaddr = r[1];
        if (o && o->name == "hid-shared") hid_shaddr = r[1];
        trace_once(fmt("MapMemoryBlock %s at %08x", o ? o->name.c_str() : "?", r[1]));
        ok(); return false;
    }
    case 0x20: ok(); return false;
    case 0x21: ok(); r[1] = make(ARBITER); return false;
    case 0x22: {                                   // ArbitrateAddress(arbiter, addr, type, value, ns)
        uint32_t addr = r[1], type = r[2]; int32_t val = (int32_t)r[3];
        static unsigned arb_debug_calls = 0;
        bool arb_debug = getenv("DENPA_DUMP_ARB") && arb_debug_calls++ < 120;
        ok();
        if (type == 0) {                           // signal: wake up to val waiters
            int n = val < 0 ? 1 << 30 : val;
            int requested = n;
            for (Thread* t : threads) if (n > 0 && !t->done && t->waiting && t->arb_addr == addr) { t->waiting = false; t->arb_addr = 0; t->cpu.r[0] = 0; n--; }
            if (arb_debug) { printf("[%6.3fs t%u] arb signal addr %08x value %d woke %d\n", now_ns / 1e9, c.id, addr, val, requested - n); fflush(stdout); }
            return true;
        }
        int32_t mem = (int32_t)LD32(addr);
        if (arb_debug) { printf("[%6.3fs t%u] arb wait addr %08x type %u value %d mem %d %s\n", now_ns / 1e9, c.id, addr, type, val, mem, mem < val ? "blocks" : "passes"); fflush(stdout); }
        if (mem < val) {
            if (type == 2 || type == 4) ST32(addr, mem - 1);
            cur->waiting = true; cur->arb_addr = addr; cur->objs.clear();
            cur->wake = (type >= 3) ? now_ns + (int64_t)(r[4] | ((uint64_t)r[5] << 32)) : -1;
            return true;
        }
        return false;
    }
    case 0x23: ok(); return false;
    case 0x24:
        wait({r[0]}, false, (int64_t)(r[2] | ((uint64_t)r[3] << 32)), false); return true;
    case 0x25: {
        std::vector<uint32_t> hs; for (uint32_t i = 0; i < r[2]; i++) hs.push_back(LD32(r[1] + 4 * i));
        if (getenv("DENPA_TRACE_WAITN") && svc_counts[c.id & 63][0x25] <= 4) {
            printf("[t%u] WaitSyncN n %u all %u timeout %lld lr %08x:", c.id, r[2], r[3], (long long)(r[0] | ((uint64_t)r[4] << 32)), r[14]);
            for (uint32_t h : hs) { Obj* o = get(h); printf(" %08x(%s kind %d sig %d '%s')", h, o ? "obj" : "unknown", o ? (int)o->kind : -1, o ? (int)o->signaled : 0, o ? o->name.c_str() : ""); }
            printf("\n");
        }
        wait(hs, r[3] != 0, (int64_t)(r[0] | ((uint64_t)r[4] << 32)), true); return true;
    }
    case 0x27: {                                   // DuplicateHandle: the current-thread pseudo-handle becomes a real handle to that thread
        Obj* o = r[1] == 0xFFFF8000 ? cur->self : get(r[1]);
        if (r[1] == 0xFFFF8000 && !o) { uint32_t h = make(THREAD); cur->self = get(h); ok(); r[1] = h; return false; }
        ok(); r[1] = o ? new_handle(o) : r[1]; return false;
    }
    case 0x28: now_ns += 1000; { uint64_t t = (uint64_t)(now_ns * 0.268111856); r[0] = (uint32_t)t; r[1] = (uint32_t)(t >> 32); } return false;
    case 0x2D: { std::string n((const char*)M + r[1]); trace_once("ConnectToPort " + n); ok(); r[1] = make(SESSION, n); return false; }
    case 0x32: {
        Obj* o = get(r[0]); if (o && o->kind == SESSION) ipc(o->name, r[0]); else trace_once(fmt("SendSyncRequest on bad handle %x", r[0]));
        ok();
        if (ipc_delay_ns) {   // the request takes time on hardware (e.g. a Wi-Fi scan): the reply is ready, the caller sleeps
            cur->objs.clear(); cur->arb_addr = 0; cur->waiting = true; cur->wake = now_ns + ipc_delay_ns; ipc_delay_ns = 0; return true;
        }
        return false;
    }
    case 0x35: ok(); r[1] = 0x28; return false;
    case 0x37: { Thread* t = thread_of(r[1]); ok(); r[1] = t ? t->cpu.id : c.id; return false; }        // GetThreadId
    case 0x38: ok(); r[1] = make(OTHER, "reslimit"); return false;
    case 0x39: case 0x3A: {                        // resource limit values(values*, handle, names*, count)
        for (uint32_t i = 0; i < r[3]; i++) {
            uint32_t nm = LD32(r[2] + 4 * i); uint32_t v = nm == 1 ? (imm == 0x39 ? 0x04000000 : 0) : 32;
            ST32(r[0] + 8 * i, v); ST32(r[0] + 8 * i + 4, 0);
        }
        ok(); return false;
    }
    case 0x3C: printf("svcBreak reason %u (lr %08x)\n", r[0], c.r[14]); report(); exit(4);
    case 0x3D: printf("debug: %.*s\n", (int)r[1], (const char*)M + r[0]); return false;
    default: trace_once(fmt("unknown svc %02x", imm)); ok(); return false;
    }
}

// Thumb-1 interpreter for interworking helpers and compiler-generated glue.
// Guest ARM code remains statically recompiled; this handles 16-bit Thumb
// instructions and returns to the dispatcher after each instruction.
static bool arm_cond(const CPU& c, unsigned cond) {
    switch (cond) {
    case 0: return c.z; case 1: return !c.z; case 2: return c.c; case 3: return !c.c;
    case 4: return c.n; case 5: return !c.n; case 6: return c.v; case 7: return !c.v;
    case 8: return c.c && !c.z; case 9: return !c.c || c.z;
    case 10: return c.n == c.v; case 11: return c.n != c.v;
    case 12: return !c.z && c.n == c.v; case 13: return c.z || c.n != c.v;
    case 14: return true; default: return false;
    }
}

static void thumb_unimpl(CPU& c, uint16_t op, uint32_t a) {
    printf("UNIMPLEMENTED Thumb instruction %04x at %08x (lr %08x)\n", op, a, c.r[14]);
    for (int i = 0; i < 16; ++i) printf(" r%d=%08x", i, c.r[i]); printf("\n");
    if (gx_range(c.r[4], 0x28)) { printf(" [r4]:"); for (int i = 0; i < 10; ++i) printf(" %08x", LD32(c.r[4] + i * 4)); printf("\n"); }
    report(); exit(6);
}

static void thumb(CPU& c) {
    uint32_t a = c.pc & ~1u;
    uint16_t op = LD16(a);
    if ((op & 0xF800) == 0xF000) { // Thumb-2 BL / BLX immediate pair
        uint16_t op2 = LD16(a + 2);
        bool bl = (op2 & 0xD000) == 0xD000;
        bool blx = (op2 & 0xD001) == 0xC000;
        if (bl || blx) {
            uint32_t s = (op >> 10) & 1, j1 = (op2 >> 13) & 1, j2 = (op2 >> 11) & 1;
            uint32_t i1 = !(j1 ^ s), i2 = !(j2 ^ s);
            uint32_t bits = (s << 24) | (i1 << 23) | (i2 << 22) | ((op & 0x3FF) << 12) | ((op2 & 0x7FF) << 1);
            int32_t off = (int32_t)(bits << 7) >> 7;
            c.r[14] = (a + 4) | 1u;
            uint32_t target = a + 4 + off;
            c.pc = bl ? (target | 1u) : (target & ~3u);
            return;
        }
    }
    c.pc = (a + 2) | 1u;
    unsigned rd = op & 7, rn = (op >> 3) & 7, rm = (op >> 6) & 7;
    if ((op & 0xFF00) == 0xB000) { // ADD/SUB SP, #imm7*4
        uint32_t amount = (op & 0x7F) << 2;
        c.r[13] = (op & 0x80) ? c.r[13] - amount : c.r[13] + amount; return;
    }
    if ((op & 0xE000) == 0x0000 && ((op >> 11) & 3) != 3) { // LSL/LSR/ASR immediate
        unsigned kind = (op >> 11) & 3, amount = (op >> 6) & 31, d = op & 7, source = (op >> 3) & 7;
        uint32_t v = c.r[source], out = v;
        if (kind == 0) {
            if (amount) { c.c = (v >> (32 - amount)) & 1; out = v << amount; }
        } else if (kind == 1) {
            if (!amount) amount = 32;
            c.c = amount == 32 ? (v >> 31) : ((v >> (amount - 1)) & 1);
            out = amount == 32 ? 0 : v >> amount;
        } else if (kind == 2) {
            if (!amount) amount = 32;
            c.c = amount == 32 ? (v >> 31) : ((v >> (amount - 1)) & 1);
            out = amount == 32 ? (uint32_t)(int32_t)((int32_t)v >> 31) : (uint32_t)((int32_t)v >> amount);
        }
        c.r[d] = out; nz(c, out); return;
    }
    if ((op & 0xFE00) == 0xB400 || (op & 0xFE00) == 0xBC00) { // PUSH / POP
        bool pop = (op & 0x0800) != 0, extra = (op & 0x0100) != 0;
        uint32_t list = op & 0xFF, n = 0;
        for (unsigned i = 0; i < 8; ++i) n += (list >> i) & 1;
        n += extra;
        if (!pop) {
            uint32_t sp = c.r[13] - n * 4, p = sp;
            for (unsigned i = 0; i < 8; ++i) if ((list >> i) & 1) { ST32(p, c.r[i]); p += 4; }
            if (extra) ST32(p, c.r[14]);
            c.r[13] = sp;
        } else {
            uint32_t p = c.r[13], target = 0;
            for (unsigned i = 0; i < 8; ++i) if ((list >> i) & 1) { uint32_t v = LD32(p); p += 4; c.r[i] = v; }
            if (extra) { target = LD32(p); p += 4; }
            c.r[13] = p;
            if (extra) c.pc = target;
        }
        return;
    }
    if ((op & 0xF800) == 0x4800) { // LDR literal
        uint32_t pc = (a + 4) & ~3u; unsigned d = (op >> 8) & 7;
        c.r[d] = LD32(pc + ((op & 0xFF) << 2)); return;
    }
    if ((op & 0xF000) == 0xA000) { // ADD Rd, PC/SP, #imm
        uint32_t base = (op & 0x0800) ? c.r[13] : ((a + 4) & ~3u); unsigned d = (op >> 8) & 7;
        c.r[d] = base + ((op & 0xFF) << 2); return;
    }
    if ((op & 0xF800) == 0x2000) { unsigned d = (op >> 8) & 7; c.r[d] = op & 0xFF; nz(c, c.r[d]); return; } // MOVS imm8
    if ((op & 0xF800) == 0x3000 || (op & 0xF800) == 0x3800) { // ADD/SUB imm8
        unsigned d = (op >> 8) & 7; uint32_t v = op & 0xFF, x = c.r[d];
        c.r[d] = (op & 0x0800) ? add_f(c, x, ~v, 1) : add_f(c, x, v, 0); return;
    }
    if ((op & 0xF800) == 0x2800) { // CMP imm8
        unsigned d = (op >> 8) & 7; add_f(c, c.r[d], ~(uint32_t)(op & 0xFF), 1); return;
    }
    if ((op & 0xF800) == 0xE000) { // unconditional branch
        int32_t off = (int32_t)(op & 0x7FF); if (off & 0x400) off |= ~0x7FF;
        c.pc = (uint32_t)(a + 4 + (off << 1)) | 1u; return;
    }
    if ((op & 0xF000) == 0xD000 && ((op >> 8) & 15) < 14) { // conditional branch
        unsigned cond = (op >> 8) & 15;
        if (arm_cond(c, cond)) { int32_t off = (int8_t)(op & 0xFF); c.pc = (uint32_t)(a + 4 + (off << 1)) | 1u; }
        return;
    }
    if ((op & 0xFF00) == 0xDF00) { // SVC
        if (svc(c, op & 0xFF)) return;
        return;
    }
    if ((op & 0xFC00) == 0x4400) { // high-register ADD/CMP/MOV/BX/BLX
        unsigned kind = (op >> 8) & 3;
        unsigned src = ((op >> 3) & 7) | ((op >> 3) & 8);
        unsigned dst = (op & 7) | ((op >> 4) & 8);
        // reading PC here gives the instruction address + 4, NOT word-aligned (only ADR / LDR literal align it)
        uint32_t x = src == 15 ? a + 4 : c.r[src];
        if (kind == 0) {
            uint32_t y = dst == 15 ? a + 4 : c.r[dst];
            uint32_t v = y + x; if (dst == 15) c.pc = (v & ~1u) | 1u; else c.r[dst] = v;   // ADD/MOV to PC stay in Thumb (ARMv6)
        } else if (kind == 1) {
            uint32_t y = dst == 15 ? a + 4 : c.r[dst]; add_f(c, y, ~x, 1);
        } else if (kind == 2) {
            if (dst == 15) c.pc = (x & ~1u) | 1u; else c.r[dst] = x;
        } else {
            uint32_t target = src == 15 ? a + 4 : c.r[src];
            if (op & 0x0080) c.r[14] = (a + 2) | 1u;
            c.pc = target;
        }
        return;
    }
    if ((op & 0xF800) == 0x1800) { // ADD/SUB register or imm3
        unsigned imm = (op >> 10) & 1, sub = (op >> 9) & 1;
        uint32_t rhs = imm ? ((op >> 6) & 7) : c.r[rm], lhs = c.r[rn];
        c.r[rd] = sub ? add_f(c, lhs, ~rhs, 1) : add_f(c, lhs, rhs, 0); return;
    }
    if ((op & 0xFC00) == 0x4000) { // ALU register operations
        uint32_t x = c.r[rd], y = c.r[(op >> 3) & 7], v = 0; unsigned kind = (op >> 6) & 15;
        switch (kind) {
        case 0: v = x & y; nz(c, v); break; case 1: v = x ^ y; nz(c, v); break;
        case 2: v = sh_reg(0, x, y, c.c); nz(c, v); break; case 3: v = sh_reg(1, x, y, c.c); nz(c, v); break;
        case 4: v = sh_reg(2, x, y, c.c); nz(c, v); break; case 5: v = add_f(c, x, y, c.c); break;
        case 6: v = add_f(c, x, ~y, c.c); break; case 7: v = sh_reg(3, x, y, c.c); nz(c, v); break;
        case 8: v = x & y; nz(c, v); return; case 9: v = add_f(c, ~y, 0, 1); break;
        case 10: add_f(c, x, ~y, 1); return; case 11: add_f(c, x, y, 0); return;
        case 12: v = x | y; nz(c, v); break; case 13: v = x * y; nz(c, v); break;
        case 14: v = x & ~y; nz(c, v); break; case 15: v = ~y; nz(c, v); break;
        }
        c.r[rd] = v; return;
    }
    if ((op & 0xF200) == 0x5000) { // register-offset loads/stores
        unsigned kind = (op >> 9) & 7; uint32_t ea = c.r[rn] + c.r[rm];
        switch (kind) {
        case 0: ST32(ea, c.r[rd]); break; case 1: ST16(ea, c.r[rd]); break;
        case 2: ST8(ea, c.r[rd]); break; case 3: c.r[rd] = (uint32_t)(int32_t)(int8_t)LD8(ea); break;
        case 4: c.r[rd] = LD32(ea); break; case 5: c.r[rd] = LD16(ea); break;
        case 6: c.r[rd] = LD8(ea); break; case 7: c.r[rd] = (uint32_t)(int32_t)(int16_t)LD16(ea); break;
        }
        return;
    }
    if ((op & 0xE000) == 0x6000) { // immediate-offset word/byte/halfword transfer
        bool byte = (op & 0x1000) != 0, load = (op & 0x0800) != 0; unsigned imm5 = (op >> 6) & 31;
        uint32_t ea = c.r[rn] + imm5 * (byte ? 1 : 4);
        if (load) c.r[rd] = byte ? LD8(ea) : LD32(ea);
        else if (byte) ST8(ea, c.r[rd]); else ST32(ea, c.r[rd]);
        return;
    }
    if ((op & 0xF000) == 0x8000) { // immediate-offset halfword transfer
        bool load = (op & 0x0800) != 0; unsigned imm5 = (op >> 6) & 31;
        uint32_t ea = c.r[rn] + imm5 * 2;
        if (load) c.r[rd] = LD16(ea); else ST16(ea, c.r[rd]);
        return;
    }
    if ((op & 0xF000) == 0x9000) { // SP-relative transfer
        unsigned d = (op >> 8) & 7; uint32_t ea = c.r[13] + ((op & 0xFF) << 2);
        if (op & 0x0800) c.r[d] = LD32(ea); else ST32(ea, c.r[d]);
        return;
    }
    if ((op & 0xF000) == 0xC000) { // STMIA/LDMIA
        bool load = (op & 0x0800) != 0; unsigned base = (op >> 8) & 7;
        uint32_t list = op & 0xFF, p = c.r[base]; unsigned count = 0;
        for (unsigned i = 0; i < 8; ++i) if ((list >> i) & 1) {
            if (load) c.r[i] = LD32(p); else ST32(p, c.r[i]);
            p += 4; count++;
        }
        if (!load || !(list & (1u << base))) c.r[base] += count * 4;
        return;
    }
    thumb_unimpl(c, op, a);
}

// ---------------------------------------------------------------- vblank
// DENPA_WATCH_HID=1: log which parts of the HID shared memory the guest reads (page is NOACCESS + single-step).
static uint32_t hidwatch_page = 0; static bool hidwatch_stepping = false; static std::set<std::string> hidwatch_seen;
static LONG CALLBACK hidwatch_handler(EXCEPTION_POINTERS* e) {
    DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION && hidwatch_page) {
        uint64_t host = e->ExceptionRecord->ExceptionInformation[1];
        if (host >= (uint64_t)M + hidwatch_page && host < (uint64_t)M + hidwatch_page + 0x1000) {
            uint32_t off = (uint32_t)(host - (uint64_t)M - hidwatch_page);
            static uint32_t wlo = 0x108, whi = 0x1A8;               // DENPA_WATCH_READ=<addr>:<len> watches another guest range
            static bool winit = false; if (!winit) { winit = true; if (const char* w = getenv("DENPA_WATCH_READ")) { uint32_t a = strtoul(w, nullptr, 16); const char* c2 = strchr(w, ':'); uint32_t n = c2 ? strtoul(c2 + 1, nullptr, 0) : 4; wlo = a & 0xFFF; whi = wlo + n; } }
            if (cur && off >= wlo && off < whi && !e->ExceptionRecord->ExceptionInformation[0]) {   // guest reads of the watched range (host writes are ignored)
                std::string key = fmt("%s +%03x pc %08x", e->ExceptionRecord->ExceptionInformation[0] ? "write" : "read", off & ~7u, cur->cpu.pc);
                if (hidwatch_seen.insert(key).second && hidwatch_seen.size() < 200) { printf("[hidwatch] %s (thread %u lr %08x)\n", key.c_str(), cur->cpu.id, cur->cpu.r[14]); fflush(stdout); }
            }
            DWORD old; VirtualProtect(M + hidwatch_page, 0x1000, PAGE_READWRITE, &old);
            e->ContextRecord->EFlags |= 0x100; hidwatch_stepping = true;      // single-step over the access, then re-protect
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (code == EXCEPTION_SINGLE_STEP && hidwatch_stepping) {
        hidwatch_stepping = false; DWORD old; VirtualProtect(M + hidwatch_page, 0x1000, PAGE_NOACCESS, &old);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
// DENPA_WATCH_CPU=<hex address>: report the guest thread/PCs whenever the CPU writes that page (re-armed every 60 vblanks)
static LONG CALLBACK watch_handler(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != STATUS_GUARD_PAGE_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    uint64_t host = e->ExceptionRecord->ExceptionInformation[1];
    static int hits = 0;
    if (hits++ < 12 && cur) {
        printf("[vblank %u] CPU %s guest %08llx: thread %u chunk pc %08x lr %08x r0-r3 %08x %08x %08x %08x\n", vblanks,
            e->ExceptionRecord->ExceptionInformation[0] ? "write" : "read", (unsigned long long)(host - (uint64_t)M), cur->cpu.id, cur->cpu.pc, cur->cpu.r[14],
            cur->cpu.r[0], cur->cpu.r[1], cur->cpu.r[2], cur->cpu.r[3]);
        fflush(stdout);
    }
    return EXCEPTION_CONTINUE_EXECUTION;                    // the guard bit is cleared by the fault itself
}
static void watch_arm() {
    static uint32_t addr = 0; static bool init = false;
    if (!init) { init = true; if (const char* w = getenv("DENPA_WATCH_CPU")) { addr = strtoul(w, nullptr, 16); AddVectoredExceptionHandler(1, watch_handler); } }
    if (!addr || (vblanks % 60 && vblanks > 60)) return;
    DWORD old; BOOL ok = VirtualProtect(M + (addr & ~0xFFFu), 0x1000, PAGE_READWRITE | PAGE_GUARD, &old);
    static int said = 0; if (said++ < 2) printf("watch: guard on %08x %s (old protection %lx, error %lu)\n", addr & ~0xFFFu, ok ? "set" : "FAILED", old, ok ? 0 : GetLastError());
}
// Frame-time statistics (DENPA_FRAMESTATS=1): host time between consecutive vblanks while running unthrottled.
static double g_pace_wait_ms = 0;
static std::vector<float> frame_ms; static int64_t paint_ticks = 0, paint_max = 0, paint_count = 0;
static void frame_stats_tick() {
    static LARGE_INTEGER last{}, freq{}; LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    if (last.QuadPart) { float ms = (float)((now.QuadPart - last.QuadPart) * 1000.0 / freq.QuadPart); frame_ms.push_back(ms); if (prof_on) { static uint64_t prev[12]; LARGE_INTEGER ff; QueryPerformanceFrequency(&ff); if (ms > 25.0f) { printf("  [v%u %.1f ms]", vblanks, ms); for (int k : {0,1,2,7,3,5}) printf(" %s %.1f", prof_names[k], (prof_ticks[k]-prev[k]) * 1000.0 / ff.QuadPart); printf(" pace-wait %.1f\n", g_pace_wait_ms); } memcpy(prev, prof_ticks, sizeof prev); } if ((ms > 25.0f && getenv("DENPA_FRAMESTATS")[0] == '2') || (getenv("DENPA_FRAMESTATS")[0] == '3' && vblanks >= 2300 && vblanks < 2360)) printf("slow frame %u: %.1f ms\n", vblanks, ms); }
    last = now;
}
static void frame_stats_report() {
    if (paint_count) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); printf(" paint (UpdateWindow): avg %.2f ms, max %.2f ms over %lld frames\n", paint_ticks * 1000.0 / f.QuadPart / paint_count, paint_max * 1000.0 / f.QuadPart, (long long)paint_count); }
    if (frame_ms.size() < 100) return;
    std::vector<float> v(frame_ms.begin() + 30, frame_ms.end()); std::sort(v.begin(), v.end());
    double sum = 0; for (float x : v) sum += x; size_t over = 0; for (float x : v) if (x > 16.667f) ++over;
    printf(" frame times (ms): avg %.2f  p50 %.2f  p95 %.2f  p99 %.2f  max %.2f  over 16.7ms: %zu of %zu (%.1f%%)\n", sum / v.size(), v[v.size() / 2], v[v.size() * 95 / 100], v[v.size() * 99 / 100], v.back(), over, v.size(), 100.0 * over / v.size());
}
// Frame pacing: every vblank waits for an absolute wall-clock deadline (QPC), so frames are evenly spaced.
// Sleep() with 1 ms timer resolution until ~1.5 ms before the deadline, then spin. If we fall far behind we
// re-base instead of running a burst of catch-up frames.
static void pace_vblank() {
    static bool headless = getenv("DENPA_HEADLESS") != nullptr && !getenv("DENPA_PACE");
    if (headless) return;
    static LARGE_INTEGER freq{}; static int64_t deadline = 0; static bool init = false;
    static HANDLE timer = nullptr;
    if (!init) {
        // Windows 11 stretches Sleep()/timers of processes it considers "background" (up to ~15 ms): opt out of that.
        struct PPT { ULONG Version, ControlMask, StateMask; } ppt = {1, 5 /*EXECUTION_SPEED | IGNORE_TIMER_RESOLUTION*/, 0};
        SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
        SetProcessInformation(GetCurrentProcess(), (PROCESS_INFORMATION_CLASS)4 /*ProcessPowerThrottling*/, &ppt, sizeof ppt);
        timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /*CREATE_WAITABLE_TIMER_HIGH_RESOLUTION*/, TIMER_ALL_ACCESS);
    }
    if (!init) { init = true; QueryPerformanceFrequency(&freq); timeBeginPeriod(1); LARGE_INTEGER n; QueryPerformanceCounter(&n); deadline = n.QuadPart; }
    int64_t period = freq.QuadPart * 16666667LL / 1000000000LL;
    if (fast_forward_active()) {
        if (g_opt.fast_forward_speed <= 0.0f) { LARGE_INTEGER n; QueryPerformanceCounter(&n); deadline = n.QuadPart; return; }
        period = (int64_t)(period / g_opt.fast_forward_speed);
    }
    deadline += period;
    LARGE_INTEGER n, w0; QueryPerformanceCounter(&w0); n = w0;
    if (n.QuadPart > deadline + period * 6) { deadline = n.QuadPart; return; }          // way behind: re-base
    const int64_t slack = freq.QuadPart * 3 / 2000;                                       // 1.5 ms
    for (;;) {
        QueryPerformanceCounter(&n); int64_t left = deadline - n.QuadPart;
        if (left <= 0) break;
        if (left > slack + freq.QuadPart / 1000) {
            if (timer) { LARGE_INTEGER due; due.QuadPart = -(left - slack) * 10000000LL / freq.QuadPart; SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE); WaitForSingleObject(timer, 20); }
            else Sleep(1);
        } else YieldProcessor();
    }
    QueryPerformanceCounter(&n); g_pace_wait_ms = (n.QuadPart - w0.QuadPart) * 1000.0 / freq.QuadPart;
}
// Console clock: the shared page's DATETIME_0 holds milliseconds since 1900-01-01 (local time) and the system tick
// at which it was taken; the game adds the ticks elapsed since. Updated every frame from the PC's clock.
static void clock_tick() {
    FILETIME utc, local; GetSystemTimeAsFileTime(&utc); FileTimeToLocalFileTime(&utc, &local);
    uint64_t ms1601 = (((uint64_t)local.dwHighDateTime << 32) | local.dwLowDateTime) / 10000;
    uint64_t ms1900 = ms1601 - 9435484800000ull;                        // 1601-01-01 -> 1900-01-01
    if (const char* fake = getenv("DENPA_DATE_OFFSET_DAYS")) ms1900 += (int64_t)atoi(fake) * 86400000ll;
    uint64_t tick = (uint64_t)(now_ns * 0.268111856);
    memcpy(M + 0x1FF81020, &ms1900, 8); memcpy(M + 0x1FF81028, &tick, 8);
    uint64_t coef = 268111856ull, zero = 0; memcpy(M + 0x1FF81030, &coef, 8); memcpy(M + 0x1FF81038, &zero, 8);
}
static void vblank() {
    vblanks++;
    if (g_gfx_pending && pica_gl_ready()) apply_graphics_now();
    if (const char* pk = getenv("DENPA_PEEK")) {                    // testing: DENPA_PEEK=<hex addr>:<words> prints guest words every 30 vblanks
        if (vblanks % 30 == 0) { uint32_t a = strtoul(pk, (char**)&pk, 16); int n = *pk == ':' ? atoi(pk + 1) : 8; printf("[peek v%u %08x]", vblanks, a); for (int i = 0; i < n; ++i) printf(" %08x", page_committed[(a + 4 * i) >> 12] ? LD32(a + 4 * i) : 0); printf("\n"); }
    }
    if (const char* md = getenv("DENPA_MEMDUMP")) {                  // testing: DENPA_MEMDUMP=<vblank>[,<vblank>...] writes the app heap to build\heap_<vblank>.bin
        for (const char* q = md; *q; ) { unsigned v = (unsigned)strtoul(q, (char**)&q, 10); if (v == vblanks) { FILE* f = fopen(fmt("build\\heap_%u.bin", v).c_str(), "wb"); if (f) { static uint8_t zero[4096]; for (uint32_t pg = 0x08000; pg < 0x0C000; ++pg) fwrite(page_committed[pg] ? M + ((uint64_t)pg << 12) : zero, 1, 4096, f); fclose(f); } } if (*q == ',') ++q; else break; }
    }
    clock_tick();
    denpa_import_tick(vblanks);
    warp_tick(vblanks);
    { static bool uvlog = getenv("DENPA_UVLOG") != nullptr; if (uvlog) printf("VB %u\n", vblanks); }
    if (const char* pf = getenv("DENPA_PROFILE_FROM")) if (vblanks == (unsigned)atoi(pf)) { memset(prof_ticks, 0, sizeof prof_ticks); memset(prof_calls, 0, sizeof prof_calls); prof_chunks.clear(); prof_entries.clear(); prof_order.clear(); prof_count.clear(); pica_gl_prof_reset(); }
    cam_tick();
    if (const char* wr = getenv("DENPA_WATCH_READ")) {
        static const unsigned from = getenv("DENPA_WATCH_FROM") ? (unsigned)atoi(getenv("DENPA_WATCH_FROM")) : 31;
        if (!hidwatch_page && vblanks >= from) {
            AddVectoredExceptionHandler(1, hidwatch_handler); hidwatch_page = strtoul(wr, nullptr, 16) & ~0xFFFu;
            DWORD old; VirtualProtect(M + hidwatch_page, 0x1000, PAGE_NOACCESS, &old); printf("read-watch armed on %08x\n", hidwatch_page);
        }
    } else if (getenv("DENPA_WATCH_HID") && hid_shaddr && !hidwatch_page && vblanks > 30) {
        AddVectoredExceptionHandler(1, hidwatch_handler); hidwatch_page = hid_shaddr & ~0xFFFu;
        DWORD old; VirtualProtect(M + hidwatch_page, 0x1000, PAGE_NOACCESS, &old); printf("hidwatch armed on %08x\n", hidwatch_page);
    }
    watch_arm();
    {   // DENPA_TRACE_FRAME=<n> or <first>-<last>: log every draw in those frames
        static unsigned tf = 0, tl = 0; static bool parsed = false;
        if (!parsed) { parsed = true; if (const char* s = getenv("DENPA_TRACE_FRAME")) { tf = (unsigned)atoi(s); const char* d = strchr(s, '-'); tl = d ? (unsigned)atoi(d + 1) : tf; } }
        if (tf && pica_gl_ready()) {
            if (vblanks == tf) {
                printf("=== trace frame %u begins ===\n", tf); pica_gl_trace(true);
                if (const char* fr = getenv("DENPA_FIND_FLOAT")) {          // "lo,hi": list guest words holding |float| in range
                    float lo = (float)atof(fr), hi = (float)atof(strchr(fr, ',') ? strchr(fr, ',') + 1 : fr); unsigned found = 0;
                    for (uint64_t a = 0x08000000; a < 0x20000000 && found < 60;) {
                        MEMORY_BASIC_INFORMATION mbi{}; if (!VirtualQuery(M + a, &mbi, sizeof mbi)) break;
                        uint64_t end = (uint8_t*)mbi.BaseAddress - M + mbi.RegionSize;
                        if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
                            for (uint64_t p = a & ~3ull; p + 4 <= end && found < 60; p += 4) {
                                float f; memcpy(&f, M + p, 4); f = fabsf(f);
                                if (f >= lo && f <= hi) {
                                    found++; printf("  float %g at %08llx:", f, p);
                                    for (int k = -6; k < 10; ++k) { float g; memcpy(&g, M + p + k * 4, 4); printf(" %g", g); }
                                    printf("\n");
                                }
                            }
                        a = end;
                    }
                }
            }
            else if (vblanks > tf && vblanks <= tl) printf("=== frame %u ===\n", vblanks);
            else if (vblanks == tl + 1) { printf("=== trace frame ends ===\n"); pica_gl_trace(false); }
        }
    }
    display_update();
    if (gsp_shaddr && gsp_event) {
        uint32_t q = gsp_shaddr;                   // thread 0 interrupt queue: u8 cur, u8 count, ...
        for (int id : {2, 3}) {                    // PDC0, PDC1
            uint8_t cur_i = LD8(q), n = LD8(q + 1);
            if (n < 0x34) { LD8(q + 0xC + (cur_i + n) % 0x34) = (uint8_t)id; LD8(q + 1) = n + 1; }
        }
        signal_event(gsp_event);
    }
}
static void audio_init() {
    if (getenv("DENPA_HEADLESS") || getenv("DENPA_MUTE")) return;
    WAVEFORMATEX format{}; format.wFormatTag = WAVE_FORMAT_PCM; format.nChannels = 2;
    format.nSamplesPerSec = audio_sample_rate; format.wBitsPerSample = 16;
    format.nBlockAlign = 4; format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
    MMRESULT result = waveOutOpen(&audio_device, WAVE_MAPPER, &format, 0, 0, CALLBACK_NULL);
    if (result != MMSYSERR_NOERROR) { audio_device = nullptr; trace_once(fmt("Windows audio unavailable (%u)", result)); }
}
static std::vector<int16_t> wav_capture;                 // DENPA_AUDIO_WAV=<file>: everything mixed, written at exit
static void audio_submit_raw(const int16_t* samples);
static void audio_submit(const int16_t* samples) {
    if (getenv("DENPA_AUDIO_LAG")) {                     // how far audio production runs behind real time (the cushion that would be needed)
        static LARGE_INTEGER f{}, t0{}; static uint64_t n = 0; static double worst = 0, best = 1e9, mx = 0; LARGE_INTEGER now; QueryPerformanceCounter(&now);
        if (!f.QuadPart) { QueryPerformanceFrequency(&f); t0 = now; }
        if (++n > 400) {
            double lag = (double)(now.QuadPart - t0.QuadPart) / f.QuadPart * 1000.0 - (double)n * 160.0 / audio_sample_rate * 1000.0;
            static double base = lag; static bool have = false; if (!have) { have = true; base = lag; }
            double rel = lag - base; worst = std::max(worst, rel); best = std::min(best, rel); mx = std::max(mx, rel);
            if (n % 204 == 0) { printf("audio lag (ms) vblank %u: drift %.1f, worst this second %.1f, best %.1f, overall worst %.1f\n", vblanks, rel, worst, best, mx); worst = -1e9; best = 1e9; }
        }
    }
    // Keep a ~40 ms cushion queued against pacing jitter. When the device ran dry (start, fast-forward, a stall),
    // refill the cushion with silence and fade the sound back in, or every later frame plays late and clicks.
    static unsigned fade_in = 0;
    if (audio_device && !fast_forward_active()) {
        unsigned queued = 0;
        for (AudioSlot& s : audio_slots) if (s.prepared && !(s.header.dwFlags & WHDR_DONE)) ++queued;
        // Each slot is 160 frames = 4.9 ms. Emulation sometimes falls behind real time for 50-100 ms (heavy battle frames);
        // the queue then runs dry and the music crackles. After every dry spell the cushion grows (up to ~150 ms).
        static unsigned cushion = 8, refills = 0;
        if (queued < 2) {
            static unsigned last_refill_vb = 0; ++refills;
            const bool jump = vblanks > last_refill_vb + 600 || vblanks < last_refill_vb;      // state load / first start: not a real stall
            if (refills > 1 && !jump) cushion = std::min(cushion + cushion / 2 + 2, 30u);
            last_refill_vb = vblanks;
            if (getenv("DENPA_AUDIO_LOG")) printf("audio refill %u at vblank %u (queued %u), cushion now %u slots\n", refills, vblanks, queued, cushion);
            int16_t silence[320]{}; for (unsigned i = 0; i < cushion; ++i) audio_submit_raw(silence); fade_in = 4;
        }
    }
    if (fade_in) {
        int16_t faded[320];
        for (int i = 0; i < 320; ++i) { float k = ((4 - fade_in) * 160 + i / 2) / (4.0f * 160); faded[i] = (int16_t)(samples[i] * k); }
        --fade_in; audio_submit_raw(faded); return;
    }
    audio_submit_raw(samples);
}
static void audio_submit_raw(const int16_t* samples) {
    if (getenv("DENPA_AUDIO_WAV")) wav_capture.insert(wav_capture.end(), samples, samples + 320);
    if (!audio_device || fast_forward_active()) return;
    for (unsigned n = 0; n < 64; ++n) {
        AudioSlot& slot = audio_slots[(audio_slot_index + n) & 63];
        if (slot.prepared && !(slot.header.dwFlags & WHDR_DONE)) continue;
        if (slot.prepared) { waveOutUnprepareHeader(audio_device, &slot.header, sizeof slot.header); slot.prepared = false; }
        memcpy(slot.samples, samples, sizeof slot.samples);
        slot.header = WAVEHDR{}; slot.header.lpData = (LPSTR)slot.samples; slot.header.dwBufferLength = sizeof slot.samples;
        if (waveOutPrepareHeader(audio_device, &slot.header, sizeof slot.header) != MMSYSERR_NOERROR) return;
        slot.prepared = true;
        if (waveOutWrite(audio_device, &slot.header, sizeof slot.header) != MMSYSERR_NOERROR) {
            waveOutUnprepareHeader(audio_device, &slot.header, sizeof slot.header); slot.prepared = false; return;
        }
        audio_slot_index = (audio_slot_index + n + 1) & 63;
        return;
    }
    ++audio_dropped;
}
static void audio_close() {
    if (const char* wp = getenv("DENPA_AUDIO_WAV")) if (!wav_capture.empty()) {
        FILE* f = fopen(wp, "wb");
        if (f) {
            uint32_t data = (uint32_t)(wav_capture.size() * 2), rate = audio_sample_rate, riff = 36 + data, fmtlen = 16, byterate = rate * 4;
            uint16_t pcm = 1, ch = 2, align = 4, bits = 16;
            fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f); fwrite(&fmtlen, 4, 1, f);
            fwrite(&pcm, 2, 1, f); fwrite(&ch, 2, 1, f); fwrite(&rate, 4, 1, f); fwrite(&byterate, 4, 1, f);
            fwrite(&align, 2, 1, f); fwrite(&bits, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
            fwrite(wav_capture.data(), 2, wav_capture.size(), f); fclose(f);
        }
    }
    if (!audio_device) return;
    waveOutReset(audio_device);
    for (auto& slot : audio_slots) if (slot.prepared) waveOutUnprepareHeader(audio_device, &slot.header, sizeof slot.header);
    waveOutClose(audio_device); audio_device = nullptr;
}
static uint32_t dsp32(uint32_t a) { uint32_t v = LD32(a); return (v << 16) | (v >> 16); }
static void st_dsp32(uint32_t a, uint32_t v) { ST32(a, (v << 16) | (v >> 16)); }
static uint32_t audio_buffer_va(uint32_t address, uint32_t bytes) {
    if (address >= 0x20000000 && address < 0x28000000) {
        uint32_t off = address - 0x20000000;
        uint32_t linear = 0x14000000 + off, heap = 0x08000000 + off;
        if (gx_range(linear, bytes)) return linear;
        if (gx_range(heap, bytes)) return heap;
    }
    return gx_range(address, bytes) ? address : 0;
}
// ---- DSP source model (follows the hardware DSP's behaviour as observed from the game side)
// Each source has a configuration block (192 bytes) written by the game, a 4-entry buffer queue plus an "embedded"
// buffer, and a status block written back by the DSP. Dirty bits in the first word say what the game changed.
struct DspBuf {
    uint32_t phys = 0, len = 0; unsigned format = 0, channels = 1;
    uint16_t ps = 0; int16_t yn[2]{}; bool adpcm_dirty = false, looping = false, from_queue = false; uint16_t id = 0;
};
struct DspSource {
    bool enabled = false; uint16_t sync = 0; float rate = 1.0f, gain[4]{}; int16_t coefs[16]{};
    unsigned format = 0, channels = 1; int16_t hist[2]{};
    std::deque<DspBuf> queue;
    bool has_cur = false; DspBuf cur; std::vector<int16_t> pcm; uint32_t cur_frames = 0; double pos = 0;
    uint32_t dec_upto = 0, cur_va = 0;                   // frames of `pcm` decoded so far; guest address of the data
    uint16_t cur_id = 0, last_id = 0; bool buffer_update = false;
    bool format_known = false;                           // the game has set the format since start/state load (older states stored a wrong one)
    double st_sq = 0, st_abs = 0, st_diff = 0, st_last = 0, st_peak = 0; uint64_t st_n = 0;   // DENPA_DSP_LOG: per-source statistics
};
static DspSource dsp_src[24];
static bool dsp_real_audio_seen = false;                 // once a game source plays, the title-BGM fallback stays off

// Start a buffer: locate its memory. The samples themselves are decoded lazily (dsp_ensure) as playback reaches
// them, because streaming games keep filling a buffer while the DSP is already playing the start of it.
// Fallback for sources whose format is not known yet (older save states): look at the data. DSP-ADPCM is 8-byte
// frames whose header byte is (coefficient index 0-7) << 4 | scale 0-12, which PCM almost never matches for long.
static unsigned dsp_guess_format(const DspBuf& b, unsigned configured, unsigned channels, bool known) {
    static const int mode = getenv("DENPA_FMT_MODE") ? atoi(getenv("DENPA_FMT_MODE")) : 0;   // 0 = trust the configuration, 2 = old guess
    if ((mode != 2 && known) || !b.len) return configured;
    uint32_t frames = (b.len + 13) / 14, check = std::min<uint32_t>(frames, 64);
    uint32_t va = audio_buffer_va(b.phys, check * 8);
    if (!va) return configured;
    bool adpcm = true; unsigned nonzero = 0;
    for (uint32_t f = 0; f < check && adpcm; ++f) { uint8_t h = LD8(va + f * 8); if ((h & 0x80) || (h & 15) > 12) adpcm = false; if (h) ++nonzero; }
    if (adpcm && (nonzero || check < 4)) return 2;
    if (adpcm) return configured;                               // silence: any format plays it as silence
    return configured == 2 ? 1 : configured;                    // not ADPCM: keep PCM8/PCM16 as configured, default PCM16
}
static void dsp_decode_buffer(DspSource& s, const DspBuf& b) {
    if (getenv("DENPA_DSP_LOG") && s.pcm.size() >= 10000 && s.dec_upto >= 10000) {     // quality probe: smooth music has a low diff/abs ratio
        double ma = 0, md = 0; for (uint32_t i = 0; i + 1 < s.dec_upto; ++i) { ma += abs(s.pcm[i]); md += abs(s.pcm[i + 1] - s.pcm[i]); }
        static int q = 0; if (q++ < 30) printf("DSP prev buffer %u decoded %u diff/abs %.2f\n", s.cur_id, s.dec_upto, md / (ma + 1e-9));
    }
    s.pcm.clear(); s.cur_frames = 0; s.dec_upto = 0; s.cur_va = 0;
    if (!b.len || b.len > 0x400000) return;
    unsigned ch = b.channels;
    uint64_t bytes = b.format == 2 ? (uint64_t)((b.len + 13) / 14) * 8 : (uint64_t)b.len * ch * (b.format == 1 ? 2 : 1);
    s.cur_va = audio_buffer_va(b.phys, (uint32_t)bytes);
    if (!s.cur_va) return;
    s.pcm.assign((size_t)b.len * ch, 0);
    if (b.format == 2 && b.adpcm_dirty) { s.hist[0] = b.yn[0]; s.hist[1] = b.yn[1]; }
    s.cur_frames = b.len;
    static int logged = 0;
    if (getenv("DENPA_DSP_LOG") && logged++ < 400)
        printf("DSP buffer id %u phys %08x len %u fmt %u ch %u loop %d queue %d yn %d %d dirty %d ps %04x coefs %d %d %d %d %d %d\n", b.id, b.phys, b.len, b.format, b.channels, b.looping, b.from_queue, b.yn[0], b.yn[1], b.adpcm_dirty, b.ps, s.coefs[0], s.coefs[1], s.coefs[2], s.coefs[3], s.coefs[4], s.coefs[5]);
}
// Decode (from guest memory, as it is right now) every frame of the current buffer up to and including `upto`.
static void dsp_ensure(DspSource& s, uint32_t upto) {
    if (upto >= s.cur_frames) upto = s.cur_frames - 1;
    const DspBuf& b = s.cur; unsigned ch = b.channels; uint32_t va = s.cur_va;
    if (getenv("DENPA_DSP_LOG") && s.dec_upto == 0 && b.len == 14336) {
        static int n = 0; if (n++ < 12) { printf("DSP stream buffer %08x (va %08x) at first use:", b.phys, va); for (int i = 0; i < 24; ++i) printf(" %02x", LD8(va + i)); printf("\n"); }
    }
    if (getenv("DENPA_DSP_LOG") && s.dec_upto == 0 && b.format != 2 && b.len > 400) {
        static int n = 0; if (n++ < 14) { printf("DSP raw fmt %u ch %u len %u rate %.2f at first use (va %08x):", b.format, b.channels, b.len, s.rate, va); for (int i = 0; i < 48; ++i) printf(" %02x", LD8(va + i)); printf("\n"); }
    }
    if (b.format == 2) {                                   // DSP-ADPCM: 8-byte frames = header + 14 nibbles
        int h1 = s.hist[0], h2 = s.hist[1];
        for (uint32_t i = s.dec_upto; i <= upto; ++i) {
            uint32_t frame = i / 14, n = i % 14; uint8_t head = LD8(va + frame * 8);
            int coef = (head >> 4) & 7, scale = 1 << (head & 15);
            uint8_t packed = LD8(va + frame * 8 + 1 + n / 2);
            int nib = (n & 1) ? packed & 15 : packed >> 4; if (nib & 8) nib -= 16;
            int v = ((nib * scale) << 11) + s.coefs[coef * 2] * h1 + s.coefs[coef * 2 + 1] * h2 + 1024;
            v >>= 11; v = std::clamp(v, -32768, 32767);
            h2 = h1; h1 = v; s.pcm[i] = (int16_t)v;
        }
        s.hist[0] = (int16_t)h1; s.hist[1] = (int16_t)h2;
    } else if (b.format == 1) {
        for (size_t i = (size_t)s.dec_upto * ch; i < ((size_t)upto + 1) * ch; ++i) s.pcm[i] = (int16_t)LD16(va + i * 2);
    } else {
        for (size_t i = (size_t)s.dec_upto * ch; i < ((size_t)upto + 1) * ch; ++i) s.pcm[i] = (int16_t)((int8_t)LD8(va + i) * 256);
    }
    s.dec_upto = upto + 1;
}

// Parse one source's configuration (consumes the dirty bits) and produce its 160 output frames into `mixed`.
static void dsp_run_source(unsigned idx, uint32_t cfg, uint32_t coefs_addr, uint32_t status, float (*mixed)[2]) {
    DspSource& s = dsp_src[idx];
    uint32_t dirty = LD32(cfg);
    if (dirty) {
        // Dirty bits (as in the DSP's shared structure): 0 format, 1 mono/stereo, 2 ADPCM coefficients, 3 partial embedded
        // buffer, 4 partial reset, 16 enable, 18 rate, 19 buffer queue, 25..27 gains, 28 sync, 29 reset, 30 embedded buffer.
        if (dirty & (1u << 29)) { s = DspSource{}; }                      // reset
        if (dirty & (1u << 4)) {                                          // partial reset: a new sound takes over this source at once
            s.queue.clear(); if (s.has_cur) { s.has_cur = false; s.pos = 0; s.hist[0] = s.hist[1] = 0; }
        }
        if (dirty & (1u << 16)) s.enabled = LD8(cfg + 160) != 0;
        if (dirty & (1u << 28)) s.sync = LD16(cfg + 162);
        if (dirty & (1u << 18)) { memcpy(&s.rate, M + cfg + 52, 4); if (!(s.rate > 0.0f && s.rate < 16.0f)) s.rate = 1.0f; }
        if (dirty & (1u << 2)) for (unsigned i = 0; i < 16; ++i) s.coefs[i] = (int16_t)LD16(coefs_addr + i * 2);
        if (dirty & (1u << 25)) memcpy(s.gain, M + cfg + 4, 16);          // gain of mix 0 (main output): L, R, rear L, rear R
        // Embedded buffer block (+0xAC): u32 phys, u32 length, u16 flags (bits 0-1 channels, 2-3 format: 0 PCM8, 1 PCM16,
        // 2 ADPCM), u16 ps, s16 yn[2], u16 flags (bit 0 ADPCM state valid, bit 1 looping), u16 buffer id.
        const uint16_t flags1 = LD16(cfg + 0xB4), flags2 = LD16(cfg + 0xBC);
        if (dirty & ((1u << 0) | (1u << 30))) { s.format = (flags1 >> 2) & 3; s.format_known = true; }
        if (dirty & ((1u << 1) | (1u << 30))) s.channels = (flags1 & 3) == 2 ? 2 : 1;
        if (dirty & (1u << 30)) {                                         // embedded buffer
            DspBuf b; b.phys = dsp32(cfg + 172); b.len = dsp32(cfg + 176); b.format = s.format; b.channels = s.channels;
            b.ps = LD16(cfg + 0xB6); b.yn[0] = (int16_t)LD16(cfg + 0xB8); b.yn[1] = (int16_t)LD16(cfg + 0xBA);
            b.adpcm_dirty = flags2 & 1; b.looping = (flags2 >> 1) & 1; b.id = LD16(cfg + 0xBE); b.from_queue = false;
            if (getenv("DENPA_FMT_LOG")) { printf("EMB src %u dirty %08x:", idx, dirty); for (int i = 0x34; i < 0x3C; ++i) printf(" %02x", LD8(cfg + i)); printf(" |"); for (int i = 0x9C; i < 0xC0; ++i) printf(" %02x", LD8(cfg + i)); printf("\n"); }
            if (getenv("DENPA_DSP_LOG")) printf("DSP src %u config: dirty %08x +38 %02x %02x %02x %02x\n", idx, dirty, LD8(cfg + 0x38), LD8(cfg + 0x39), LD8(cfg + 0x3A), LD8(cfg + 0x3B));
            if (getenv("DENPA_DSP_LOG") && idx >= 7) { static int dn = 0; if (dn++ < 10) { printf("  cfg  %08x:", cfg); for (int i = 0x34; i < 0x50; ++i) printf(" %02x", LD8(cfg + i)); printf("\n  other%08x:", cfg ^ 0x20000); for (int i = 0x34; i < 0x50; ++i) printf(" %02x", LD8((cfg ^ 0x20000) + i)); printf("  (src fmt %u ch %u coef-dirty %d)\n", s.format, s.channels, (dirty >> 2) & 1); } }
            s.queue.push_back(b);
        }
        if (dirty & (1u << 19)) {                                         // 4-entry buffer queue
            uint16_t mask = LD16(cfg + 74);
            for (unsigned i = 0; i < 4; ++i) if (mask & (1u << i)) {
                uint32_t q = cfg + 76 + i * 20; DspBuf b;
                b.phys = dsp32(q); b.len = dsp32(q + 4); b.format = s.format; b.channels = s.channels;
                b.ps = LD16(q + 8); b.yn[0] = (int16_t)LD16(q + 10); b.yn[1] = (int16_t)LD16(q + 12);
                b.adpcm_dirty = LD8(q + 14) != 0; b.looping = LD8(q + 15) != 0; b.id = LD16(q + 16); b.from_queue = true;
                if (getenv("DENPA_FMT_LOG")) printf("QUE src %u entry %u phys %08x len %u dirty %d loop %d id %u\n", idx, i, b.phys, b.len, b.adpcm_dirty, b.looping, b.id);
                s.queue.push_back(b);
            }
            ST16(cfg + 74, 0);
        }
        uint32_t unknown = dirty & ~((1u << 30) | (1u << 29) | (1u << 28) | (1u << 25) | (1u << 19) | (1u << 18) | (1u << 16) | 0x17u);   // (bits 17,20-24,26,27 ignored for now)
        static uint32_t seen_unknown = 0;
        if (unknown & ~seen_unknown) { seen_unknown |= unknown; trace_once(fmt("DSP source %u: unhandled dirty bits %08x", idx, unknown)); }
        ST32(cfg, 0);
    }
    float gl = s.gain[0], gr = s.gain[1];
    // Music is streamed through the 4-entry buffer queue in long blocks; sound effects are one-shot embedded buffers.
    const bool music = s.has_cur ? (s.cur.from_queue && s.cur.len >= 8192) : (!s.queue.empty() && s.queue.front().from_queue && s.queue.front().len >= 8192);
    const float vol = (music ? g_opt.vol_music : g_opt.vol_sfx) / 100.0f;
    for (unsigned i = 0; i < 160 && s.enabled; ++i) {
        if (!s.has_cur) {
            if (s.queue.empty()) {                                         // ran out of data: the source switches itself off, which frees the voice for the game
                if (i == 0) { s.enabled = false; s.buffer_update = true; s.last_id = s.cur_id; s.cur_id = 0; }
                break;
            }
            s.cur = s.queue.front(); s.queue.pop_front();
            if (getenv("DENPA_DSP_LOG") && (s.cur.format != s.format || s.cur.channels != s.channels)) printf("DSP src %u: buffer pushed as fmt %u ch %u, source now fmt %u ch %u\n", idx, s.cur.format, s.cur.channels, s.format, s.channels);
            s.cur.format = dsp_guess_format(s.cur, s.format, s.channels, s.format_known); s.cur.channels = s.channels;
            if (getenv("DENPA_FMT_LOG")) printf("DSPSTART vb %u src %u g %.2f %.2f ", vblanks, idx, s.gain[0], s.gain[1]), printf("%08x len %u fmt %u ch %u loop %d\n", s.cur.phys, s.cur.len, s.cur.format, s.cur.channels, s.cur.looping);                 // format is applied when the buffer starts playing
            dsp_decode_buffer(s, s.cur); s.pos = std::fmod(s.pos, 1.0); s.has_cur = s.cur_frames != 0;
            s.last_id = 0; s.cur_id = s.cur.id; if (s.cur.from_queue) s.buffer_update = true;
            dsp_real_audio_seen = true;
            if (!s.has_cur) continue;                                      // unreadable buffer: skip it
        }
        uint32_t i0 = (uint32_t)s.pos, i1 = i0 + 1; float fr = (float)(s.pos - i0);
        if (i1 >= s.cur_frames) i1 = s.cur.looping ? 0 : i0;
        uint32_t need = std::max(i0, i1);
        if (need >= s.dec_upto) dsp_ensure(s, std::min(need + 159, s.cur_frames - 1));   // decode a frame's worth ahead
        unsigned ch = s.cur.channels; float l, r;
        l = s.pcm[i0 * ch] + (s.pcm[i1 * ch] - s.pcm[i0 * ch]) * fr;
        r = ch == 2 ? s.pcm[i0 * ch + 1] + (s.pcm[i1 * ch + 1] - s.pcm[i0 * ch + 1]) * fr : l;
        static const bool mute_tones = getenv("DENPA_MUTE_LOOP_TONES") != nullptr;   // old workaround, off: those were mis-decoded ADPCM
        if (mute_tones && s.cur.looping && s.cur.len <= 4096) { l = r = 0; }       // the pitched tone loops that play while the camera moves
        mixed[i][0] += l * gl * vol; mixed[i][1] += r * gr * vol;
        { double v = l * gl; s.st_sq += v * v; s.st_abs += fabs(v); s.st_diff += fabs(v - s.st_last); s.st_last = v; s.st_peak = std::max(s.st_peak, fabs(v)); ++s.st_n; }
        s.pos += s.rate;
        if (s.pos >= s.cur_frames) {
            if (s.cur.looping) s.pos -= s.cur_frames;
            else {
                if (getenv("DENPA_DSP_LOG") && s.cur.len == 14336) {
                    static int ends = 0; if (ends++ < 600) { unsigned nz = 0; uint32_t bytes = (s.cur.len + 13) / 14 * 8; for (uint32_t k = 0; k < bytes; ++k) if (LD8(s.cur_va + k)) ++nz; printf("DSP src %u buffer %08x id %u ended; nonzero bytes now %u of %u (decoded to %u)\n", idx, s.cur.phys, s.cur.id, nz, bytes, s.dec_upto); }
                }
                s.pos -= s.cur_frames; s.has_cur = false; s.hist[0] = s.hist[0];
            }
        }
    }
    ST8(status, s.enabled ? 1 : 0); ST8(status + 1, s.buffer_update ? 1 : 0); s.buffer_update = false;
    ST16(status + 2, s.sync); st_dsp32(status + 4, s.has_cur ? (uint32_t)s.pos : s.cur_frames);
    ST16(status + 8, s.cur_id); ST16(status + 10, s.last_id);
}

static void dsp_mix_frame() {
    if (!dsp_initialized) return;
    const uint32_t r0 = 0x1FF50000, r1 = 0x1FF70000;
    uint16_t c0 = LD16(r0 + 0x7FFE), c1 = LD16(r1 + 0x7FFE);
    uint32_t read = c0 > c1 ? r0 : r1, write = read == r0 ? r1 : r0;
    float mixed[160][2]{};
    bool has_guest_audio = false;
    // The game fills the configuration into the region with the lower frame counter; the DSP processes that same
    // region, writes statuses and samples into it and bumps its counter (the game then reads it back).
    const uint32_t configs = write + 0x3D24, statuses = write + 0x0D00, coefs_base = write + 0x4F24;
    static bool config_reported = false;
    if (!config_reported) {
        config_reported = true;
        for (unsigned ch = 0; ch < 24; ++ch) {
            uint32_t c = configs + ch * 192;
            uint32_t phys = dsp32(c + 172), len = dsp32(c + 176);
            uint16_t queue = LD16(c + 74);
            if (LD8(c + 160) || phys || len || queue) {
                trace_once(fmt("DSP config %u enabled %u embedded %08x/%u flags %04x queue %04x", ch,
                    LD8(c + 160), phys, len, LD16(c + 180), queue));
            }
        }
    }
    if (getenv("DENPA_DSP_DUMP")) {                  // debug: raw source configuration blocks
        static unsigned dumps = 0, frame = 0; ++frame;
        if (frame % 20 == 0 && dumps < 60)
            for (uint32_t region : {r0, r1})
            for (unsigned ch = 0; ch < 24; ++ch) {
                uint32_t c = region + 0x3D24 + ch * 192; unsigned nz = 0;
                for (unsigned i = 0; i < 192; ++i) if (LD8(c + i) && !(i >= 160 && i < 164 && LD8(c + i) == 1)) nz++;
                if (nz < 3) continue;                     // skip sources that only carry the enable flag
                dumps++;
                printf("[dsp frame %u] region %08x src %u (c0 %04x c1 %04x):", frame, region, ch, c0, c1);
                for (unsigned i = 0; i < 192; ++i) { if (i % 16 == 0) printf("\n  %03x:", i); printf(" %02x", LD8(c + i)); }
                printf("\n  adpcm coefs:"); for (unsigned i = 0; i < 16; ++i) printf(" %d", (int16_t)LD16(region + 0x4F24 + ch * 32 + i * 2));
                printf("\n");
            }
    }
    for (unsigned ch = 0; ch < 24; ++ch) {
        dsp_run_source(ch, configs + ch * 192, coefs_base + ch * 32, statuses + ch * 12, mixed);
        if (dsp_src[ch].enabled && dsp_src[ch].has_cur) has_guest_audio = true;
    }
    if (dsp_real_audio_seen) has_guest_audio = true;                  // never fall back to the title BGM after real audio
    if (getenv("DENPA_DSP_LOG")) {                       // loudness probe: peak and clipped samples per ~1 s, plus the DSP-wide config block
        static float peak = 0; static unsigned clipped = 0, nframes = 0;
        for (unsigned i = 0; i < 160; ++i) for (int c = 0; c < 2; ++c) { float a = fabsf(mixed[i][c]); peak = std::max(peak, a); if (a > 32767.0f) ++clipped; }
        if (++nframes == 204) {
            printf("DSP level: peak %.0f clipped %u |", peak, clipped);
            for (unsigned k = 0; k < 24; ++k) { DspSource& q = dsp_src[k]; if (q.st_n) { printf(" s%u[%08x/%u%s](g %.2f %.2f fmt%u ch%u r%.2f rms %.0f pk %.0f d/a %.2f)", k, q.cur.phys, q.cur.len, q.cur.looping ? "L" : "", q.gain[0], q.gain[1], q.format, q.channels, q.rate, sqrt(q.st_sq / q.st_n), q.st_peak, q.st_diff / (q.st_abs + 1e-9)); q.st_sq = q.st_abs = q.st_diff = q.st_peak = 0; q.st_n = 0; } }
            printf("\n  dspcfg(+0e20..):"); for (unsigned k = 0; k < 24; ++k) printf(" %08x", LD32(write + 0x0E20 + k * 4)); printf("\n");
            peak = 0; clipped = 0; nframes = 0;
        }
    }
    int16_t output[320]{};
    const uint32_t samples = write + 0x0A80;
    for (unsigned i = 0; i < 160; ++i) {
        if (!has_guest_audio && title_audio_pcm.size() >= 2) {
            size_t frame_count = title_audio_pcm.size() / 2;
            if (title_audio_cursor >= frame_count) title_audio_cursor = title_audio_loop ? title_audio_loop_start : 0;
            if (title_audio_cursor < frame_count) {
                mixed[i][0] = title_audio_pcm[title_audio_cursor * 2] * (g_opt.vol_music / 100.0f);
                mixed[i][1] = title_audio_pcm[title_audio_cursor * 2 + 1] * (g_opt.vol_music / 100.0f);
                ++title_audio_cursor;
            }
        }
        int32_t l = (int32_t)std::clamp(mixed[i][0], -32768.0f, 32767.0f);
        int32_t r = (int32_t)std::clamp(mixed[i][1], -32768.0f, 32767.0f);
        output[i * 2] = (int16_t)(l * g_opt.vol_master / 100); output[i * 2 + 1] = (int16_t)(r * g_opt.vol_master / 100);
        ST16(samples + i * 4, (uint16_t)l); ST16(samples + i * 4 + 2, (uint16_t)r);
    }
    LD16(write + 0x7FFE) = (uint16_t)(std::max(c0, c1) + 1);
    audio_submit(output); audio_frames++;
}
static void dsp_tick() {
    dsp_mix_frame();
    signal_event(dsp_sem_event);
    Obj* ev = get(dsp_pipe_event); if (ev) ev->signaled = true;
}

// ---------------------------------------------------------------- save states
// A state is everything the emulated console holds: committed guest memory, threads, kernel objects, HLE service
// state, DSP and GPU registers, plus open save-data files (by path). Written to states/<game>/slot<N>.state,
// compressed with the Windows Compression API (XPRESS Huffman). The game's own save files on disk are not touched.
#include <compressapi.h>
#pragma comment(lib, "cabinet.lib")
static std::string state_game = "default";
struct StateWriter {
    std::vector<uint8_t> b;
    void raw(const void* p, size_t n) { const uint8_t* q = (const uint8_t*)p; b.insert(b.end(), q, q + n); }
    template <class T> void pod(const T& v) { raw(&v, sizeof v); }
    void str(const std::string& s) { pod((uint32_t)s.size()); raw(s.data(), s.size()); }
};
struct StateReader {
    const uint8_t* p; const uint8_t* end; bool bad = false;
    void raw(void* d, size_t n) { if ((size_t)(end - p) < n) { bad = true; memset(d, 0, n); return; } memcpy(d, p, n); p += n; }
    template <class T> void pod(T& v) { raw(&v, sizeof v); }
    template <class T> T get() { T v{}; pod(v); return v; }
    std::string str() { uint32_t n = get<uint32_t>(); if ((size_t)(end - p) < n) { bad = true; return {}; } std::string s((const char*)p, n); p += n; return s; }
};
static const uint32_t STATE_MAGIC = 0x54534E44 /*"DNST"*/, STATE_VERSION = 1;
// A state records the save folder it was made with (e.g. saves/1). Redirect that to the current save folder, so a run with
// DENPA_SAVE_ROOT never touches the player's real saves.
static std::string remap_save_path(const std::string& p) {
    std::string old = "saves/" + state_game;
    if (save_root != old && p.compare(0, old.size(), old) == 0) return save_root + p.substr(old.size());
    return p;
}
static std::string state_path(int slot) { const char* d = getenv("DENPA_STATE_DIR"); return (d ? std::string(d) : "states/" + state_game) + "/slot" + std::to_string(slot) + ".state"; }
static void put_buf(StateWriter& w, const DspBuf& b) { w.pod(b); }

static bool state_save(int slot) {
    StateWriter w;
    w.pod(STATE_MAGIC); w.pod(STATE_VERSION); w.str(state_game);
    // memory: committed pages, all-zero pages flagged instead of stored
    static const uint8_t zero[4096] = {};
    for (uint32_t pg = 0; pg < (1u << 20); ++pg) {
        if (!page_committed[pg]) continue;
        const uint8_t* src = M + ((size_t)pg << 12); bool z = !memcmp(src, zero, 4096);
        w.pod(pg); w.pod((uint8_t)z); if (!z) w.raw(src, 4096);
    }
    w.pod(0xFFFFFFFFu);
    // kernel objects: every object reachable from a handle or a thread, by index
    std::vector<Obj*> objs; std::map<Obj*, uint32_t> idx;
    auto add = [&](Obj* o) { if (o && !idx.count(o)) { idx[o] = (uint32_t)objs.size(); objs.push_back(o); } };
    for (auto& kv : handles) add(kv.second);
    for (Thread* t : threads) { add(t->self); for (Obj* o : t->objs) add(o); }
    w.pod((uint32_t)objs.size());
    for (Obj* o : objs) { w.pod((int)o->kind); w.pod(o->signaled); w.pod(o->reset); w.pod(o->owner); w.pod(o->count); w.pod(o->max); w.str(o->name); }
    w.pod((uint32_t)handles.size()); for (auto& kv : handles) { w.pod(kv.first); w.pod(idx[kv.second]); }
    w.pod(next_handle);
    auto oi = [&](Obj* o) { return o ? idx[o] : 0xFFFFFFFFu; };
    w.pod((uint32_t)threads.size());
    uint32_t cur_index = 0xFFFFFFFFu;
    for (size_t i = 0; i < threads.size(); ++i) {
        Thread* t = threads[i]; if (t == cur) cur_index = (uint32_t)i;
        w.pod(t->cpu); w.pod(t->prio); w.pod(oi(t->self)); w.pod(t->done); w.pod(t->core); w.pod(t->waiting);
        w.pod((uint32_t)t->objs.size()); for (Obj* o : t->objs) w.pod(oi(o));
        w.pod(t->waitAll); w.pod(t->waitN); w.pod(t->wake); w.pod(t->arb_addr);
    }
    w.pod(cur_index);
    // timing and devices
    w.pod(now_ns); w.pod(next_vblank); w.pod(vblanks); w.pod(next_dsp_tick); w.pod(dsp_initialized);
    w.pod(gsp_event); w.pod(gsp_shmem); w.pod(gsp_shaddr); w.pod(hid_shmem); w.pod(hid_shaddr); w.pod(dsp_sem_event); w.pod(dsp_pipe_event); w.pod(cecd_info_event);
    w.pod((uint32_t)dsp_audio_pipe.size()); w.raw(dsp_audio_pipe.data(), dsp_audio_pipe.size());
    w.raw(gpu_regs, sizeof gpu_regs); w.raw(pica_regs, sizeof pica_regs); w.raw(pica_shader_code, sizeof pica_shader_code);
    w.pod(pica_shader_code_index); w.raw(pica_swizzle_data, sizeof pica_swizzle_data); w.pod(pica_swizzle_index);
    w.raw(pica_uniforms, sizeof pica_uniforms); w.raw(pica_fixed_attr, sizeof pica_fixed_attr);
    w.pod(pica_fixed_index); w.raw(pica_fixed_words, sizeof pica_fixed_words); w.pod(pica_fixed_count);
    w.pod(pica_uniform_index); w.raw(pica_uniform_words, sizeof pica_uniform_words); w.pod(pica_uniform_word_count); w.pod(pica_uniform_f32);
    w.pod(hid_previous); w.pod(hid_index);
    w.pod(cam_yaw); w.pod(cam_pitch); w.pod(cam_target_yaw); w.pod(cam_target_pitch);
    w.raw(cam_ports, sizeof cam_ports); w.pod(cam_w); w.pod(cam_h); w.pod(y2r);
    w.pod(heap_top); w.pod(linear_top); w.pod(ipc_delay_ns);
    w.pod(param_event); w.pod(apt_lock);
    w.pod((uint32_t)params.size()); for (auto& pr : params) { w.pod(pr.sender); w.pod(pr.signal); w.pod((uint32_t)pr.buf.size()); w.raw(pr.buf.data(), pr.buf.size()); }
    // file system
    w.pod((uint32_t)archives.size()); for (auto& kv : archives) { w.pod(kv.first); w.str(kv.second); }
    w.pod((uint32_t)selfncch_archives.size()); for (uint32_t a : selfncch_archives) w.pod(a);
    w.pod(next_archive);
    w.pod((uint32_t)host_files.size());
    for (auto& kv : host_files) { auto it = host_file_info.find(kv.second); w.pod(kv.first); w.str(it == host_file_info.end() ? "" : it->second.first); w.pod((uint8_t)(it != host_file_info.end() && it->second.second)); }
    // audio
    w.pod(title_audio_cursor); w.pod(dsp_real_audio_seen);
    for (DspSource& d : dsp_src) {
        w.pod(d.enabled); w.pod(d.sync); w.pod(d.rate); w.raw(d.gain, sizeof d.gain); w.raw(d.coefs, sizeof d.coefs);
        w.pod(d.format); w.pod(d.channels); w.raw(d.hist, sizeof d.hist);
        w.pod((uint32_t)d.queue.size()); for (auto& q : d.queue) put_buf(w, q);
        w.pod(d.has_cur); put_buf(w, d.cur); w.pod(d.pos); w.pod(d.cur_id); w.pod(d.last_id); w.pod(d.buffer_update);
        // the decoded samples are rebuilt from guest memory: store where playback was
    }
    w.pod(0x444E45u);   // end marker of version 1; optional blocks follow
    w.pod(pica_gs);

    // compress and write
    COMPRESSOR_HANDLE ch = nullptr;
    if (!CreateCompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &ch)) return false;
    SIZE_T need = 0; Compress(ch, w.b.data(), w.b.size(), nullptr, 0, &need);
    std::vector<uint8_t> out(need); SIZE_T got = 0;
    bool ok = Compress(ch, w.b.data(), w.b.size(), out.data(), out.size(), &got) != FALSE;
    CloseCompressor(ch);
    if (!ok) return false;
    host_mkdirs("states/" + state_game);
    std::string path = state_path(slot), tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb"); if (!f) return false;
    uint64_t raw_size = w.b.size();
    ok = fwrite(&STATE_MAGIC, 4, 1, f) == 1 && fwrite(&raw_size, 8, 1, f) == 1 && fwrite(out.data(), 1, got, f) == got;
    ok = (fclose(f) == 0) && ok;
    if (!ok) { remove(tmp.c_str()); return false; }
    remove(path.c_str()); rename(tmp.c_str(), path.c_str());
    printf("saved state %d (%.1f MB -> %.1f MB)\n", slot, raw_size / 1048576.0, got / 1048576.0); fflush(stdout);
    return true;
}

static bool state_load(int slot) {
    FILE* f = fopen(state_path(slot).c_str(), "rb"); if (!f) return false;
    uint32_t magic = 0; uint64_t raw_size = 0;
    if (fread(&magic, 4, 1, f) != 1 || magic != STATE_MAGIC || fread(&raw_size, 8, 1, f) != 1 || raw_size > (1ull << 33)) { fclose(f); return false; }
    _fseeki64(f, 0, SEEK_END); int64_t fsize = _ftelli64(f) - 12; _fseeki64(f, 12, SEEK_SET);
    std::vector<uint8_t> comp((size_t)std::max<int64_t>(fsize, 0)); bool rd = fread(comp.data(), 1, comp.size(), f) == comp.size(); fclose(f);
    if (!rd) return false;
    std::vector<uint8_t> raw((size_t)raw_size);
    DECOMPRESSOR_HANDLE dh = nullptr; if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &dh)) return false;
    SIZE_T got = 0; bool ok = Decompress(dh, comp.data(), comp.size(), raw.data(), raw.size(), &got) && got == raw.size();
    CloseDecompressor(dh);
    if (!ok) return false;
    StateReader r{raw.data(), raw.data() + raw.size()};
    if (r.get<uint32_t>() != STATE_MAGIC || r.get<uint32_t>() != STATE_VERSION || r.str() != state_game) return false;
    // memory
    std::vector<uint8_t> keep(1u << 20, 0);
    for (;;) {
        uint32_t pg = r.get<uint32_t>(); if (r.bad) return false;
        if (pg == 0xFFFFFFFFu) break;
        if (pg >= (1u << 20)) return false;
        uint8_t z = r.get<uint8_t>();
        if (!page_committed[pg]) commit(pg << 12, 4096);
        keep[pg] = 1;
        uint8_t* dst = M + ((size_t)pg << 12);
        if (z) memset(dst, 0, 4096); else r.raw(dst, 4096);
        if (r.bad) return false;
    }
    for (uint32_t pg = 0; pg < (1u << 20); ++pg)
        if (page_committed[pg] && !keep[pg]) { VirtualFree(M + ((size_t)pg << 12), 4096, MEM_DECOMMIT); page_committed[pg] = 0; }
    // objects and handles (the old ones are leaked on purpose: nothing else may still point at them)
    uint32_t nobj = r.get<uint32_t>(); std::vector<Obj*> objs(nobj);
    for (uint32_t i = 0; i < nobj && !r.bad; ++i) {
        Obj* o = new Obj{(Kind)r.get<int>()}; r.pod(o->signaled); r.pod(o->reset); r.pod(o->owner); r.pod(o->count); r.pod(o->max); o->name = r.str();
        objs[i] = o;
    }
    auto ob = [&](uint32_t i) -> Obj* { return i < objs.size() ? objs[i] : nullptr; };
    handles.clear();
    uint32_t nh = r.get<uint32_t>(); for (uint32_t i = 0; i < nh && !r.bad; ++i) { uint32_t h = r.get<uint32_t>(); handles[h] = ob(r.get<uint32_t>()); }
    r.pod(next_handle);
    for (Thread* t : threads) delete t;
    threads.clear();
    uint32_t nt = r.get<uint32_t>();
    for (uint32_t i = 0; i < nt && !r.bad; ++i) {
        Thread* t = new Thread;
        r.pod(t->cpu); r.pod(t->prio); t->self = ob(r.get<uint32_t>()); r.pod(t->done); r.pod(t->core); r.pod(t->waiting);
        uint32_t no = r.get<uint32_t>(); for (uint32_t k = 0; k < no && !r.bad; ++k) t->objs.push_back(ob(r.get<uint32_t>()));
        r.pod(t->waitAll); r.pod(t->waitN); r.pod(t->wake); r.pod(t->arb_addr);
        threads.push_back(t);
    }
    uint32_t ci = r.get<uint32_t>(); cur = ci < threads.size() ? threads[ci] : (threads.empty() ? nullptr : threads[0]);
    r.pod(now_ns); r.pod(next_vblank); r.pod(vblanks); r.pod(next_dsp_tick); r.pod(dsp_initialized);
    r.pod(gsp_event); r.pod(gsp_shmem); r.pod(gsp_shaddr); r.pod(hid_shmem); r.pod(hid_shaddr); r.pod(dsp_sem_event); r.pod(dsp_pipe_event); r.pod(cecd_info_event);
    dsp_audio_pipe.resize(r.get<uint32_t>()); r.raw(dsp_audio_pipe.data(), dsp_audio_pipe.size());
    r.raw(gpu_regs, sizeof gpu_regs); r.raw(pica_regs, sizeof pica_regs); r.raw(pica_shader_code, sizeof pica_shader_code);
    r.pod(pica_shader_code_index); r.raw(pica_swizzle_data, sizeof pica_swizzle_data); r.pod(pica_swizzle_index);
    r.raw(pica_uniforms, sizeof pica_uniforms); r.raw(pica_fixed_attr, sizeof pica_fixed_attr);
    r.pod(pica_fixed_index); r.raw(pica_fixed_words, sizeof pica_fixed_words); r.pod(pica_fixed_count);
    r.pod(pica_uniform_index); r.raw(pica_uniform_words, sizeof pica_uniform_words); r.pod(pica_uniform_word_count); r.pod(pica_uniform_f32);
    r.pod(hid_previous); r.pod(hid_index);
    r.pod(cam_yaw); r.pod(cam_pitch); r.pod(cam_target_yaw); r.pod(cam_target_pitch);
    r.raw(cam_ports, sizeof cam_ports); r.pod(cam_w); r.pod(cam_h); r.pod(y2r);
    r.pod(heap_top); r.pod(linear_top); r.pod(ipc_delay_ns);
    r.pod(param_event); r.pod(apt_lock);
    params.clear();
    uint32_t np = r.get<uint32_t>();
    for (uint32_t i = 0; i < np && !r.bad; ++i) { AptParam pr; r.pod(pr.sender); r.pod(pr.signal); pr.buf.resize(r.get<uint32_t>()); r.raw(pr.buf.data(), pr.buf.size()); params.push_back(pr); }
    archives.clear(); uint32_t na = r.get<uint32_t>();
    for (uint32_t i = 0; i < na && !r.bad; ++i) { uint32_t h = r.get<uint32_t>(); archives[h] = remap_save_path(r.str()); }
    selfncch_archives.clear(); uint32_t ns = r.get<uint32_t>(); for (uint32_t i = 0; i < ns && !r.bad; ++i) selfncch_archives.insert(r.get<uint32_t>());
    r.pod(next_archive);
    for (auto& kv : host_file_info) fclose(kv.first);
    host_files.clear(); host_file_info.clear();
    std::map<std::string, FILE*> reopened;
    uint32_t nf = r.get<uint32_t>();
    for (uint32_t i = 0; i < nf && !r.bad; ++i) {
        uint32_t h = r.get<uint32_t>(); std::string path = remap_save_path(r.str()); bool wr = r.get<uint8_t>() != 0;
        if (path.empty()) continue;
        FILE*& f2 = reopened[path];
        if (!f2) { f2 = fopen(path.c_str(), wr ? "r+b" : "rb"); if (!f2 && wr) f2 = fopen(path.c_str(), "w+b"); if (f2) host_file_info[f2] = {path, wr}; }
        if (f2) host_files[h] = f2;
    }
    r.pod(title_audio_cursor); r.pod(dsp_real_audio_seen);
    for (DspSource& d : dsp_src) {
        d = DspSource{};
        r.pod(d.enabled); r.pod(d.sync); r.pod(d.rate); r.raw(d.gain, sizeof d.gain); r.raw(d.coefs, sizeof d.coefs);
        r.pod(d.format); r.pod(d.channels); r.raw(d.hist, sizeof d.hist);
        uint32_t nq = r.get<uint32_t>(); for (uint32_t k = 0; k < nq && !r.bad; ++k) { DspBuf b; r.pod(b); d.queue.push_back(b); }
        r.pod(d.has_cur); r.pod(d.cur); r.pod(d.pos); r.pod(d.cur_id); r.pod(d.last_id); r.pod(d.buffer_update);
        if (d.has_cur) {   // restart decoding of the current buffer from guest memory, keeping the play position
            double pos = d.pos; DspBuf b = d.cur; dsp_decode_buffer(d, d.cur); d.cur = b; d.pos = pos; d.has_cur = d.cur_frames != 0;
            if (d.has_cur && d.pos >= d.cur_frames) d.pos = 0;
        }
    }
    if (r.get<uint32_t>() != 0x444E45u || r.bad) { printf("state %d: damaged (read past its end)\n", slot); }
    if (r.p < r.end) r.pod(pica_gs); else pica_gs = {};       // added later: older states end here (the game uploads its shaders again)
    if (pica_gl_ready()) pica_gl_reset();
    svc_serial++;
    printf("loaded state %d (vblank %u)\n", slot, vblanks); fflush(stdout);
    return true;
}
// Requests from the menu or hotkeys run between dispatches, never in the middle of guest code.
static int state_request = 0;     // +slot = save, -slot = load
static bool state_request_ok = false;
static bool request_save(int slot) { state_request = slot; return true; }
static bool request_load(int slot) {
    if (FILE* f = fopen(state_path(slot).c_str(), "rb")) { fclose(f); state_request = -slot; return true; }
    return false;
}
static void state_service() {
    // testing: DENPA_STATE_SAVE_AT / DENPA_STATE_LOAD_AT = "<vblank>:<slot>"
    static int save_at = -1, save_slot = 1, load_at = -1, load_slot = 1; static bool parsed = false;
    if (!parsed) { parsed = true;
        if (const char* e = getenv("DENPA_STATE_SAVE_AT")) sscanf(e, "%d:%d", &save_at, &save_slot);
        if (const char* e = getenv("DENPA_STATE_LOAD_AT")) sscanf(e, "%d:%d", &load_at, &load_slot); }
    if (save_at >= 0 && (int)vblanks >= save_at) { save_at = -1; state_request = save_slot; }
    if (load_at >= 0 && (int)vblanks >= load_at) { load_at = -1; state_request = -load_slot; }
    if (!state_request) return;
    int req = state_request; state_request = 0;
    bool ok = req > 0 ? state_save(req) : state_load(-req);
    wchar_t s[64]; swprintf(s, 64, req > 0 ? (ok ? L"Saved state %d" : L"Could not save state %d") : (ok ? L"Loaded state %d" : L"State %d could not be loaded"), req > 0 ? req : -req);
    show_status(s);
}

// DENPA_HOOK=<hex pc>[,<hex pc>...]: log each call to those guest functions (r0-r3, lr) and the value they return.
// DENPA_HOOK_FROM=<vblank> starts logging later; DENPA_HOOK_MAX caps the lines (default 3000).
static uint32_t hook_pc = 0; static std::vector<uint32_t> hook_pcs;
struct HookRet { uint32_t thread, lr, fn, a0, a1, a2, a3; };
static std::vector<HookRet> hook_rets;
static void hook_init() {
    const char* e = getenv("DENPA_HOOK"); if (!e) return;
    for (const char* p = e; *p; ) { hook_pcs.push_back(strtoul(p, (char**)&p, 16)); if (*p == ',') ++p; else break; }
    hook_pc = hook_pcs.empty() ? 0 : 1;
}
// DENPA_PROBE=<hex fn>:<hex a0>:<hex a1>:<hex a2>:<hex a3>:<f0>:<f1>[;...] (with DENPA_PROBE_FROM=<vblank>): calls those guest functions once from the running thread.
// With DENPA_SHADOW=1 this shadow-verifies decompiled functions the normal run never reaches (the arguments must point at valid memory).
struct ProbeCall { uint32_t fn, a[4]; float f[2]; bool done; bool deref[4]; bool last[4]; bool base[4]; uint32_t off[4]; bool abs_poke, restore; std::vector<std::pair<uint32_t, uint32_t>> pokes; std::vector<char> poke_base; };
// An argument written $ is the previous probe's result, % the result of the first probe (a block allocated for the test). An entry written @<off>=<value>,... pokes
// 32-bit words at <off> from the first probe's result (a value written %+<hex> is that address plus an offset; the entry makes no call). @!<addr>=... pokes absolute
// guest addresses instead (to set a global). An argument %+<hex> is the first probe's result plus an offset.
static std::vector<ProbeCall> g_probes;
static std::map<uint32_t, uint32_t> g_saved_pokes;
static void probe_init() {
    const char* e = getenv("DENPA_PROBE"); if (!e) return;
    for (const char* p = e; *p; ) {
        ProbeCall pc{}; char* q = (char*)p;
        if (*q == '@') {
            ++q; if (*q == '!') { pc.abs_poke = true; ++q; }
            if (*q == 'R') { pc.restore = true; ++q; g_probes.push_back(pc); p = q; if (*p == ';') ++p; else break; continue; }   // @R: put back every absolute poke
            for (;;) {
                const uint32_t off = strtoul(q, &q, 16); if (*q != '=') break; ++q;
                bool rel = false; if (*q == '%') { rel = true; ++q; if (*q == '+') ++q; }
                const uint32_t v = (*q && *q != ',' && *q != ';') ? strtoul(q, &q, 16) : 0;
                pc.pokes.push_back({off, v}); pc.poke_base.push_back(rel); if (*q == ',') ++q; else break;
            }
            g_probes.push_back(pc); p = q; if (*p == ';') ++p; else break; continue;
        }
        pc.fn = strtoul(q, &q, 16);
        for (int i = 0; i < 4 && *q == ':'; ++i) {
            char* t = q + 1;
            if (*t == '$') { pc.last[i] = true; q = t + 1; continue; }
            if (*t == '%') { pc.base[i] = true; q = t + 1; if (*q == '+') pc.off[i] = strtoul(q + 1, &q, 16); continue; }
            if (*t == '*') { pc.deref[i] = true; ++t; }
            pc.a[i] = strtoul(t, &q, 16);
        }
        for (int i = 0; i < 2 && *q == ':'; ++i) pc.f[i] = (float)strtod(q + 1, &q);
        g_probes.push_back(pc); p = q; if (*p == ';') ++p; else break;
    }
}
static void probe_check(CPU& c) {
    static const unsigned from = getenv("DENPA_PROBE_FROM") ? atoi(getenv("DENPA_PROBE_FROM")) : 0;
    static uint32_t last_result = 0, first_result = 0; static bool have_first = false;
    if (vblanks < from || c.pc < TEXT_BASE || c.pc >= TEXT_BASE + TEXT_CHUNKS * CHUNK_BYTES) return;
    for (ProbeCall& p : g_probes) if (!p.done) {
        p.done = true;
        if (p.restore) { for (auto& kv : g_saved_pokes) ST32(kv.first, kv.second); g_saved_pokes.clear(); continue; }
        if (!p.pokes.empty()) {
            if (p.abs_poke) for (auto& pk : p.pokes) if (!g_saved_pokes.count(pk.first)) g_saved_pokes[pk.first] = LD32(pk.first);
            for (size_t i = 0; i < p.pokes.size(); ++i) ST32((p.abs_poke ? 0u : first_result) + p.pokes[i].first, p.poke_base[i] ? first_result + p.pokes[i].second : p.pokes[i].second);
            continue;
        }
        CPU* prev = g_ov_cpu; g_ov_cpu = &c;
        uint32_t av[4]; for (int i = 0; i < 4; ++i) av[i] = p.base[i] ? first_result + p.off[i] : p.last[i] ? last_result : p.deref[i] ? LD32(p.a[i]) : p.a[i];
        uint32_t r = guest_call(p.fn, av[0], av[1], av[2], av[3], p.f[0], p.f[1], 0, 0);
        g_ov_cpu = prev; last_result = r; if (!have_first) { first_result = r; have_first = true; }
        printf("[probe v%u] %08x(%08x %08x %08x %08x) -> %08x\n", vblanks, p.fn, av[0], av[1], av[2], av[3], r); fflush(stdout);
    }
}
static void hook_check(CPU& c) {
    static const unsigned from = getenv("DENPA_HOOK_FROM") ? atoi(getenv("DENPA_HOOK_FROM")) : 0;
    static const unsigned maxn = getenv("DENPA_HOOK_MAX") ? atoi(getenv("DENPA_HOOK_MAX")) : 3000;
    static unsigned lines = 0;
    if (vblanks < from || lines >= maxn) return;
    for (size_t i = 0; i < hook_rets.size(); ++i)
        if (hook_rets[i].thread == c.id && hook_rets[i].lr == c.pc) {
            HookRet h = hook_rets[i]; hook_rets.erase(hook_rets.begin() + i);
            printf("[hook v%u] %08x(%08x %08x %08x %08x) from %08x -> %08x (%d)\n", vblanks, h.fn, h.a0, h.a1, h.a2, h.a3, h.lr, c.r[0], (int)c.r[0]); ++lines;
            break;
        }
    for (uint32_t f : hook_pcs) if (c.pc == f) {
        if (hook_rets.size() < 64) hook_rets.push_back({c.id, c.r[14] & ~1u, f, c.r[0], c.r[1], c.r[2], c.r[3]});
    }
}

// A nested run (guest_call / shadow) blocked on a kernel object: keep the rest of the system going (other threads, vblank, DSP) until this thread can continue.
static bool g_nested_blocked = false;       // set whenever a nested run had to wait (shadow verification cannot replay such a call)
static void nested_wait() {
    Thread* me = cur; g_nested_blocked = true;
    for (uint64_t guard = 0; me->waiting && !poll_wait(me) && host_running; ++guard) {
        if (guard > 200000000ull) { printf("nested wait did not finish\n"); fflush(stdout); break; }
        Thread* best = nullptr;
        for (Thread* t : threads) if (t != me && !t->done && poll_wait(t) && (!best || t->prio < best->prio)) best = t;
        if (!best) { int64_t nxt = std::min<int64_t>(next_vblank, next_dsp_tick); for (Thread* t : threads) if (!t->done && t->wake >= 0) nxt = std::min(nxt, t->wake); now_ns = std::max(now_ns, nxt); }
        if (now_ns >= next_vblank) { vblank(); next_vblank += 16666667; pace_vblank(); title_tick(); }
        while (now_ns >= next_dsp_tick) { dsp_tick(); next_dsp_tick += 4888000; }
        if (!best) continue;
        cur = best; CPU& bc = best->cpu;
        for (int burst = 0; burst < 4; ++burst) {
            const uint64_t serial_before = svc_serial;
            if (g_override_count && override_run(bc)) {}
            else if (bc.pc & 1) thumb(bc);
            else { uint32_t ci = (bc.pc - TEXT_BASE) / CHUNK_BYTES; if (bc.pc < TEXT_BASE || ci >= TEXT_CHUNKS) bad_pc(bc); CHUNKS[ci](bc); }
            now_ns += 50;
            if (svc_serial != serial_before || best->done || best->waiting || !host_running || now_ns >= next_vblank || now_ns >= next_dsp_tick) break;
        }
    }
    cur = me;
}

struct CallRec { uint32_t addr, a0, a1, a2, a3, a4, a5; uint32_t f0, f1; uint32_t x[12] = {};   // x: f2..f7, a6..a11
    bool operator==(const CallRec& o) const { return addr == o.addr && a0 == o.a0 && a1 == o.a1 && a2 == o.a2 && a3 == o.a3 && a4 == o.a4 && a5 == o.a5 && f0 == o.f0 && f1 == o.f1; } };
static bool g_trace_calls = false; static std::vector<CallRec> g_call_trace;
static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float g_call_s0 = 0.0f;
uint32_t guest_call(uint32_t addr, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, float f0, float f1, uint32_t a4, uint32_t a5, float f2, float f3, uint32_t a6, uint32_t a7, float f4, float f5, uint32_t a8, uint32_t a9, float f6, float f7, uint32_t a10, uint32_t a11) {
    CPU& c = *g_ov_cpu;
    if (g_trace_calls && !g_ov_quiet) g_call_trace.push_back({addr, a0, a1, a2, a3, a4, a5, fbits(f0), fbits(f1), {fbits(f2), fbits(f3), fbits(f4), fbits(f5), fbits(f6), fbits(f7), a6, a7, a8, a9, a10, a11}}); const CPU saved = c; const uint32_t SENTINEL = 0xFFFF0000u;
    c.r[0] = a0; c.r[1] = a1; c.r[2] = a2; c.r[3] = a3; c.s.f[0] = f0; c.s.f[1] = f1; c.r[14] = SENTINEL; c.pc = addr;
    { const float fx[6] = {f2, f3, f4, f5, f6, f7}; for (int i = 0; i < 6; ++i) c.s.f[2 + i] = fx[i]; }
    { const uint32_t ax[8] = {a4, a5, a6, a7, a8, a9, a10, a11}; c.r[13] -= 32; for (int i = 0; i < 8; ++i) ST32(c.r[13] + 4 * i, ax[i]); }
    for (uint64_t guard = 0; c.pc != SENTINEL; ++guard) {
        if (guard > 400000000ull) { printf("guest_call %08x did not return\n", addr); fflush(stdout); break; }
        if (g_override_count && override_run(c)) {}
        else if (c.pc & 1) thumb(c);
        else { uint32_t ci = (c.pc - TEXT_BASE) / CHUNK_BYTES; if (c.pc < TEXT_BASE || ci >= TEXT_CHUNKS) bad_pc(c); CHUNKS[ci](c); }
        now_ns += 50;
        if (cur->waiting) nested_wait();
    }
    const uint32_t ret = c.r[0]; const float s0 = c.s.f[0]; c = saved; g_call_s0 = s0; return ret;
}
float guest_callf(uint32_t addr, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, float f0, float f1, uint32_t a4, uint32_t a5, float f2, float f3, uint32_t a6, uint32_t a7, float f4, float f5, uint32_t a8, uint32_t a9, float f6, float f7, uint32_t a10, uint32_t a11) {
    guest_call(addr, a0, a1, a2, a3, f0, f1, a4, a5, f2, f3, a6, a7, f4, f5, a8, a9, f6, f7, a10, a11); return g_call_s0;
}

// ---- shadow verification of overrides (DENPA_SHADOW=1) ---------------------------------------------------------------------------
// For each call of a decompiled function: snapshot all committed memory, run the override, record what it wrote, restore, run the ORIGINAL translated code
// from the same state, and compare return value, callee-saved registers and every byte written. Timing-independent, so it proves the function exactly.
// The first DENPA_SHADOW_FIRST calls (default 40) of a function are all checked, later ones at growing intervals (so the whole run is sampled); unchecked calls run the
// original. DENPA_SHADOW_EVERY=<n> checks every n-th call only instead, DENPA_SHADOW_MAX=<n> stops checking a function after n mismatches reports.
bool shadow_enabled() { static const bool on = getenv("DENPA_SHADOW") != nullptr; return on; }
struct ShadowStat { unsigned long long calls = 0, checked = 0, mem_bad = 0, reg_bad = 0, r0_bad = 0, call_bad = 0, blocked = 0, next = 0; };
static std::map<std::string, ShadowStat> g_shadow_stats;
static std::map<std::string, std::set<uint32_t>> g_shadow_sites;      // where each function returned to (tools/batch.py looks at which registers those callers read)
// A copy of guest memory is kept up to date with the pages Windows reports as written (MEM_WRITE_WATCH), so one check costs the pages touched, not all of memory.
static std::vector<uint8_t*> g_mirror(1u << 20, nullptr);                       // per guest page: its copy (nullptr = never seen)
static std::vector<std::pair<uint32_t, uint32_t>> shadow_ranges() {            // committed page ranges [first, end)
    std::vector<std::pair<uint32_t, uint32_t>> r;
    for (uint32_t p = 0; p < (1u << 20); ++p) if (page_committed[p]) { if (!r.empty() && r.back().second == p) ++r.back().second; else r.push_back({p, p + 1}); }
    return r;
}
static std::vector<uint32_t> shadow_written(const std::vector<std::pair<uint32_t, uint32_t>>& ranges) {     // pages written since the last call (resets the watch)
    static std::vector<void*> buf(1u << 20); std::vector<uint32_t> out;
    for (auto& r : ranges) {
        ULONG_PTR n = buf.size(); DWORD gran = 0;
        if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, M + ((uint64_t)r.first << 12), (size_t)(r.second - r.first) << 12, buf.data(), &n, &gran)) { printf("GetWriteWatch failed\n"); fflush(stdout); ExitProcess(6); }
        for (ULONG_PTR i = 0; i < n; ++i) out.push_back((uint32_t)(((uint8_t*)buf[i] - M) >> 12));
    }
    return out;
}
static void shadow_sync(const std::vector<std::pair<uint32_t, uint32_t>>& ranges) {
    for (uint32_t p : shadow_written(ranges)) { if (!g_mirror[p]) g_mirror[p] = (uint8_t*)calloc(1, 4096); memcpy(g_mirror[p], M + ((uint64_t)p << 12), 4096); }
}
static const uint8_t* mirror_page(uint32_t p) { static const uint8_t zero[4096] = {}; return g_mirror[p] ? g_mirror[p] : zero; }     // (a committed page nobody wrote is zero)
static void shadow_diff(const std::vector<uint32_t>& pages, std::map<uint32_t, uint8_t>& out) {
    for (uint32_t p : pages) {
        const uint8_t* a = mirror_page(p); const uint8_t* b = M + ((uint64_t)p << 12);
        if (memcmp(a, b, 4096) == 0) continue;
        for (uint32_t k = 0; k < 4096; ++k) if (a[k] != b[k]) out[(p << 12) + k] = b[k];
    }
}
void shadow_run(CPU& c, OverrideFn fn, const char* name, uint32_t addr) {
    static const unsigned every = getenv("DENPA_SHADOW_EVERY") ? (unsigned)atoi(getenv("DENPA_SHADOW_EVERY")) : 0;
    static const unsigned first = getenv("DENPA_SHADOW_FIRST") ? (unsigned)atoi(getenv("DENPA_SHADOW_FIRST")) : 40;
    static const unsigned maxrep = getenv("DENPA_SHADOW_MAX") ? (unsigned)atoi(getenv("DENPA_SHADOW_MAX")) : 5;
    ShadowStat& st = g_shadow_stats[name]; ++st.calls; g_shadow_sites[name].insert(c.r[14]);
    static int depth = 0;                                   // inside a check, other decompiled functions run as the original (their own checks happen when they are called outside one)
    const bool check = depth ? false : every ? st.calls % every == 0 : (st.calls <= first || st.calls >= st.next);
    if (!check) { g_ov_skip_once = addr; return; }          // not checked: the caller dispatches the original
    if (st.calls >= first) st.next = st.calls + st.calls / 12 + 1;
    fprintf(stderr, "check %s\n", name); fflush(stderr);       // (the last line names the function if the run dies)
    ++st.checked; struct Depth { Depth() { ++depth; } ~Depth() { --depth; } } in_check;
    const CPU c0 = c; const int64_t ns0 = now_ns; const auto ranges = shadow_ranges(); shadow_sync(ranges);
    g_call_trace.clear(); g_trace_calls = true; g_nested_blocked = false;
    fn(c); g_trace_calls = false;
    // (if the override blocked on a kernel object, other threads ran meanwhile: that call cannot be restored and replayed)
    if (g_nested_blocked) { ++st.blocked; c.r[14] = c0.r[14]; return; } const CPU c1 = c; std::map<uint32_t, uint8_t> w1; const std::vector<uint32_t> pages1 = shadow_written(ranges); shadow_diff(pages1, w1); const bool ret_float = g_ov_ret_float;
    const std::vector<CallRec> calls1 = g_call_trace; std::set<uint32_t> stub_addrs; for (auto& r : calls1) stub_addrs.insert(r.addr);
    std::vector<CallRec> calls2;
    static const uint32_t span = getenv("DENPA_SHADOW_SPAN") ? (uint32_t)strtoul(getenv("DENPA_SHADOW_SPAN"), nullptr, 16) : 0x600;
    for (uint32_t p : pages1) memcpy(M + ((uint64_t)p << 12), mirror_page(p), 4096);
    shadow_written(ranges); c = c0; now_ns = ns0;      // (kernel objects made during the first run are not undone: functions that call the kernel can differ in handle values)
    // run the original translated code to its return
    const uint32_t SENT = 0xFFFF0000u; c.r[14] = SENT; g_ov_skip_once = addr;
    for (uint64_t guard = 0; c.pc != SENT; ++guard) {
        if (guard > 400000000ull) { printf("shadow: %s original did not return\n", name); break; }
        if (stub_addrs.count(c.pc) && ((c.r[14] - 4 >= addr && c.r[14] - 4 < addr + span) || c.r[13] == c0.r[13])) { CallRec rec{c.pc, c.r[0], c.r[1], c.r[2], c.r[3], LD32(c.r[13]), LD32(c.r[13] + 4), fbits(c.s.f[0]), fbits(c.s.f[1])}; for (int i = 0; i < 6; ++i) { rec.x[i] = fbits(c.s.f[2 + i]); if (c.r[13] + 12 + 4 * i < 0x10000000u) rec.x[6 + i] = LD32(c.r[13] + 8 + 4 * i); } calls2.push_back(rec); }
        if (g_override_count && override_run(c)) {}
        else if (c.pc & 1) thumb(c);
        else { uint32_t ci = (c.pc - TEXT_BASE) / CHUNK_BYTES; if (c.pc < TEXT_BASE || ci >= TEXT_CHUNKS) bad_pc(c); CHUNKS[ci](c); }
        now_ns += 50;
        if (cur->waiting) nested_wait();
    }
    const CPU c2 = c; std::map<uint32_t, uint8_t> w2; { const std::vector<uint32_t> pages2 = shadow_written(ranges); shadow_diff(pages2, w2);
        for (uint32_t p : pages2) { if (!g_mirror[p]) g_mirror[p] = (uint8_t*)calloc(1, 4096); memcpy(g_mirror[p], M + ((uint64_t)p << 12), 4096); } }
    // the stack below the caller's sp is dead scratch space (the original pushes there, a C++ function does not): ignore it
    for (auto* w : {&w1, &w2}) for (auto it = w->begin(); it != w->end(); ) { if (it->first < c0.r[13] && it->first + 0x20000 >= c0.r[13]) it = w->erase(it); else ++it; }
    // DENPA_SHADOW_OBJ=Name=<hex size>,...: compare memory only inside the object that is the first argument (for functions that call into the kernel, whose side effects elsewhere cannot be repeated)
    static std::map<std::string, uint32_t> obj_only = [] { std::map<std::string, uint32_t> m; if (const char* e = getenv("DENPA_SHADOW_OBJ")) { std::string t = e; size_t p = 0; while (p < t.size()) { size_t q = t.find(',', p); if (q == std::string::npos) q = t.size(); std::string it = t.substr(p, q - p); size_t eq = it.find('='); if (eq != std::string::npos) m[it.substr(0, eq)] = (uint32_t)strtoul(it.c_str() + eq + 1, nullptr, 16); p = q + 1; } } return m; }();
    auto oit = obj_only.find(name);
    if (oit != obj_only.end()) for (auto* w : {&w1, &w2}) for (auto it = w->begin(); it != w->end(); ) { if (it->first < c0.r[0] || it->first >= c0.r[0] + oit->second) it = w->erase(it); else ++it; }
    // the calls into not-yet-decompiled functions must be the same calls with the same arguments, in the same order (stack/float arguments only where the override passed any)
    // (a call to a function in the caller's own 4 KB chunk is a plain jump in the translated code and cannot be seen there: leave those out on both sides)
    auto near_fn = [&](uint32_t t) { const uint32_t a0 = (addr - TEXT_BASE) / CHUNK_BYTES, t0 = (t - TEXT_BASE) / CHUNK_BYTES; return t0 == a0 || t0 == a0 + 1; };
    auto drop_near = [&](std::vector<CallRec> v) { v.erase(std::remove_if(v.begin(), v.end(), [&](const CallRec& r) { return near_fn(r.addr); }), v.end()); return v; };
    const std::vector<CallRec> calls1n = drop_near(calls1), calls2n = drop_near(calls2);
    bool calls_ok = calls1n.size() == calls2n.size(); size_t bad_call = 0;
    for (size_t i = 0; calls_ok && i < calls1n.size(); ++i) {
        const CallRec &x = calls1n[i], &y = calls2n[i]; const bool stk = x.a4 | x.a5, fl = x.f0 | x.f1;
        auto instack = [&](uint32_t v) { return (v >= 0x0f000000u && v < 0x10000000u) || (v < c0.r[13] + 0x1000 && v + 0x4000 >= c0.r[13]); };   // both point into the stack (a local passed by address): the frames differ by design
        auto diff = [&](uint32_t a, uint32_t b) { return a != 0 && a != b && !(instack(a) && instack(b)); };   // an argument the override left at 0 is 'not passed': the original may leave anything there
        bool ext = false; for (int k = 0; k < 12; ++k) ext |= diff(x.x[k], y.x[k]);
        if (ext || x.addr != y.addr || diff(x.a0, y.a0) || diff(x.a1, y.a1) || diff(x.a2, y.a2) || diff(x.a3, y.a3) || (stk && (diff(x.a4, y.a4) || diff(x.a5, y.a5))) || (fl && (diff(x.f0, y.f0) || diff(x.f1, y.f1)))) { calls_ok = false; bad_call = i; }
    }
    if (!calls_ok) { ++st.call_bad; if (st.call_bad <= maxrep) { printf("SHADOW MISMATCH %s call %llu (calls to other functions): override made %zu, original %zu\n", name, st.calls, calls1n.size(), calls2n.size());
        for (size_t i = bad_call; i < std::min(calls1n.size(), calls2n.size()) && i < bad_call + 1; ++i) { const CallRec &x = calls1n[i], &y = calls2n[i]; printf("   #%zu override %06x(%x %x %x %x | %x %x) original %06x(%x %x %x %x | %x %x)\n", i, x.addr, x.a0, x.a1, x.a2, x.a3, x.a4, x.a5, y.addr, y.a0, y.a1, y.a2, y.a3, y.a4, y.a5); }
        fflush(stdout); } }
    // compare
    bool mem_ok = (w1 == w2), reg_ok = true;
    for (int r = 4; r <= 11; ++r) if (c1.r[r] != c2.r[r]) reg_ok = false;
    if (c1.r[13] != c2.r[13]) reg_ok = false;
    if (!mem_ok) { ++st.mem_bad; if (st.mem_bad <= maxrep) { printf("SHADOW MISMATCH %s call %llu (memory):\n", name, st.calls); int n = 0;
        for (auto& kv : w2) { auto it = w1.find(kv.first); if (it == w1.end() || it->second != kv.second) { if (n++ < 40) printf("   %08x original wrote %02x, override %s%02x\n", kv.first, kv.second, it == w1.end() ? "left " : "wrote ", it == w1.end() ? M[kv.first] : it->second); } }
        for (auto& kv : w1) if (!w2.count(kv.first) && n++ < 6) printf("   %08x override wrote %02x, original did not write\n", kv.first, kv.second);
        fflush(stdout); } }
    if (!reg_ok) { ++st.reg_bad; if (st.reg_bad <= maxrep) { printf("SHADOW MISMATCH %s call %llu (callee-saved registers):", name, st.calls); for (int r = 4; r <= 13; ++r) if (c1.r[r] != c2.r[r]) printf(" r%d override %08x original %08x;", r, c1.r[r], c2.r[r]); printf("\n"); fflush(stdout); } }
    if (ret_float) { if (fbits(c1.s.f[0]) != fbits(c2.s.f[0])) { ++st.r0_bad; if (st.r0_bad <= maxrep) { printf("SHADOW MISMATCH %s call %llu (float result): override %g original %g\n", name, st.calls, c1.s.f[0], c2.s.f[0]); fflush(stdout); } } }
    else if (c1.r[0] != c2.r[0]) { ++st.r0_bad; if (st.r0_bad <= maxrep) { printf("shadow note %s call %llu: r0 override %08x original %08x (a void function leaves r0 undefined)\n", name, st.calls, c1.r[0], c2.r[0]); fflush(stdout); } }
    c.pc = c0.r[14]; c.r[14] = c0.r[14];      // continue as if the function returned normally (memory and registers are the original's)
}
static struct ShadowReport { ~ShadowReport() { for (auto& kv : g_shadow_sites) { printf("returns %s:", kv.first.c_str()); for (uint32_t a : kv.second) printf(" %x", a); printf("\n"); }
    for (auto& kv : g_shadow_stats) printf("shadow %-28s %llu calls, %llu checked, %llu memory mismatches, %llu register mismatches, %llu call mismatches, %llu r0 differences, %llu blocked (not verified)\n", kv.first.c_str(), kv.second.calls, kv.second.checked, kv.second.mem_bad, kv.second.reg_bad, kv.second.call_bad, kv.second.r0_bad, kv.second.blocked); } } g_shadow_report;

static LONG WINAPI crash(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && cur) {
        uint8_t* a = (uint8_t*)e->ExceptionRecord->ExceptionInformation[1];
        printf("\nACCESS VIOLATION guest address %08x (dispatch pc %08x lr %08x r0 %08x r1 %08x sp %08x)\n",
               (uint32_t)(a - M), cur->cpu.pc, cur->cpu.r[14], cur->cpu.r[0], cur->cpu.r[1], cur->cpu.r[13]);
        report(); ExitProcess(5);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static std::vector<uint8_t> load(const std::string& p) {
    FILE* f = fopen(p.c_str(), "rb"); if (!f) { printf("cannot open %s\n", p.c_str()); exit(1); }
    if (_fseeki64(f, 0, SEEK_END) != 0) { fclose(f); printf("cannot seek %s\n", p.c_str()); exit(1); }
    int64_t size = _ftelli64(f);
    if (size < 0 || size > 0x80000000LL || _fseeki64(f, 0, SEEK_SET) != 0) {
        fclose(f); printf("invalid file size: %s\n", p.c_str()); exit(1);
    }
    std::vector<uint8_t> b((size_t)size);
    if (fread(b.data(), 1, b.size(), f) != b.size()) {
        fclose(f); printf("short read: %s\n", p.c_str()); exit(1);
    }
    fclose(f); return b;
}

static uint32_t read_u32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t bcstm_u16(const std::vector<uint8_t>& b, size_t at) {
    if (at > b.size() || b.size() - at < 2) return 0;
    return (uint16_t)b[at] | ((uint16_t)b[at + 1] << 8);
}
static uint32_t bcstm_u32(const std::vector<uint8_t>& b, size_t at) {
    if (at > b.size() || b.size() - at < 4) return 0;
    return read_u32(b.data() + at);
}
static int16_t bcstm_decode_sample(int nibble, unsigned scale, int coefficient1, int coefficient2, int history1, int history2) {
    int32_t value = ((nibble * (int32_t)scale) << 11) + coefficient1 * history1 + coefficient2 * history2 + 1024;
    value >>= 11;
    return (int16_t)std::clamp(value, -32768, 32767);
}
static bool audio_load_title(const std::string& dir) {
    const std::string path = dir + "/romfs/sound/stream/BGM_TITLE.dspadpcm.bcstm";
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) { trace_once(fmt("title BGM not found under %s", dir.c_str())); return false; }
    fclose(f);
    std::vector<uint8_t> b;
    try { b = load(path); } catch (...) { trace_once("could not read the local title BGM"); return false; }
    if (b.size() < 0x40 || memcmp(b.data(), "CSTM", 4) || bcstm_u16(b, 4) != 0xFEFF) {
        trace_once("local title BGM has an unsupported BCSTM header"); return false;
    }
    size_t info = 0, seek = 0, data = 0;
    unsigned section_count = bcstm_u16(b, 0x10);
    if (section_count > 8 || 0x14 + section_count * 12 > b.size()) return false;
    for (unsigned i = 0; i < section_count; ++i) {
        size_t ref = 0x14 + i * 12;
        unsigned id = bcstm_u16(b, ref);
        size_t off = bcstm_u32(b, ref + 4);
        if (off >= b.size()) continue;
        if (id == 0x4000) info = off;
        else if (id == 0x4001) seek = off;
        else if (id == 0x4002) data = off;
    }
    if (!info || !data || info + 0x54 > b.size() || data + 0x20 > b.size() ||
        memcmp(b.data() + info, "INFO", 4) || memcmp(b.data() + data, "DATA", 4)) return false;
    unsigned codec = b[info + 0x20], channels = b[info + 0x22];
    uint32_t sample_rate = bcstm_u32(b, info + 0x24), loop_start = bcstm_u32(b, info + 0x28);
    uint32_t sample_count = bcstm_u32(b, info + 0x2C), block_count = bcstm_u32(b, info + 0x30);
    uint32_t block_size = bcstm_u32(b, info + 0x34), block_samples = bcstm_u32(b, info + 0x38);
    uint32_t last_samples = bcstm_u32(b, info + 0x40), last_padded = bcstm_u32(b, info + 0x44);
    if (codec != 2 || channels != 2 || !sample_rate || sample_rate > 192000 || !sample_count ||
        !block_count || !block_size || !block_samples || !last_samples || !last_padded ||
        sample_count > 100000000 || (uint64_t)block_count * block_samples < sample_count || !seek ||
        seek + 0x10 > b.size() || memcmp(b.data() + seek, "SEEK", 4)) {
        trace_once("local title BGM uses an unsupported BCSTM stream layout"); return false;
    }
    const size_t index_table = info + 8 + bcstm_u32(b, info + 0x1C);
    if (index_table + 4 + channels * 8 > b.size()) return false;
    int16_t coefficients[2][16]{};
    int16_t initial_history[2][2]{};
    for (unsigned ch = 0; ch < channels; ++ch) {
        size_t channel_info = index_table + bcstm_u32(b, index_table + 8 + ch * 8);
        if (channel_info + 6 > b.size()) return false;
        size_t coefficient_data = channel_info + bcstm_u32(b, channel_info + 4);
        if (coefficient_data + 0x26 > b.size()) return false;
        for (unsigned i = 0; i < 16; ++i) coefficients[ch][i] = (int16_t)bcstm_u16(b, coefficient_data + i * 2);
        initial_history[ch][0] = (int16_t)bcstm_u16(b, coefficient_data + 0x22);
        initial_history[ch][1] = (int16_t)bcstm_u16(b, coefficient_data + 0x24);
    }
    const size_t sample_start = data + 0x20;
    const uint32_t final_block_samples = sample_count - (block_count - 1) * block_samples;
    if (final_block_samples == 0 || final_block_samples > block_samples || final_block_samples != last_samples) return false;
    std::vector<int16_t> decoded((size_t)sample_count * channels);
    for (uint32_t block = 0; block < block_count; ++block) {
        uint32_t samples_this_block = block + 1 == block_count ? final_block_samples : block_samples;
        uint32_t bytes_this_channel = block + 1 == block_count ? last_padded : block_size;
        size_t block_start = sample_start + (size_t)block * block_size * channels;
        for (unsigned ch = 0; ch < channels; ++ch) {
            size_t channel_start = block_start + (size_t)ch * bytes_this_channel;
            if (channel_start > b.size() || bytes_this_channel > b.size() - channel_start) return false;
            int history1 = initial_history[ch][0], history2 = initial_history[ch][1];
            if (block) {
                size_t state = seek + 0x10 + (size_t)(block - 1) * channels * 4 + ch * 4;
                if (state + 4 > b.size()) return false;
                history1 = (int16_t)bcstm_u16(b, state);
                history2 = (int16_t)bcstm_u16(b, state + 2);
            }
            uint32_t decoded_in_block = 0;
            for (uint32_t frame = 0; decoded_in_block < samples_this_block; ++frame) {
                size_t frame_at = channel_start + (size_t)frame * 9;
                if (frame_at + 9 > channel_start + bytes_this_channel) return false;
                unsigned predictor = b[frame_at] >> 4, shift = b[frame_at] & 15;
                if (predictor > 7) predictor = 7;
                unsigned scale = 1u << std::min(shift, 12u);
                int c1 = coefficients[ch][predictor * 2], c2 = coefficients[ch][predictor * 2 + 1];
                for (unsigned j = 0; j < 16 && decoded_in_block < samples_this_block; ++j, ++decoded_in_block) {
                    uint8_t packed = b[frame_at + 1 + j / 2];
                    int nibble = (j & 1) ? packed & 15 : packed >> 4;
                    if (nibble & 8) nibble -= 16;
                    int16_t sample = bcstm_decode_sample(nibble, scale, c1, c2, history1, history2);
                    history2 = history1; history1 = sample;
                    size_t output_at = ((size_t)block * block_samples + decoded_in_block) * channels + ch;
                    decoded[output_at] = sample;
                }
            }
        }
    }
    title_audio_pcm.swap(decoded);
    title_audio_cursor = 0;
    title_audio_loop_start = std::min(loop_start, sample_count - 1);
    title_audio_loop = b[info + 0x21] != 0;
    audio_sample_rate = sample_rate;
    trace_once(fmt("decoded local title BGM: %u Hz, %u channels, %u samples%s", sample_rate, channels, sample_count,
        title_audio_loop ? " (looping)" : ""));
    return true;
}

int main(int argc, char** argv) {
    if (argc < 3) { printf("usage: denpa<N> <extracted dir> <decrypted game.cxi|game.3ds> [seconds]\n"); return 1; }
    std::string dir = argv[1]; game_dir = dir;
    { size_t k = dir.find_last_of("/\\"); save_root = "saves/" + (k == std::string::npos ? dir : dir.substr(k + 1));
      if (const char* sr = getenv("DENPA_SAVE_ROOT")) save_root = sr;              // testing: keep the player's saves untouched
      host_mkdirs(save_root);
      state_game = k == std::string::npos ? dir : dir.substr(k + 1);
      if (state_game == "1") { g_fps_loop_lr = 0x104948; g_fps_cmp_off = 0x130; g_fps_scene_vt = 0x2de754; }   // where game 1 spins for its 30 fps target
      options_load(state_game); cheats_load(state_game); g_opt_hooks.graphics_changed = apply_graphics_options; g_opt_hooks.status = show_status; g_opt_hooks.save_state = request_save; g_opt_hooks.load_state = request_load; }
    DWORD limit = argc > 3 ? atoi(argv[3]) * 1000 : 0;
    cxi = fopen(argv[2], "rb"); if (!cxi) { printf("cannot open cxi\n"); return 1; }
    uint8_t h[0x200];
    if (fread(h, 1, sizeof h, cxi) != sizeof h) { printf("input header is truncated\n"); fclose(cxi); return 1; }
    uint64_t cxi_size = _filelengthi64(_fileno(cxi));
    if (!memcmp(h + 0x100, "NCSD", 4)) {
        bool found = false;
        for (unsigned i = 0; i < 8; i++) {
            uint32_t sector = read_u32(h + 0x120 + i * 8);
            uint32_t sectors = read_u32(h + 0x124 + i * 8);
            if (!sector || !sectors) continue;
            uint64_t base = (uint64_t)sector * 0x200, part_size = (uint64_t)sectors * 0x200;
            if (base + 0x200 > cxi_size || part_size > cxi_size - base) continue;
            if (_fseeki64(cxi, base, SEEK_SET) != 0 || fread(h, 1, sizeof h, cxi) != sizeof h) continue;
            if (memcmp(h + 0x100, "NCCH", 4)) continue;
            uint64_t declared = (uint64_t)read_u32(h + 0x104) * 0x200;
            if (declared && declared <= part_size) { image_base = base; found = true; break; }
        }
        if (!found) { printf("3DS image has no valid NCCH game partition\n"); fclose(cxi); return 1; }
    } else if (memcmp(h + 0x100, "NCCH", 4)) {
        printf("input is not a readable NCCH/CXI or NCSD/3DS image\n"); fclose(cxi); return 1;
    }
    uint64_t ncch_size = (uint64_t)read_u32(h + 0x104) * 0x200;
    {   // product code "CTR-N-XXXR": the last letter is the region (J = Japan, E = America, P = Europe)
        char product[17] = {0}; memcpy(product, h + 0x150, 16);
        size_t n = strlen(product); char reg = n ? product[n - 1] : 'E';
        if (reg == 'J') { console_region = 0; console_language = 0; console_country = 1; }
        else if (reg == 'P') { console_region = 2; console_language = 1; console_country = 110; }
        printf("product %s, console region %u language %u\n", product, console_region, console_language);
        denpa_import_init(state_game, product); warp_init(product);
    }
    uint64_t romfs_off = (uint64_t)read_u32(h + 0x1B0) * 0x200;
    uint64_t romfs_section_size = (uint64_t)read_u32(h + 0x1B4) * 0x200;
    if (!ncch_size || image_base + ncch_size > cxi_size || !romfs_off || romfs_section_size < 0x1000 ||
        romfs_off > ncch_size || romfs_section_size > ncch_size - romfs_off) {
        printf("game image has an invalid or missing RomFS section\n"); fclose(cxi); return 1;
    }
    uint8_t magic[4];
    _fseeki64(cxi, image_base + romfs_off, SEEK_SET);
    if (fread(magic, 1, sizeof magic, cxi) != sizeof magic || memcmp(magic, "IVFC", 4)) {
        printf("RomFS is not a readable IVFC image\n"); fclose(cxi); return 1;
    }
    romfs_base = image_base + romfs_off + 0x1000;   // SelfNCCH exposes IVFC Level 3
    romfs_size = romfs_section_size - 0x1000;

    M = (uint8_t*)VirtualAlloc(nullptr, 0x100000000ull + 0x10000, MEM_RESERVE | (shadow_enabled() ? MEM_WRITE_WATCH : 0), PAGE_NOACCESS);
    if (!M) { printf("cannot reserve address space\n"); return 1; }
    auto code = load(dir + "/code.bin"), ex = load(dir + "/exheader.bin");
    if (ex.size() < 0x40) { printf("exheader is truncated in %s\n", dir.c_str()); return 1; }
    uint32_t text = read_u32(ex.data() + 0x10), text_size = read_u32(ex.data() + 0x18);
    uint32_t stack = read_u32(ex.data() + 0x1C), data = read_u32(ex.data() + 0x30);
    uint32_t dsize = read_u32(ex.data() + 0x38), bss = read_u32(ex.data() + 0x3C);
    if (text != TEXT_BASE || text_size > code.size() || !stack || text_size == 0) {
        printf("exheader/code does not match this build (text %08x, expected %08x, text size %x, code size %Ix)\n",
               text, TEXT_BASE, text_size, code.size()); return 1;
    }
    uint32_t end = std::max<uint32_t>(data + dsize + bss, 0x100000 + (uint32_t)code.size());
    commit(0x100000, ((end - 0x100000) + 0xFFF) & ~0xFFF);
    memcpy(M + 0x100000, code.data(), code.size());
    stack = (stack + 0xFFF) & ~0xFFF;
    commit(0x10000000 - stack, stack);
    commit(TLS_BASE, 0x4000);
    commit(0x1FF80000, 0x2000);                    // config and shared pages
    commit(0x1FF40000, 0x40000);                   // DSP DRAM and dual-buffer audio structures
    ST32(0x1FF80040, 0x04000000);                  // app memory size
    ST8(0x1FF80014, 1);
    ST32(0x1FF81000, 0);                           // shared system config: DATETIME_0 selected
    ST8(0x1FF81004, 1);                            // RUNNING_HW: retail/product hardware
    ST8(0x1FF81005, 0);                            // MCU_HW_INFO: product board
    ST8(0x1FF81086, 1);                            // PTM has initialized MCU_HW_INFO
    commit(0x1F000000, 0x600000);                  // VRAM
    AddVectoredExceptionHandler(1, crash);
    display_init();
    if (!getenv("DENPA_SOFTWARE")) { pica_gl_init(getenv("DENPA_HEADLESS") ? nullptr : display_hwnd); apply_graphics_now(); }
    pano_job = std::async(std::launch::async, pano_build).share();
    audio_load_title(dir);
    audio_init();

    uint32_t entry_pc = TEXT_BASE;
    // Game 4's first call is only a hand-written .bss clear loop. The committed image
    // pages are already zero-filled by VirtualAlloc, so skip that identical 1.2 MB loop.
    if (code.size() >= 0x40 && read_u32(code.data()) == 0xEB000007 &&
        read_u32(code.data() + 0x24) == 0xE59F0014 && read_u32(code.data() + 0x28) == 0xE59F1014 &&
        read_u32(code.data() + 0x2C) == 0xE3A02000 && read_u32(code.data() + 0x30) == 0xE1500001 &&
        read_u32(code.data() + 0x34) == 0x34802004 && read_u32(code.data() + 0x38) == 0x3AFFFFFC &&
        read_u32(code.data() + 0x3C) == 0xE12FFF1E) {
        entry_pc += 4;
        trace_once("skipped the already-zero .bss clear loop");
    }
    Thread* main_t = spawn(entry_pc, 0, 0x10000000, 0x30);
    cur = main_t;
    DWORD start = GetTickCount();
    hook_init(); probe_init();
    if (const char* e = getenv("DENPA_FPS_SCENE")) g_fps_extra_vt = strtoul(e, nullptr, 16);
    if (const char* e = getenv("DENPA_VWATCH")) g_watch_addr = strtoul(e, nullptr, 16);
    if (const char* e = getenv("DENPA_SKIP")) for (const char* q = e; *q; ) { g_skip_pcs.push_back(strtoul(q, (char**)&q, 16)); if (*q == ',') ++q; else break; }
    if (getenv("DENPA_SAMPLE")) sampler_start();
    if (getenv("DENPA_AUTOPRESS_A")) auto_press_until = GetTickCount64() + 750;
    uint64_t dispatches = 0;
    while (host_running) {
        // Window messages every 128 dispatches; pad state once per vblank (it only changes at 60 Hz on hardware).
        if ((dispatches & 127) == 0) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) host_running = false;
                TranslateMessage(&msg); DispatchMessageW(&msg);
            }
        }
        state_service();
        { static unsigned input_vblank = ~0u; if (vblanks != input_vblank) { input_vblank = vblanks; host_update_input(); cheats_frame(hid_last_keys); } }
        if (!host_running) break;
        while (now_ns >= next_dsp_tick) { ProfScope ps(5); dsp_tick(); next_dsp_tick += 4888000; }
        // Two cores: strict priority within each. Core 1 (system core) threads run in parallel on
        // hardware; here they get every 4th dispatch when both cores have a ready thread.
        Thread* best_core[2] = {nullptr, nullptr};
        for (Thread* t : threads) if (!t->done && poll_wait(t)) {
            Thread*& b = best_core[t->core & 1];
            if (!b || t->prio < b->prio) b = t;
        }
        Thread* best = best_core[0] ? best_core[0] : best_core[1];
        static uint64_t sched_round = 0;
        if (best_core[0] && best_core[1] && (sched_round++ & 3) == 3) best = best_core[1];
        if (!best) {                               // everyone blocked: advance time
            int64_t nxt = std::min<int64_t>(next_vblank, next_dsp_tick);
            for (Thread* t : threads) if (!t->done && t->wake >= 0) nxt = std::min(nxt, t->wake);
            now_ns = std::max(now_ns, nxt);
        }
        if (now_ns >= next_vblank) { { ProfScope ps(4); vblank(); } next_vblank += 16666667; pace_vblank(); title_tick(); if (display_hwnd && (!fast_forward_active() || (vblanks & 3) == 0)) { LARGE_INTEGER a, b; QueryPerformanceCounter(&a); UpdateWindow(display_hwnd); QueryPerformanceCounter(&b); paint_ticks += b.QuadPart - a.QuadPart; paint_max = std::max<int64_t>(paint_max, b.QuadPart - a.QuadPart); ++paint_count; } if (getenv("DENPA_FRAMESTATS")) frame_stats_tick(); }
        if ((++dispatches & 0x3FF) == 0 || !best) {
            if (limit && GetTickCount() - start > limit) { printf("time limit\n"); break; }
        }
        if (!best) continue;
        cur = best;
        CPU& c = cur->cpu;
        recent_pc[recent_pos++ % 32] = c.pc; if (recent_count < 32) recent_count++;
        {
            ProfScope ps(0);
            // Run up to 4 chunks of this thread before re-scanning the others: nothing can change what is
            // runnable unless an SVC ran (it may signal/wake) or a timer deadline (vblank, DSP) is reached.
            for (int burst = 0; burst < 4; ++burst) {
                const uint64_t serial_before = svc_serial;
                LARGE_INTEGER pt0; if (prof_on) QueryPerformanceCounter(&pt0);
                uint32_t entry_pc = c.pc;
                if (hook_pc) hook_check(c);
                if (!g_probes.empty()) probe_check(c);
                if (c.pc == 0x10258c && g_fps_scene_vt && page_committed[c.r[0] >> 12]) { uint32_t sc = LD32(c.r[0]); g_scene_vt = sc && page_committed[sc >> 12] ? LD32(sc) : 0; }
                if (c.pc == 0x10258c && getenv("DENPA_SCENE_LOG") && page_committed[c.r[0] >> 12]) { static uint32_t lastv = 0; uint32_t sc = LD32(c.r[0]); uint32_t vt = sc && page_committed[sc >> 12] ? LD32(sc) : 0; if (vt != lastv) { lastv = vt; printf("[scene v%u] manager %08x scene %08x vtable %08x\n", vblanks, c.r[0], sc, vt); } }
                if (!g_skip_pcs.empty() && (vblanks & 1)) for (uint32_t f : g_skip_pcs) if (c.pc == f) { c.pc = c.r[14]; break; }   // DENPA_SKIP experiment
                if (g_warp_active) warp_on_dispatch(c);
                if (g_override_count && override_run(c)) {}          // hand-written replacement of a translated function (decomp/)
                else if (c.pc & 1) thumb(c);
                else {
                    uint32_t ci = (c.pc - TEXT_BASE) / CHUNK_BYTES;
                    if (c.pc < TEXT_BASE || ci >= TEXT_CHUNKS) bad_pc(c);
                    CHUNKS[ci](c);
                }
                if (prof_on || prof_entries_on) {    // per-chunk guest profile, bucketed by 256-byte code blocks
                    LARGE_INTEGER pt1; QueryPerformanceCounter(&pt1);
                    auto& e = prof_chunks[entry_pc >> 8]; e.first += pt1.QuadPart - pt0.QuadPart; e.second++;
                    if (prof_entries_on) { ++prof_count[entry_pc]; if (prof_entries.insert(entry_pc).second) prof_order.push_back({entry_pc, vblanks}); }
                }
                if (g_watch_addr && page_committed[g_watch_addr >> 12]) { uint32_t nv = LD32(g_watch_addr); if (nv != g_watch_val) { if (g_watch_n++ < 40) printf("[watch v%u] %08x: %08x -> %08x (%f -> %f) chunk entry %08x thread %u pc-after %08x lr %08x r8 %08x [r8+10] %08x\n", vblanks, g_watch_addr, g_watch_val, nv, *(float*)&g_watch_val, *(float*)&nv, entry_pc, c.id, c.pc, c.r[14], c.r[8], page_committed[c.r[8] >> 12] ? LD32(c.r[8] + 0x10) : 0); g_watch_val = nv; } }
                now_ns += 50;
                if (svc_serial != serial_before || cur->done || cur->waiting || !host_running || now_ns >= next_vblank || now_ns >= next_dsp_tick) break;
                ++dispatches;
            }
        }
    }
    audio_close();
    report();
    return 0;
}
