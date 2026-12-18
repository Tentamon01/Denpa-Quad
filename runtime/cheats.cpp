// Cheats: Gateway / Action Replay style 3DS codes (the format Citra uses), applied once per frame to guest memory.
// File: cheats/<game>.txt
//   [Cheat name]
//   XXXXXXXX YYYYYYYY
//   ...
// A line "*enabled" right after the name turns it on at start. Hand-written; no game data.
#include "options.h"
#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>
#include <cstring>
#include <shellapi.h>

extern uint8_t* M;
bool cheats_mem_ok(uint32_t addr, uint32_t n);     // provided by main.cpp

struct Cheat { std::wstring name; std::vector<std::pair<uint32_t, uint32_t>> lines; bool on = false; };
static std::vector<Cheat> cheats;
static std::wstring cheat_file;
static HMENU cheat_menu;
enum { ID_CHEAT0 = 500, ID_CHEAT_MAX = 899, ID_CHEAT_RELOAD = 900, ID_CHEAT_EDIT };

static uint32_t rd32(uint32_t a) { return cheats_mem_ok(a, 4) ? *(uint32_t*)(M + a) : 0; }
static uint16_t rd16(uint32_t a) { return cheats_mem_ok(a, 2) ? *(uint16_t*)(M + a) : 0; }
static uint8_t rd8(uint32_t a) { return cheats_mem_ok(a, 1) ? M[a] : 0; }
static void wr32(uint32_t a, uint32_t v) { if (cheats_mem_ok(a, 4)) *(uint32_t*)(M + a) = v; }
static void wr16(uint32_t a, uint16_t v) { if (cheats_mem_ok(a, 2)) *(uint16_t*)(M + a) = v; }
static void wr8(uint32_t a, uint8_t v) { if (cheats_mem_ok(a, 1)) M[a] = v; }

// Gateway code interpreter (types 0-E and the D-codes), as documented for Gateway/Citra.
static void run_cheat(const Cheat& c, uint32_t pad) {
    uint32_t offset = 0, data = 0, loop_start = 0, loop_count = 0; bool in_loop = false;
    int skip_depth = 0, cond_depth = 0;    // nested conditionals: skip_depth > 0 means "inside a false block"
    for (size_t i = 0; i < c.lines.size(); ++i) {
        uint32_t a = c.lines[i].first, v = c.lines[i].second, type = a >> 28, addr = (a & 0x0FFFFFFF) + offset;
        if (skip_depth) {   // only track structure while skipping
            if (type >= 3 && type <= 0xA) ++skip_depth;
            else if (a == 0xDD000000) ++skip_depth;
            else if (a >> 24 == 0xD0) --skip_depth;
            else if (a >> 24 == 0xD2) skip_depth = 0;
            continue;
        }
        switch (type) {
        case 0x0: wr32(addr, v); break;
        case 0x1: wr16(addr, (uint16_t)v); break;
        case 0x2: wr8(addr, (uint8_t)v); break;
        case 0x3: ++cond_depth; if (!(v > rd32(addr))) skip_depth = 1; break;      // if v > [a]
        case 0x4: ++cond_depth; if (!(v < rd32(addr))) skip_depth = 1; break;      // if v < [a]
        case 0x5: ++cond_depth; if (!(v == rd32(addr))) skip_depth = 1; break;
        case 0x6: ++cond_depth; if (!(v != rd32(addr))) skip_depth = 1; break;
        case 0x7: case 0x8: case 0x9: case 0xA: {                                    // 16-bit compares with mask (v>>16)
            uint16_t val = rd16(addr) & ~(uint16_t)(v >> 16), ref = (uint16_t)v; bool t;
            t = type == 7 ? ref > val : type == 8 ? ref < val : type == 9 ? ref == val : ref != val;
            ++cond_depth; if (!t) skip_depth = 1; break;
        }
        case 0xB: offset = rd32(addr); break;                                        // offset = [a + offset]
        case 0xC: loop_start = (uint32_t)i; loop_count = v; in_loop = true; break;
        case 0xD:
            switch (a >> 24) {
            case 0xD0: if (cond_depth) --cond_depth; break;                          // end if
            case 0xD1:                                                               // next (loop)
                if (in_loop && loop_count) { --loop_count; i = loop_start; } else in_loop = false;
                break;
            case 0xD2:                                                               // end all: next + clear everything
                if (in_loop && loop_count) { --loop_count; i = loop_start; break; }
                in_loop = false; offset = 0; data = 0; cond_depth = 0; break;
            case 0xD3: offset = v; break;
            case 0xD4: data += v; break;
            case 0xD5: data = v; break;
            case 0xD6: wr32(v + offset, data); offset += 4; break;
            case 0xD7: wr16(v + offset, (uint16_t)data); offset += 2; break;
            case 0xD8: wr8(v + offset, (uint8_t)data); offset += 1; break;
            case 0xD9: data = rd32(v + offset); break;
            case 0xDA: data = rd16(v + offset); break;
            case 0xDB: data = rd8(v + offset); break;
            case 0xDC: offset += v; break;
            case 0xDD: ++cond_depth; if ((pad & v) != v) skip_depth = 1; break;      // if keys held
            }
            break;
        case 0xE: {                                                                  // patch: copy v bytes that follow
            uint32_t n = v; size_t k = i + 1; std::vector<uint8_t> bytes;
            for (; k < c.lines.size() && bytes.size() < n; ++k) for (uint32_t w : {c.lines[k].first, c.lines[k].second})
                for (int b = 0; b < 4; ++b) bytes.push_back((uint8_t)(w >> (b * 8)));
            for (uint32_t b = 0; b < n && b < bytes.size(); ++b) wr8(addr + b, bytes[b]);
            i = k - 1; break;
        }
        case 0xF: break;
        }
    }
}

void cheats_frame(uint32_t pad) { for (const Cheat& c : cheats) if (c.on && M) run_cheat(c, pad); }

static void rebuild_menu() {
    if (!cheat_menu) return;
    while (GetMenuItemCount(cheat_menu) > 0) DeleteMenu(cheat_menu, 0, MF_BYPOSITION);
    if (cheats.empty()) AppendMenuW(cheat_menu, MF_STRING | MF_GRAYED, 0, L"(no cheats in the file)");
    for (size_t i = 0; i < cheats.size() && ID_CHEAT0 + i <= ID_CHEAT_MAX; ++i)
        AppendMenuW(cheat_menu, MF_STRING | (cheats[i].on ? MF_CHECKED : 0), ID_CHEAT0 + i, cheats[i].name.c_str());
    AppendMenuW(cheat_menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(cheat_menu, MF_STRING, ID_CHEAT_EDIT, L"&Edit cheats file...");
    AppendMenuW(cheat_menu, MF_STRING, ID_CHEAT_RELOAD, L"&Reload cheats file");
}

void cheats_load(const std::string& game) {
    CreateDirectoryW(L"cheats", nullptr);
    wchar_t rel[64], full[MAX_PATH]; swprintf(rel, 64, L"cheats\\%hs.txt", game.c_str());
    GetFullPathNameW(rel, MAX_PATH, full, nullptr); cheat_file = full;
    std::vector<std::wstring> was_on; for (auto& c : cheats) if (c.on) was_on.push_back(c.name);
    cheats.clear();
    FILE* f = _wfopen(cheat_file.c_str(), L"rb");
    if (!f) {   // create an explanatory empty file
        if ((f = _wfopen(cheat_file.c_str(), L"wb"))) {
            fputs("; Cheats for this game, in Gateway / Action Replay (Citra) format. One block per cheat:\r\n"
                  ";   [Name]\r\n;   XXXXXXXX YYYYYYYY\r\n"
                  "; Add a line *enabled under the name to have it on at start. Toggle cheats in the game's Cheats menu.\r\n", f);
            fclose(f);
        }
        rebuild_menu(); return;
    }
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char* p = line; while (*p == ' ' || *p == '\t') ++p;
        if (*p == ';' || *p == '#' || *p == '\r' || *p == '\n' || !*p) continue;
        if (*p == '[') {
            char* e = strchr(p, ']'); if (e) *e = 0;
            Cheat c; int n = MultiByteToWideChar(CP_UTF8, 0, p + 1, -1, nullptr, 0);
            c.name.resize(n ? n - 1 : 0); if (n > 1) MultiByteToWideChar(CP_UTF8, 0, p + 1, -1, &c.name[0], n);
            for (auto& w : was_on) if (w == c.name) c.on = true;
            cheats.push_back(c); continue;
        }
        if (cheats.empty()) continue;
        if (!_strnicmp(p, "*enabled", 8)) { cheats.back().on = true; continue; }
        unsigned a, v; if (sscanf(p, "%x %x", &a, &v) == 2) cheats.back().lines.push_back({a, v});
    }
    fclose(f);
    rebuild_menu();
}

void cheats_attach_menu(HMENU bar) {
    cheat_menu = CreatePopupMenu();
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)cheat_menu, L"&Cheats");
    rebuild_menu();
}

bool cheats_on_command(HWND w, WPARAM wp) {
    int id = LOWORD(wp);
    if (id >= ID_CHEAT0 && id <= ID_CHEAT_MAX && (size_t)(id - ID_CHEAT0) < cheats.size()) {
        Cheat& c = cheats[id - ID_CHEAT0]; c.on = !c.on;
        CheckMenuItem(cheat_menu, id, MF_BYCOMMAND | (c.on ? MF_CHECKED : MF_UNCHECKED));
        if (g_opt_hooks.status) g_opt_hooks.status((c.on ? L"Cheat on: " : L"Cheat off: ") + c.name);
        return true;
    }
    if (id == ID_CHEAT_EDIT) { ShellExecuteW(w, L"open", L"notepad.exe", (L"\"" + cheat_file + L"\"").c_str(), nullptr, SW_SHOWNORMAL); return true; }
    if (id == ID_CHEAT_RELOAD) {
        char g[MAX_PATH] = {}; std::wstring stem = cheat_file.substr(cheat_file.find_last_of(L"\\") + 1);
        stem = stem.substr(0, stem.size() - 4); WideCharToMultiByte(CP_UTF8, 0, stem.c_str(), -1, g, MAX_PATH, nullptr, nullptr);
        cheats_load(g);
        if (g_opt_hooks.status) g_opt_hooks.status(L"Cheats reloaded");
        DrawMenuBar(w); return true;
    }
    return false;
}
