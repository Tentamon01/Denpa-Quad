// Area warp for testing (game 1). Uses the game's own "enter dungeon" routine and scene request, so no code is patched.
// Dungeon names come from the running game and the floor lists from the player's own extracted files; no game data here.
#include "options.h"
#include "rt.h"
#include "warp.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

extern std::string game_dir;                                 // extracted\1
bool cheats_mem_ok(uint32_t a, uint32_t n);

bool g_warp_active = false;
static const uint32_t FN_TAKE_SCENE = 0x001DC564;            // r0 = next scene id or -1; scenes poll it
static const uint32_t FN_IDLE = 0x001D8834, IDLE_LR = 0x00278834, IDLE_RESUME = 0x002787FC;   // walking in a dungeon: no poll, so step in here
static const uint32_t FN_ENTER = 0x001CA528;                 // (area, dungeon, map id, entrance, sp[0] = flag)
static const uint32_t FN_GOTO_MAP = 0x00292730;              // (area, map id, entrance); map id 0 = outside
static const uint32_t FN_SET_FIELD = 0x001E7D84, FN_GET_FIELD = 0x001E76E0;   // (save, field, index, pointer)
static const uint32_t NEXT_SCENE = 0x002EF654, SAVE_PTR = 0x002EF478, AREA_OFF = 0x3FC, TABLES = 0x002EC8D0, DUNGEONS_OFF = 0x330;
enum { SCENE_FIELD = 3, SCENE_ISLAND = 5, FIELD_PROGRESS = 0x3F };   // progress per dungeon: 0 = never entered (plays the intro), 3 = cleared
enum { ID_ISLAND = 2000, ID_CANCEL, ID_FLOOR = 2100, MAX_FLOORS = 400 };

struct Floor { int dungeon; uint32_t map; std::wstring label; };
static std::vector<Floor> floors;
static HMENU warp_menu;
static std::string product;
static int supported = -1;                                   // -1 = not checked yet
static struct { int step = 0; bool from_idle = false; int dungeon = 0; uint32_t map = 0; int entrance = 0; std::wstring label; CPU saved; } w;

void warp_init(const std::string& product_code) { product = product_code; }
static bool warp_supported() {
    static const uint32_t check[][2] = {{FN_TAKE_SCENE, 0xE59F1010}, {FN_ENTER, 0xE92D4FF8}, {FN_GOTO_MAP, 0xE92D40F8}};
    if (supported < 0) {
        supported = product.compare(0, 10, "CTR-N-JD8E") == 0;
        if (supported) for (auto& c : check) if (!cheats_mem_ok(c[0], 4) || LD32(c[0]) != c[1]) supported = 0;
    }
    return supported == 1;
}
static void say(const std::wstring& s) { if (g_opt_hooks.status) g_opt_hooks.status(s); }
static void warp_to(int dungeon, uint32_t map, int entrance, const std::wstring& label) {
    if (!warp_supported() || w.step > 1) return;
    w.dungeon = dungeon; w.map = map; w.entrance = entrance; w.label = label; w.step = 1; g_warp_active = true;
    say(L"Warp: " + label + L" (waits for a battle or message to end)");
}

// Called before every dispatch while a warp is active. Guest routines are called one after the other with their return
// address set to FN_TAKE_SCENE, which brings control back here; then the registers are restored.
void warp_on_dispatch(CPU& c) {
    if (w.step == 1) {
        const bool poll = c.pc == FN_TAKE_SCENE;
        const bool idle = c.pc == FN_IDLE && c.r[14] == IDLE_LR && cheats_mem_ok(c.r[0], 0x28) && !LD32(c.r[0] + 0xC) && !LD8(c.r[0] + 0x24);
        if ((!poll && !idle) || LD32(NEXT_SCENE) != 0xFFFFFFFF || !cheats_mem_ok(LD32(SAVE_PTR), 0x1200)) return;
        w.saved = c; w.from_idle = idle; w.step = 2;
    } else if (c.pc != FN_TAKE_SCENE || c.id != w.saved.id) return;
    const uint32_t save = LD32(SAVE_PTR), sp = w.saved.r[13] - 32, tmp = sp + 16;
    auto call = [&](uint32_t fn, uint32_t a, uint32_t b, uint32_t d, uint32_t e) { c.r[0] = a; c.r[1] = b; c.r[2] = d; c.r[3] = e; c.r[13] = sp; c.r[14] = FN_TAKE_SCENE; c.pc = fn; };
    const bool known = w.map && w.dungeon >= 1 && w.dungeon < 14;
    switch (w.step++) {
    case 2:
        if (known) { ST32(tmp, 0); call(FN_GET_FIELD, save, FIELD_PROGRESS, w.dungeon - 1, tmp); return; }
        ++w.step; [[fallthrough]];
    case 3:
        if (known && !LD8(tmp)) { ST32(tmp, 1); call(FN_SET_FIELD, save, FIELD_PROGRESS, w.dungeon - 1, tmp); w.step = 4; return; }
        w.step = 5; [[fallthrough]];
    case 4:
        ST32(sp, 0); w.step = 5;
        if (w.map) call(FN_ENTER, save + AREA_OFF, w.dungeon, w.map, w.entrance); else call(FN_GOTO_MAP, save + AREA_OFF, 0, 0, 0);
        return;
    default:
        c = w.saved; w.step = 0; g_warp_active = false;
        ST32(NEXT_SCENE, w.map ? SCENE_FIELD : SCENE_ISLAND);
        if (w.from_idle) c.pc = IDLE_RESUME;                 // same function, at its own "take the next scene" step
        printf("warp: scene requested (dungeon %d map %08x%s)\n", w.dungeon, w.map, w.from_idle ? ", from a dungeon" : ""); fflush(stdout);
        say(L"Warped to " + w.label);
    }
}

// ---- list of areas -------------------------------------------------------------------------------------------------
static uint32_t rd32(const std::vector<uint8_t>& d, size_t o) { uint32_t v = 0; if (o + 4 <= d.size()) memcpy(&v, &d[o], 4); return v; }
static std::vector<uint8_t> lz_decode(const uint8_t* d, size_t n) {   // Nintendo LZ10 / LZ11
    std::vector<uint8_t> out; if (n < 4) return out;
    const int kind = d[0]; const size_t size = d[1] | d[2] << 8 | d[3] << 16; size_t p = 4; out.reserve(size);
    while (out.size() < size && p < n) {
        const int flags = d[p++];
        for (int i = 0; i < 8 && out.size() < size && p < n; ++i) {
            if (!(flags & (0x80 >> i))) { out.push_back(d[p++]); continue; }
            if (p + 4 > n + 2) return out;
            const int b = d[p], t = b >> 4; size_t len, disp;
            auto at = [&](size_t k) { return k < n ? (int)d[k] : 0; };
            if (kind == 0x10) { len = t + 3; disp = ((b & 15) << 8 | at(p + 1)) + 1; p += 2; }
            else if (t == 0) { len = ((b & 15) << 4 | at(p + 1) >> 4) + 17; disp = ((at(p + 1) & 15) << 8 | at(p + 2)) + 1; p += 3; }
            else if (t == 1) { len = ((b & 15) << 12 | at(p + 1) << 4 | at(p + 2) >> 4) + 273; disp = ((at(p + 2) & 15) << 8 | at(p + 3)) + 1; p += 4; }
            else { len = t + 1; disp = ((b & 15) << 8 | at(p + 1)) + 1; p += 2; }
            if (disp > out.size()) return out;
            while (len-- && out.size() < size) out.push_back(out[out.size() - disp]);
        }
    }
    return out;
}
static std::wstring game_text(unsigned id) {                 // main message table ("GMSG") in the game's heap
    static uint32_t table = 0;
    if (!table) for (uint32_t a = 0x08000000; a < 0x0C000000 && !table; a += 4) {
        if (!(a & 0xFFF) && !cheats_mem_ok(a, 0x1000)) { a += 0xFFC; continue; }
        if (LD32(a) == 0x47534D47 && cheats_mem_ok(a, 0x20) && LD32(a + 12) > 0x800 && LD32(a + 12) < 0x4000) table = a;
    }
    std::wstring s; if (!table || id >= LD32(table + 12)) return s;
    const uint32_t offs = LD32(table + 0x18), base = LD32(table + 0x1C);
    if (!cheats_mem_ok(offs + id * 4, 4)) return s;
    for (uint32_t p = base + LD32(offs + id * 4); s.size() < 60 && cheats_mem_ok(p, 2) && LD16(p); p += 2) if (LD16(p) >= 32) s += (wchar_t)LD16(p);
    return s;
}
static void build_list() {
    if (!floors.empty() || !warp_supported() || !cheats_mem_ok(TABLES, 4)) return;
    const uint32_t ctx = LD32(TABLES); if (!cheats_mem_ok(ctx + DUNGEONS_OFF, 4)) return;
    const uint32_t t = LD32(ctx + DUNGEONS_OFF); if (!cheats_mem_ok(t, 20)) return;
    const uint32_t rows = LD32(t), stride = LD32(t + 4), base = LD32(t + 16);
    if (rows > 64 || stride != 24 || !cheats_mem_ok(base, rows * stride)) return;
    std::vector<uint8_t> file;
    if (FILE* f = fopen((game_dir + "\\romfs\\A90C8038").c_str(), "rb")) {
        fseek(f, 0, SEEK_END); file.resize(ftell(f)); fseek(f, 0, SEEK_SET); file.resize(fread(file.data(), 1, file.size(), f)); fclose(f);
    }
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> entry;  // hash -> offset, size
    for (uint32_t i = 0; i < rd32(file, 8) && 12 + 28 * (i + 1) <= file.size(); ++i) entry[rd32(file, 12 + 28 * i)] = {rd32(file, 12 + 28 * i + 12), rd32(file, 12 + 28 * i + 8)};
    for (uint32_t d = 1; d < rows && d <= 11; ++d) {          // 12+ are a duplicate and the developers' samples
        auto it = entry.find(LD32(base + d * stride + 4));
        if (it == entry.end() || (size_t)it->second.first + it->second.second > file.size()) continue;
        const uint8_t* p = &file[it->second.first];
        std::vector<uint8_t> r = p[0] == 0x10 || p[0] == 0x11 ? lz_decode(p, it->second.second) : std::vector<uint8_t>(p, p + it->second.second);
        const std::wstring name = game_text(LD16(base + d * stride + 16));
        const uint32_t count = rd32(r, 4); uint32_t found = 0; std::map<int, int> same;
        for (size_t k = 8; k + 60 <= r.size() && found < count; ) {   // floor records: map id, +24 floor number, +45 = 0xFB
            int16_t n; memcpy(&n, &r[k + 24], 2);
            if (r[k + 45] != 0xFB || rd32(r, k) < 0x1000000 || !n || n < -30 || n > 40) { k += 2; continue; }
            wchar_t s[96]; const int room = ++same[n];
            int len = swprintf(s, 96, n < 0 ? L"B%dF" : L"%dF", n < 0 ? -n : n);
            if (room > 1) swprintf(s + len, 96 - len, L" - part %d", room);
            floors.push_back({(int)d, rd32(r, k), (name.empty() ? L"Dungeon " + std::to_wstring(d) : name) + L"\n" + s});
            ++found; k += 60;
        }
    }
    printf("warp: %zu areas listed\n", floors.size()); fflush(stdout);
}

// ---- menu ----------------------------------------------------------------------------------------------------------
void warp_attach_menu(HMENU bar) {
    if (product.compare(0, 10, "CTR-N-JD8E") != 0) return;
    warp_menu = CreatePopupMenu();
    AppendMenuW(warp_menu, MF_STRING | MF_GRAYED, ID_ISLAND, L"&Island Map");
    AppendMenuW(warp_menu, MF_STRING | MF_GRAYED, ID_CANCEL, L"&Cancel the waiting warp");
    AppendMenuW(warp_menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)warp_menu, L"&Warp");
}
static std::wstring one_line(std::wstring s) { size_t n = s.find(L'\n'); if (n != s.npos) s.replace(n, 1, L" "); return s; }
void warp_menu_opening(HMENU opened) {
    if (!warp_menu || opened != warp_menu) return;
    const bool ready = warp_supported() && cheats_mem_ok(SAVE_PTR, 4) && cheats_mem_ok(LD32(SAVE_PTR), 0x1200);
    if (ready && floors.empty()) {
        build_list();
        HMENU sub = nullptr; int cur = -1;
        for (size_t i = 0; i < floors.size() && i < MAX_FLOORS; ++i) {
            const size_t n = floors[i].label.find(L'\n');
            if (floors[i].dungeon != cur) { cur = floors[i].dungeon; sub = CreatePopupMenu(); AppendMenuW(warp_menu, MF_POPUP, (UINT_PTR)sub, floors[i].label.substr(0, n).c_str()); }
            AppendMenuW(sub, MF_STRING, ID_FLOOR + i, floors[i].label.substr(n + 1).c_str());
        }
    }
    EnableMenuItem(warp_menu, ID_ISLAND, MF_BYCOMMAND | (ready ? MF_ENABLED : MF_GRAYED));
    EnableMenuItem(warp_menu, ID_CANCEL, MF_BYCOMMAND | (w.step == 1 ? MF_ENABLED : MF_GRAYED));
}
bool warp_on_command(WPARAM wp) {
    const int id = LOWORD(wp);
    if (id == ID_ISLAND) { warp_to(0, 0, 0, L"Island Map"); return true; }
    if (id == ID_CANCEL) { if (w.step == 1) { w.step = 0; g_warp_active = false; say(L"Warp cancelled"); } return true; }
    if (id < ID_FLOOR || id >= ID_FLOOR + (int)floors.size()) return false;
    const Floor& f = floors[id - ID_FLOOR]; warp_to(f.dungeon, f.map, 0, one_line(f.label));
    return true;
}
void warp_tick(unsigned vblank) {                            // testing: DENPA_WARP=<vblank>:<dungeon>:<map hex>[,...]; DENPA_WARP_LIST=<vblank>
    struct At { int at, d; unsigned m; }; static std::vector<At> todo; static bool parsed = false; static int list_at = -1;
    if (!parsed) {
        parsed = true; if (const char* l = getenv("DENPA_WARP_LIST")) list_at = atoi(l);
        for (const char* s = getenv("DENPA_WARP"); s && *s; ) { At a; if (sscanf(s, "%d:%d:%x", &a.at, &a.d, &a.m) == 3) todo.push_back(a); s = strchr(s, ','); if (s) ++s; }
    }
    if (list_at >= 0 && (int)vblank >= list_at) { list_at = -1; build_list(); for (auto& f : floors) printf("area %d %08x %ls\n", f.dungeon, f.map, one_line(f.label).c_str()); fflush(stdout); }
    if (!todo.empty() && (int)vblank >= todo[0].at) { At a = todo[0]; todo.erase(todo.begin()); warp_to(a.d, a.m, 0, L"test"); }
}
