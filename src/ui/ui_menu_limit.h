#ifndef COD1RELOADED_UI_MENU_LIMIT_H
#define COD1RELOADED_UI_MENU_LIMIT_H

#include <cstdint>

// ui_menu_limit - the UI's 64-menu ceiling raised to 256.
//
// ui_mp_x86.dll keeps its menus in a static menuDef_t[64] (.data RVA 0x203720, stride 0x70c)
// and Menu_New (RVA 0x19740) drops every menu past the 64th in silence ("cmp eax,0x40 / jge").
// The 1.6X client already loads 46 at start, the PAM's quick message file (with the streamer
// overlay's menus) 7 more, and the server's script menus (precacheMenu) come last: the PAM lost
// its last ones - the quick message submenus (2026-12: "1" in the V menu closed it, nothing
// opened), before that its "ingame" menu (no team could be chosen).
//
// The fix moves the table: when the engine loads ui_mp_x86.dll (LoadLibraryA, imported by
// CoDMP.exe), BEFORE it calls the UI's init, the 8 places that hold the table's address
// (relocated imm32, offsets +0 / +4 / +0x20 / +0x48) are pointed at a menuDef_t[256] of ours
// and Menu_New's test jumps to a 256 one. Every byte is checked first: another UI DLL build
// is left alone (logged). The menus draw from the UI's own 1 MB memory pool, logged with the
// menu count (ui menus: N/256 ... pool X%).

namespace patches {

void ui_menu_limit_install();                  // DllMain: hook the EXE's LoadLibraryA import
uintptr_t ui_menus_table(uintptr_t ui_base);   // the menu table the UI uses (ours once patched)
int ui_menus_capacity();                       // 256 once patched, else 64
float ui_pool_used_percent(uintptr_t ui_base); // the UI memory pool (1 MB), -1 if unknown

}  // namespace patches

#endif
