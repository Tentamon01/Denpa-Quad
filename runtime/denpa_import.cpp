// Import Denpa Men queued by the launcher into the running game (game 1 for now). Hand-written; no game data.
// The launcher writes denpa/inbox/<game>/*.denpa (text: name=, level=, genome=<40 hex digits>). The game keeps its
// save data packed in memory (see NOTES.md, "FlagData"); importing fills a free Denpa Man slot there, and the game
// writes it to savedata.bin the next time the player saves.
#include "options.h"
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <random>
#include <algorithm>
#include <shellapi.h>

extern uint8_t* M;
bool cheats_mem_ok(uint32_t addr, uint32_t n);

static std::string game_id;              // "1".."4" (the extracted folder name)
static std::string product;              // product code from the image header
static uint32_t blob = 0;                // guest address of the packed save section (game 1: file offset 0x98)
static HMENU denpa_menu;
enum { ID_IMPORT = 950, ID_OPEN_INBOX };

// Game 1 (CTR-N-JD8E) FlagData fields used for Denpa Men: bit offset, width, inner count. 158 slots, slot 0 = hero.
struct Field { uint32_t off, width, inner; };
static const Field F_LEVEL{0x12af, 7, 1}, F_EXP{0x1701, 9, 1}, F_16{0x1c8f, 7, 1}, F_XP{0x20e1, 24, 1}, F_CAUGHT{0x2fb1, 1, 1},
    F_19{0x304f, 7, 1}, F_ID{0x34a1, 8, 6}, F_GENOME{0x5241, 8, 20}, F_NAME{0xb501, 16, 12}, F_FOUND{0x12b81, 32, 2},   // found: s64 ms since 2000-01-01 (local)
    F_EQ[4] = {{0x15301, 10, 1}, {0x1592d, 10, 1}, {0x15f59, 10, 1}, {0x16585, 10, 1}};
// Counters next to the roster: 0x13 = Denpa Men owned (hero included), 0x3E = Denpa Men caught so far.
static const Field F_OWNED{0x12a7, 8, 1}, F_CAUGHT_TOTAL{0x180e5, 16, 1};
static const unsigned SLOTS = 158, FIRST_FREE_SLOT = 8;     // slots 1-7 are reserved by the game (story Denpa Men)

// After a save state is loaded the boot-time read never happened: find the save-section object instead
// (game 1: vtable 0x002E06A4, size 0x31AF, data pointer) in the application heap.
static void find_blob() {
    for (uint32_t a = 0x08000000; a < 0x0C000000; a += 4) {
        if ((a & 0xFFF) == 0 && !cheats_mem_ok(a, 0x1000)) { a += 0xFFC; continue; }
        if (*(uint32_t*)(M + a) == 0x002E06A4 && cheats_mem_ok(a + 8, 4) && *(uint32_t*)(M + a + 4) == 0x31AF) {
            uint32_t d = *(uint32_t*)(M + a + 8); if (cheats_mem_ok(d, 0x31AF)) { blob = d; return; }
        }
    }
}
static bool supported() {
    if (product != "CTR-N-JD8E") return false;
    if (!blob || !cheats_mem_ok(blob, 0x31AF)) find_blob();
    return blob && cheats_mem_ok(blob, 0x31AF);
}
static uint32_t getbits(uint32_t pos, uint32_t w) {
    uint32_t v = 0; for (uint32_t k = 0; k < w; ++k) { uint32_t p = pos + k; if (M[blob + (p >> 3)] >> (p & 7) & 1) v |= 1u << k; } return v;
}
static void setbits(uint32_t pos, uint32_t w, uint32_t v) {
    for (uint32_t k = 0; k < w; ++k) { uint32_t p = pos + k; uint8_t& b = M[blob + (p >> 3)]; if (v >> k & 1) b |= 1 << (p & 7); else b &= ~(1 << (p & 7)); }
}
static uint32_t get(const Field& f, unsigned slot, unsigned j = 0) { return getbits(f.off + (slot * f.inner + j) * f.width, f.width); }
static void put(const Field& f, unsigned slot, unsigned j, uint32_t v) { setbits(f.off + (slot * f.inner + j) * f.width, f.width, v); }

void denpa_import_init(const std::string& game, const std::string& product_code) { game_id = game; product = product_code; }
// Called by the file system when the game reads its save: remembers where section 1 lives in memory.
void denpa_import_on_save_read(const std::string& path, uint64_t offset, uint32_t dest) {
    if (path.size() >= 12 && path.compare(path.size() - 12, 12, "savedata.bin") == 0 && offset == 0x98) blob = dest;
}

static std::wstring inbox_dir() { return L"denpa\\inbox\\" + std::wstring(game_id.begin(), game_id.end()); }
static std::vector<std::wstring> inbox_files() {
    std::vector<std::wstring> out; WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((inbox_dir() + L"\\*.denpa").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do out.push_back(inbox_dir() + L"\\" + fd.cFileName); while (FindNextFileW(h, &fd));
    FindClose(h); return out;
}
struct Incoming { std::wstring name; unsigned level = 1; uint8_t genome[20]{}; bool ok = false; };
static Incoming parse(const std::wstring& file) {
    Incoming d; FILE* f = _wfopen(file.c_str(), L"rb"); if (!f) return d;
    char line[512]; bool has_genome = false;
    while (fgets(line, sizeof line, f)) {
        char* e = strpbrk(line, "\r\n"); if (e) *e = 0;
        if (!strncmp(line, "name=", 5)) { int n = MultiByteToWideChar(CP_UTF8, 0, line + 5, -1, nullptr, 0); d.name.resize(n > 0 ? n - 1 : 0); if (n > 1) MultiByteToWideChar(CP_UTF8, 0, line + 5, -1, &d.name[0], n); }
        else if (!strncmp(line, "level=", 6)) d.level = (unsigned)std::max(1, std::min(99, atoi(line + 6)));
        else if (!strncmp(line, "genome=", 7) && strlen(line + 7) >= 40) {
            has_genome = true; for (int i = 0; i < 20; ++i) { unsigned v; sscanf(line + 7 + i * 2, "%2x", &v); d.genome[i] = (uint8_t)v; }
        }
    }
    fclose(f);
    d.ok = has_genome && !d.name.empty();
    if (d.name.size() > 12) d.name.resize(12);
    return d;
}

static int import_all() {
    if (!supported()) return -1;
    std::mt19937 rng((unsigned)GetTickCount64());
    int done = 0;
    for (const std::wstring& file : inbox_files()) {
        Incoming d = parse(file); if (!d.ok) continue;
        unsigned slot = 0;
        for (unsigned s = FIRST_FREE_SLOT; s < SLOTS; ++s) if (!get(F_NAME, s, 0) && !get(F_CAUGHT, s)) { slot = s; break; }
        if (!slot) break;                                       // no room left
        put(F_LEVEL, slot, 0, d.level); put(F_EXP, slot, 0, 0); put(F_16, slot, 0, 0); put(F_XP, slot, 0, 0);
        put(F_CAUGHT, slot, 0, 1); put(F_19, slot, 0, 0);
        for (unsigned j = 0; j < 6; ++j) put(F_ID, slot, j, rng() & 0xFF);
        for (unsigned j = 0; j < 20; ++j) put(F_GENOME, slot, j, d.genome[j]);
        for (unsigned j = 0; j < 12; ++j) put(F_NAME, slot, j, j < d.name.size() ? d.name[j] : 0);
        {   // found today (the PC's local date), like a fresh catch
            FILETIME utc, local; GetSystemTimeAsFileTime(&utc); FileTimeToLocalFileTime(&utc, &local);
            int64_t ms = (int64_t)((((uint64_t)local.dwHighDateTime << 32) | local.dwLowDateTime) / 10000) - 12591158400000ll;   // 1601 -> 2000
            put(F_FOUND, slot, 0, (uint32_t)ms); put(F_FOUND, slot, 1, (uint32_t)((uint64_t)ms >> 32));
        }
        for (const Field& e : F_EQ) put(e, slot, 0, 0);
        put(F_OWNED, 0, 0, std::min<uint32_t>(get(F_OWNED, 0) + 1, 255));
        put(F_CAUGHT_TOTAL, 0, 0, std::min<uint32_t>(get(F_CAUGHT_TOTAL, 0) + 1, 0xFFFF));
        CreateDirectoryW((inbox_dir() + L"\\imported").c_str(), nullptr);
        std::wstring to = inbox_dir() + L"\\imported\\" + file.substr(file.find_last_of(L'\\') + 1);
        DeleteFileW(to.c_str()); MoveFileW(file.c_str(), to.c_str());
        ++done;
    }
    return done;
}

static void refresh_menu() {
    if (!denpa_menu) return;
    wchar_t s[96]; size_t n = inbox_files().size();
    swprintf(s, 96, L"&Import from launcher (%zu waiting)", n);
    ModifyMenuW(denpa_menu, ID_IMPORT, MF_BYCOMMAND | MF_STRING | (n && supported() ? 0 : MF_GRAYED), ID_IMPORT, s);
}
void denpa_import_attach_menu(HMENU bar) {
    denpa_menu = CreatePopupMenu();
    AppendMenuW(denpa_menu, MF_STRING, ID_IMPORT, L"&Import from launcher");
    AppendMenuW(denpa_menu, MF_STRING, ID_OPEN_INBOX, L"&Open inbox folder");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)denpa_menu, L"&Denpa Men");
}
void denpa_import_menu_opening() { refresh_menu(); }
bool denpa_import_on_command(HWND w, WPARAM wp) {
    int id = LOWORD(wp);
    if (id == ID_OPEN_INBOX) { CreateDirectoryW(L"denpa", nullptr); CreateDirectoryW(L"denpa\\inbox", nullptr); CreateDirectoryW(inbox_dir().c_str(), nullptr); ShellExecuteW(w, L"open", inbox_dir().c_str(), nullptr, nullptr, SW_SHOWNORMAL); return true; }
    if (id != ID_IMPORT) return false;
    int n = import_all();
    if (g_opt_hooks.status) {
        if (n < 0) g_opt_hooks.status(L"Import is not available yet (load your save first)");
        else { wchar_t s[96]; swprintf(s, 96, L"Imported %d Denpa Men - save in the game to keep them", n); g_opt_hooks.status(s); }
    }
    return true;
}
// Testing: DENPA_IMPORT_AT=<vblank> imports the inbox at that frame.
void denpa_import_tick(unsigned vblank) {
    static int at = getenv("DENPA_IMPORT_AT") ? atoi(getenv("DENPA_IMPORT_AT")) : -1;
    if (at >= 0 && (int)vblank >= at) { at = -1; int n = import_all(); printf("import: %d Denpa Men (blob %08x)\n", n, blob); fflush(stdout); }
}
