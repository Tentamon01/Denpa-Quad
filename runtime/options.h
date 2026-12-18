// Per-game options (controls, audio, hotkeys, cheats) and the game window's menu. Hand-written; no game data.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <string>

enum PadButton { PAD_A, PAD_B, PAD_SELECT, PAD_START, PAD_RIGHT, PAD_LEFT, PAD_UP, PAD_DOWN, PAD_R, PAD_L, PAD_X, PAD_Y, PAD_COUNT };
enum Hotkey { HK_FAST_FORWARD, HK_SAVE_STATE, HK_LOAD_STATE, HK_NEXT_SLOT, HK_COUNT };

struct Options {
    int pad[PAD_COUNT];          // virtual-key code for each 3DS button (bit order of the HID pad word)
    int hotkey[HK_COUNT];        // virtual-key codes
    int vol_master = 100, vol_music = 100, vol_sfx = 100;   // percent
    int state_slot = 1;          // 1..5
    float fast_forward_speed = 0; // 0 = as fast as possible, else a multiple of normal speed
    int res_scale = 1;           // internal resolution multiplier 1..5
    int tex_filter = 0;          // 0 original, 1 bilinear, 2 trilinear + anisotropic
    int fps60 = 0;               // 1 = patch the game to draw 60 new frames per second
};
extern Options g_opt;

// What the runtime gives the menu: save/load hooks (set by main.cpp).
struct OptionsHooks {
    bool (*save_state)(int slot) = nullptr;
    bool (*load_state)(int slot) = nullptr;
    void (*status)(const std::wstring& text) = nullptr;    // short message in the window title
    void (*graphics_changed)() = nullptr;                  // resolution / filtering / frame rate option changed
};
extern OptionsHooks g_opt_hooks;

void options_load(const std::string& game);              // reads config/<game>.ini (defaults if missing)
void options_save();
void options_attach_menu(HWND w);                         // adds the menu bar; resizes nothing
bool options_on_command(HWND w, WPARAM wp);               // WM_COMMAND from the menu; true if handled
bool options_on_key(HWND w, UINT msg, WPARAM wp);         // WM_KEYDOWN/WM_SYSKEYDOWN: hotkeys (save/load/slot); true if handled
std::wstring options_key_name(int vk);

// cheats.cpp
void cheats_load(const std::string& game);               // cheats/<game>.txt
void cheats_attach_menu(HMENU bar);
bool cheats_on_command(HWND w, WPARAM wp);
void cheats_frame(uint32_t pad);                          // once per frame

// denpa_import.cpp
void denpa_import_init(const std::string& game, const std::string& product_code);
void denpa_import_on_save_read(const std::string& path, uint64_t offset, uint32_t dest);
void denpa_import_attach_menu(HMENU bar);
void denpa_import_menu_opening();
bool denpa_import_on_command(HWND w, WPARAM wp);
void denpa_import_tick(unsigned vblank);
