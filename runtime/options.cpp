// Per-game options (controls, audio, hotkeys) and the game window's menu. Hand-written; no game data.
#include "options.h"
#include "warp.h"
#include <commctrl.h>
#include <cstdio>
#include <vector>

Options g_opt;
OptionsHooks g_opt_hooks;
static std::wstring ini_path;

static const wchar_t* const PAD_NAMES[PAD_COUNT] = {L"A", L"B", L"Select", L"Start", L"Right", L"Left", L"Up", L"Down", L"R", L"L", L"X", L"Y"};
static const int PAD_DEFAULT[PAD_COUNT] = {'Z', 'X', VK_SHIFT, VK_RETURN, VK_RIGHT, VK_LEFT, VK_UP, VK_DOWN, 'E', 'Q', 'A', 'S'};
static const wchar_t* const HK_NAMES[HK_COUNT] = {L"Fast forward (hold)", L"Save state", L"Load state", L"Next state slot"};
static const int HK_DEFAULT[HK_COUNT] = {VK_TAB, VK_F5, VK_F8, VK_F6};

enum { ID_SAVE = 100, ID_LOAD, ID_SLOT1, ID_SLOT5 = ID_SLOT1 + 4, ID_FF_TOGGLE, ID_CONTROLS, ID_AUDIO, ID_EXIT,
       ID_RES1 = 300, ID_RES5 = ID_RES1 + 4, ID_TF0 = 310, ID_TF2 = ID_TF0 + 2, ID_FPS0 = 320, ID_FPS1 };

std::wstring options_key_name(int vk) {
    if (!vk) return L"(none)";
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    switch (vk) {   // extended keys need bit 24 for the right name
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_PRIOR: case VK_NEXT: case VK_END: case VK_HOME:
    case VK_INSERT: case VK_DELETE: case VK_DIVIDE: case VK_NUMLOCK: case VK_RCONTROL: case VK_RMENU: sc |= 0x100; break;
    }
    wchar_t name[64] = {};
    if (GetKeyNameTextW((LONG)(sc << 16), name, 64) > 0) return name;
    wchar_t buf[16]; swprintf(buf, 16, L"Key %d", vk); return buf;
}

void options_load(const std::string& game) {
    CreateDirectoryW(L"config", nullptr);
    wchar_t rel[64], full[MAX_PATH]; swprintf(rel, 64, L"config\\%hs.ini", game.c_str());
    GetFullPathNameW(rel, MAX_PATH, full, nullptr); ini_path = full;
    const wchar_t* f = ini_path.c_str();
    for (int i = 0; i < PAD_COUNT; ++i) g_opt.pad[i] = GetPrivateProfileIntW(L"Controls", PAD_NAMES[i], PAD_DEFAULT[i], f);
    for (int i = 0; i < HK_COUNT; ++i) g_opt.hotkey[i] = GetPrivateProfileIntW(L"Hotkeys", HK_NAMES[i], HK_DEFAULT[i], f);
    g_opt.vol_master = GetPrivateProfileIntW(L"Audio", L"Master", 100, f);
    g_opt.vol_music = GetPrivateProfileIntW(L"Audio", L"Music", 100, f);
    g_opt.vol_sfx = GetPrivateProfileIntW(L"Audio", L"Effects", 100, f);
    g_opt.res_scale = std::max(1, std::min(5, (int)GetPrivateProfileIntW(L"Graphics", L"Resolution", 1, f)));
    g_opt.tex_filter = std::max(0, std::min(2, (int)GetPrivateProfileIntW(L"Graphics", L"TextureFiltering", 0, f)));
    g_opt.fps60 = GetPrivateProfileIntW(L"Graphics", L"Fps60", 0, f) ? 1 : 0;
    g_opt.state_slot = std::max(1, std::min(5, (int)GetPrivateProfileIntW(L"States", L"Slot", 1, f)));
    g_opt.fast_forward_speed = GetPrivateProfileIntW(L"Hotkeys", L"FastForwardSpeed", 0, f) / 100.0f;
}

void options_save() {
    if (ini_path.empty()) return;
    const wchar_t* f = ini_path.c_str(); wchar_t v[16];
    auto put = [&](const wchar_t* sec, const wchar_t* key, int n) { swprintf(v, 16, L"%d", n); WritePrivateProfileStringW(sec, key, v, f); };
    for (int i = 0; i < PAD_COUNT; ++i) put(L"Controls", PAD_NAMES[i], g_opt.pad[i]);
    for (int i = 0; i < HK_COUNT; ++i) put(L"Hotkeys", HK_NAMES[i], g_opt.hotkey[i]);
    put(L"Hotkeys", L"FastForwardSpeed", (int)(g_opt.fast_forward_speed * 100));
    put(L"Audio", L"Master", g_opt.vol_master); put(L"Audio", L"Music", g_opt.vol_music); put(L"Audio", L"Effects", g_opt.vol_sfx);
    put(L"States", L"Slot", g_opt.state_slot);
    put(L"Graphics", L"Resolution", g_opt.res_scale); put(L"Graphics", L"TextureFiltering", g_opt.tex_filter); put(L"Graphics", L"Fps60", g_opt.fps60);
}

// ---------------------------------------------------------------- menu
static HMENU menu_bar, menu_slots;
static HMENU menu_gfx;
static void refresh_menu() {
    if (menu_gfx) {
        CheckMenuRadioItem(menu_gfx, ID_RES1, ID_RES5, ID_RES1 + g_opt.res_scale - 1, MF_BYCOMMAND);
        CheckMenuRadioItem(menu_gfx, ID_TF0, ID_TF2, ID_TF0 + g_opt.tex_filter, MF_BYCOMMAND);
        CheckMenuRadioItem(menu_gfx, ID_FPS0, ID_FPS1, ID_FPS0 + g_opt.fps60, MF_BYCOMMAND);
    }
    if (!menu_slots) return;
    for (int i = 0; i < 5; ++i) CheckMenuItem(menu_slots, ID_SLOT1 + i, MF_BYCOMMAND | (g_opt.state_slot == i + 1 ? MF_CHECKED : MF_UNCHECKED));
    auto label = [](HMENU m, UINT id, const wchar_t* text, int vk) {
        std::wstring s = text; s += L"\t"; s += options_key_name(vk);
        ModifyMenuW(m, id, MF_BYCOMMAND | MF_STRING, id, s.c_str());
    };
    HMENU emu = GetSubMenu(menu_bar, 0);
    label(emu, ID_SAVE, L"&Save state", g_opt.hotkey[HK_SAVE_STATE]);
    label(emu, ID_LOAD, L"&Load state", g_opt.hotkey[HK_LOAD_STATE]);
}
void options_attach_menu(HWND w) {
    menu_bar = CreateMenu();
    HMENU emu = CreatePopupMenu(); menu_slots = CreatePopupMenu();
    AppendMenuW(emu, MF_STRING, ID_SAVE, L"&Save state");
    AppendMenuW(emu, MF_STRING, ID_LOAD, L"&Load state");
    for (int i = 0; i < 5; ++i) { wchar_t s[16]; swprintf(s, 16, L"Slot &%d", i + 1); AppendMenuW(menu_slots, MF_STRING, ID_SLOT1 + i, s); }
    AppendMenuW(emu, MF_POPUP, (UINT_PTR)menu_slots, L"State s&lot");
    AppendMenuW(emu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(emu, MF_STRING, ID_EXIT, L"E&xit");
    HMENU opt = CreatePopupMenu();
    AppendMenuW(opt, MF_STRING, ID_CONTROLS, L"&Controls...");
    AppendMenuW(opt, MF_STRING, ID_AUDIO, L"&Audio...");
    menu_gfx = CreatePopupMenu();
    static const wchar_t* const RES[5] = {L"1x  (original, 400x240)", L"2x  (800x480)", L"3x  (1200x720)", L"4x  (1600x960)", L"5x  (2000x1200)"};
    for (int i = 0; i < 5; ++i) AppendMenuW(menu_gfx, MF_STRING, ID_RES1 + i, (std::wstring(L"Resolution: ") + RES[i]).c_str());
    AppendMenuW(menu_gfx, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu_gfx, MF_STRING, ID_TF0, L"Textures: as the game asks");
    AppendMenuW(menu_gfx, MF_STRING, ID_TF0 + 1, L"Textures: smooth (bilinear, 3D only)");
    AppendMenuW(menu_gfx, MF_STRING, ID_TF2, L"Textures: smoothest (trilinear + anisotropic, 3D only)");
    AppendMenuW(menu_gfx, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu_gfx, MF_STRING, ID_FPS0, L"Frame rate: original");
    AppendMenuW(menu_gfx, MF_STRING, ID_FPS1, L"Frame rate: 60 fps patch (experimental)");
    AppendMenuW(opt, MF_POPUP, (UINT_PTR)menu_gfx, L"&Graphics");
    AppendMenuW(menu_bar, MF_POPUP, (UINT_PTR)emu, L"&Game");
    AppendMenuW(menu_bar, MF_POPUP, (UINT_PTR)opt, L"&Options");
    cheats_attach_menu(menu_bar);
    denpa_import_attach_menu(menu_bar);
    warp_attach_menu(menu_bar);
    SetMenu(w, menu_bar);
    refresh_menu();
}
HMENU options_menu_bar() { return menu_bar; }

static void status(const std::wstring& s) { if (g_opt_hooks.status) g_opt_hooks.status(s); }
static void do_save() {
    if (!g_opt_hooks.save_state) return;
    if (!g_opt_hooks.save_state(g_opt.state_slot)) { wchar_t s[64]; swprintf(s, 64, L"Could not save state %d", g_opt.state_slot); status(s); }
}
static void do_load() {
    if (!g_opt_hooks.load_state) return;
    if (!g_opt_hooks.load_state(g_opt.state_slot)) { wchar_t s[64]; swprintf(s, 64, L"No state in slot %d", g_opt.state_slot); status(s); }
}
static void set_slot(int n) {
    g_opt.state_slot = n; options_save(); refresh_menu();
    wchar_t s[32]; swprintf(s, 32, L"State slot %d", n); status(s);
}

// ---------------------------------------------------------------- controls dialog
static HWND controls_wnd; static int controls_waiting = -1;      // index being rebound: pads, then hotkeys
static HWND controls_btn[PAD_COUNT + HK_COUNT];
static int* bind_slot(int i) { return i < PAD_COUNT ? &g_opt.pad[i] : &g_opt.hotkey[i - PAD_COUNT]; }
static void controls_refresh() {
    for (int i = 0; i < PAD_COUNT + HK_COUNT; ++i)
        SetWindowTextW(controls_btn[i], i == controls_waiting ? L"Press a key... (Esc = cancel)" : options_key_name(*bind_slot(i)).c_str());
}
static LRESULT CALLBACK controls_proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id >= 1000 && id < 1000 + PAD_COUNT + HK_COUNT) { controls_waiting = id - 1000; controls_refresh(); SetFocus(w); return 0; }
        if (id == 2000) {   // defaults
            for (int i = 0; i < PAD_COUNT; ++i) g_opt.pad[i] = PAD_DEFAULT[i];
            for (int i = 0; i < HK_COUNT; ++i) g_opt.hotkey[i] = HK_DEFAULT[i];
            controls_waiting = -1; controls_refresh(); return 0;
        }
        if (id == 2001) { DestroyWindow(w); return 0; }
        break;
    }
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
        if (controls_waiting >= 0) {
            int vk = (int)wp;
            if (vk == VK_ESCAPE) { controls_waiting = -1; controls_refresh(); return 0; }
            if (vk == VK_LSHIFT || vk == VK_RSHIFT) vk = VK_SHIFT;
            if (vk == VK_LCONTROL || vk == VK_RCONTROL) vk = VK_CONTROL;
            if (vk == VK_LMENU || vk == VK_RMENU) vk = VK_MENU;
            // a key can only do one thing: clear it from whatever else had it
            for (int i = 0; i < PAD_COUNT + HK_COUNT; ++i) if (*bind_slot(i) == vk) *bind_slot(i) = 0;
            *bind_slot(controls_waiting) = vk; controls_waiting = -1; controls_refresh(); return 0;
        }
        if (wp == VK_ESCAPE) { DestroyWindow(w); return 0; }
        break;
    case WM_GETDLGCODE: return DLGC_WANTALLKEYS;
    case WM_DESTROY: {
        HWND owner = GetWindow(w, GW_OWNER); if (owner) { EnableWindow(owner, TRUE); SetForegroundWindow(owner); }
        controls_wnd = nullptr; controls_waiting = -1; options_save(); refresh_menu(); return 0;
    }
    }
    return DefWindowProcW(w, m, wp, lp);
}
static HFONT ui_font() {
    static HFONT f = nullptr;
    if (!f) { NONCLIENTMETRICSW nm{sizeof nm}; SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0); f = CreateFontIndirectW(&nm.lfMessageFont); }
    return f;
}
static HWND make_popup(HWND owner, const wchar_t* cls, WNDPROC proc, const wchar_t* title, int cw, int ch) {
    static std::vector<std::wstring> registered;
    bool known = false; for (auto& r : registered) if (r == cls) known = true;
    if (!known) {
        WNDCLASSEXW wc{sizeof wc}; wc.lpfnWndProc = proc; wc.hInstance = GetModuleHandleW(nullptr); wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1); wc.lpszClassName = cls; RegisterClassExW(&wc); registered.push_back(cls);
    }
    RECT r{0, 0, cw, ch}; DWORD style = WS_CAPTION | WS_SYSMENU | WS_POPUP; AdjustWindowRect(&r, style, FALSE);
    RECT o; GetWindowRect(owner, &o);
    int x = o.left + ((o.right - o.left) - (r.right - r.left)) / 2, y = o.top + 60;
    HWND w = CreateWindowExW(WS_EX_DLGMODALFRAME, cls, title, style, x, y, r.right - r.left, r.bottom - r.top, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    return w;
}
static HWND add_ctl(HWND parent, const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, parent, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)ui_font(), TRUE); return c;
}
static void open_controls(HWND owner) {
    if (controls_wnd) { SetForegroundWindow(controls_wnd); return; }
    const int rows = PAD_COUNT + HK_COUNT, rowh = 28, top = 12;
    controls_wnd = make_popup(owner, L"DenpaControls", controls_proc, L"Controls", 400, top + (rows + 1) * rowh + 60);
    for (int i = 0; i < rows; ++i) {
        int y = top + i * rowh + (i >= PAD_COUNT ? rowh : 0);
        std::wstring label = i < PAD_COUNT ? std::wstring(L"3DS ") + PAD_NAMES[i] : HK_NAMES[i - PAD_COUNT];
        add_ctl(controls_wnd, L"STATIC", label.c_str(), SS_LEFT, 16, y + 5, 150, 20, -1);
        controls_btn[i] = add_ctl(controls_wnd, L"BUTTON", L"", BS_PUSHBUTTON, 170, y, 214, 24, 1000 + i);
    }
    add_ctl(controls_wnd, L"STATIC", L"Click a button, then press the key to use. Mouse: left = touch screen, right-drag = turn the camera.",
        SS_LEFT, 16, top + PAD_COUNT * rowh + 4, 370, 20, -1);
    int by = top + (rows + 1) * rowh + 16;
    add_ctl(controls_wnd, L"BUTTON", L"Defaults", BS_PUSHBUTTON, 16, by, 100, 28, 2000);
    add_ctl(controls_wnd, L"BUTTON", L"Close", BS_DEFPUSHBUTTON, 284, by, 100, 28, 2001);
    controls_refresh();
    EnableWindow(owner, FALSE); ShowWindow(controls_wnd, SW_SHOW);
}

// ---------------------------------------------------------------- audio dialog
static HWND audio_wnd, audio_bar[3], audio_val[3];
static int* audio_slot(int i) { return i == 0 ? &g_opt.vol_master : i == 1 ? &g_opt.vol_music : &g_opt.vol_sfx; }
static LRESULT CALLBACK audio_proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_HSCROLL:
        for (int i = 0; i < 3; ++i) if ((HWND)lp == audio_bar[i]) {
            *audio_slot(i) = (int)SendMessageW(audio_bar[i], TBM_GETPOS, 0, 0);
            wchar_t s[8]; swprintf(s, 8, L"%d%%", *audio_slot(i)); SetWindowTextW(audio_val[i], s);
        }
        return 0;
    case WM_COMMAND: if (LOWORD(wp) == 2001) { DestroyWindow(w); return 0; } break;
    case WM_KEYDOWN: if (wp == VK_ESCAPE) { DestroyWindow(w); return 0; } break;
    case WM_DESTROY: {
        HWND owner = GetWindow(w, GW_OWNER); if (owner) { EnableWindow(owner, TRUE); SetForegroundWindow(owner); }
        audio_wnd = nullptr; options_save(); return 0;
    }
    }
    return DefWindowProcW(w, m, wp, lp);
}
static void open_audio(HWND owner) {
    if (audio_wnd) { SetForegroundWindow(audio_wnd); return; }
    static bool cc = false; if (!cc) { cc = true; INITCOMMONCONTROLSEX ic{sizeof ic, ICC_BAR_CLASSES}; InitCommonControlsEx(&ic); }
    audio_wnd = make_popup(owner, L"DenpaAudio", audio_proc, L"Audio", 380, 170);
    static const wchar_t* names[3] = {L"Master", L"Music", L"Sound effects"};
    for (int i = 0; i < 3; ++i) {
        int y = 16 + i * 40;
        add_ctl(audio_wnd, L"STATIC", names[i], SS_LEFT, 16, y + 6, 100, 20, -1);
        audio_bar[i] = add_ctl(audio_wnd, TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS, 116, y, 200, 30, 3000 + i);
        SendMessageW(audio_bar[i], TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
        SendMessageW(audio_bar[i], TBM_SETPAGESIZE, 0, 10);
        SendMessageW(audio_bar[i], TBM_SETPOS, TRUE, *audio_slot(i));
        wchar_t s[8]; swprintf(s, 8, L"%d%%", *audio_slot(i));
        audio_val[i] = add_ctl(audio_wnd, L"STATIC", s, SS_LEFT, 324, y + 6, 48, 20, -1);
    }
    add_ctl(audio_wnd, L"BUTTON", L"Close", BS_DEFPUSHBUTTON, 264, 132, 100, 28, 2001);
    EnableWindow(owner, FALSE); ShowWindow(audio_wnd, SW_SHOW);
}

// ---------------------------------------------------------------- dispatch
bool options_on_command(HWND w, WPARAM wp) {
    int id = LOWORD(wp);
    if (id >= ID_RES1 && id <= ID_RES5) { g_opt.res_scale = id - ID_RES1 + 1; options_save(); refresh_menu(); if (g_opt_hooks.graphics_changed) g_opt_hooks.graphics_changed(); return true; }
    if (id >= ID_TF0 && id <= ID_TF2) { g_opt.tex_filter = id - ID_TF0; options_save(); refresh_menu(); if (g_opt_hooks.graphics_changed) g_opt_hooks.graphics_changed(); return true; }
    if (id == ID_FPS0 || id == ID_FPS1) { g_opt.fps60 = id - ID_FPS0; options_save(); refresh_menu(); if (g_opt_hooks.graphics_changed) g_opt_hooks.graphics_changed(); return true; }
    if (id == ID_SAVE) { do_save(); return true; }
    if (id == ID_LOAD) { do_load(); return true; }
    if (id >= ID_SLOT1 && id <= ID_SLOT5) { set_slot(id - ID_SLOT1 + 1); return true; }
    if (id == ID_CONTROLS) { open_controls(w); return true; }
    if (id == ID_AUDIO) { open_audio(w); return true; }
    if (id == ID_EXIT) { PostMessageW(w, WM_CLOSE, 0, 0); return true; }
    if (cheats_on_command(w, wp)) return true;
    if (denpa_import_on_command(w, wp)) return true;
    if (warp_on_command(wp)) return true;
    return false;
}
bool options_on_key(HWND, UINT, WPARAM wp) {
    int vk = (int)wp;
    if (!vk) return false;
    if (vk == g_opt.hotkey[HK_SAVE_STATE]) { do_save(); return true; }
    if (vk == g_opt.hotkey[HK_LOAD_STATE]) { do_load(); return true; }
    if (vk == g_opt.hotkey[HK_NEXT_SLOT]) { set_slot(g_opt.state_slot % 5 + 1); return true; }
    return false;
}
