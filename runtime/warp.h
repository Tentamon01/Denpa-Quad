#pragma once
// Developer-only "Warp" menu (game 1), for testing areas without unlocking them. It is NOT part of the releases:
// runtime/warp.cpp is kept out of the repository (see .gitignore) and build.ps1 only compiles it when the file exists,
// defining DENPA_DEV_WARP. Without it these are empty stubs and the menu does not exist.
#include <string>
#include <windows.h>
struct CPU;
#ifdef DENPA_DEV_WARP
extern bool g_warp_active;                                   // a warp is waiting or running: call warp_on_dispatch before each dispatch
void warp_init(const std::string& product_code);
void warp_attach_menu(HMENU bar);
void warp_menu_opening(HMENU opened);
bool warp_on_command(WPARAM wp);
void warp_on_dispatch(CPU& c);
void warp_tick(unsigned vblank);
#else
static const bool g_warp_active = false;
static inline void warp_init(const std::string&) {}
static inline void warp_attach_menu(HMENU) {}
static inline void warp_menu_opening(HMENU) {}
static inline bool warp_on_command(WPARAM) { return false; }
static inline void warp_on_dispatch(CPU&) {}
static inline void warp_tick(unsigned) {}
#endif
