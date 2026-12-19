#include "override.h"
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <string>
unsigned g_override_count = 0;
CPU* g_ov_cpu = nullptr;
uint32_t g_ov_skip_once = 0;
bool g_ov_ret_float = false, g_ov_quiet = false;
struct OvEntry { uint32_t pc; OverrideFn fn; const char* name; unsigned long long calls; };
static std::vector<OvEntry>& table() { static std::vector<OvEntry> t; return t; }
static std::vector<uint8_t>& bits() { static std::vector<uint8_t> b(0x400000 / 4 / 8 + 1); return b; }
static bool disabled() { static const bool d = getenv("DENPA_NO_OVERRIDE") != nullptr; return d; }
void override_register(uint32_t pc, OverrideFn fn, const char* name) {
    table().push_back({pc, fn, name, 0});
    bits()[(pc - 0x100000) >> 5] |= 1u << (((pc - 0x100000) >> 2) & 7);
    if (!disabled()) g_override_count = (unsigned)table().size();
}
static struct OvReport { ~OvReport() { if (!getenv("DENPA_OVERRIDE_STATS")) return; for (OvEntry& e : table()) printf("override %08x %s: %llu calls\n", e.pc, e.name, e.calls); } } g_ov_report;
// DENPA_OVERRIDE_ONLY=Name1,Name2: only these overrides are active (to test one function in isolation, with its callers still translated)
static bool only_allows(const char* name) {
    static const char* e = getenv("DENPA_OVERRIDE_ONLY"); if (!e) return true;
    std::string list = std::string(",") + e + ","; return list.find(std::string(",") + name + ",") != std::string::npos;
}
bool override_run(CPU& c) {
    if (g_ov_skip_once && c.pc == g_ov_skip_once) { g_ov_skip_once = 0; return false; }
    uint32_t o = c.pc - 0x100000;
    if (o >= 0x400000 || !(bits()[o >> 5] & (1u << ((o >> 2) & 7)))) return false;
    for (OvEntry& e : table()) if (e.pc == c.pc && only_allows(e.name)) { ++e.calls; CPU* prev = g_ov_cpu; g_ov_cpu = &c; if (shadow_enabled()) { shadow_run(c, e.fn, e.name, e.pc); if (g_ov_skip_once == e.pc && c.pc == e.pc) { g_ov_skip_once = 0; g_ov_cpu = prev; return false; } } else e.fn(c); g_ov_cpu = prev; return true; }
    return false;
}
