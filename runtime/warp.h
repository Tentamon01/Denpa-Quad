#pragma once
// warp.cpp: "Warp" menu (game 1), for testing areas without unlocking them.
#include <string>
#include <windows.h>
struct CPU;
extern bool g_warp_active;                                   // a warp is waiting or running: call warp_on_dispatch before each dispatch
void warp_init(const std::string& product_code);
void warp_attach_menu(HMENU bar);
void warp_menu_opening(HMENU opened);
bool warp_on_command(WPARAM wp);
void warp_on_dispatch(CPU& c);
void warp_tick(unsigned vblank);
