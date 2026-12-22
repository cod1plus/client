// ui_menu_limit.cpp - see ui_menu_limit.h
#include "ui/ui_menu_limit.h"
#include "core/iat.h"
#include "core/logger.h"

#include <windows.h>
#include <cctype>
#include <cstring>

namespace patches {

namespace {

// ui_mp_x86.dll of CoD1 1.5 (image base 0x40000000), RE 2026-12-03
constexpr uintptr_t RVA_MENUS     = 0x203720;   // menuDef_t menus[64]
constexpr size_t    MENU_STRIDE   = 0x70c;
constexpr int       OLD_MAX       = 64;
constexpr int       NEW_MAX       = 256;
constexpr uintptr_t RVA_NEW_CMP   = 0x19754;    // Menu_New: 83 F8 40 (cmp eax,0x40) 7D 25 (jge full)
constexpr uintptr_t RVA_NEW_OK    = 0x19759;    //   the instruction after the jge
constexpr uintptr_t RVA_NEW_FULL  = 0x1977e;    //   the jge's target (menu dropped)
constexpr uintptr_t RVA_POOL_USED = 0x1bf3e0;   // bytes used in the 1 MB pool ("Memory Pool is %.1f%% full")
constexpr int       POOL_SIZE     = 0x100000;
const uint8_t kCmp[5] = { 0x83, 0xF8, 0x40, 0x7D, 0x25 };

// the imm32 that hold menus + offset (base relocations of the DLL)
struct Ref { uint32_t rva, off; };
const Ref kRefs[] = {
    { 0x10d95, 0x20 },   // Menus_FindByName: mov edi, menus.window.name
    { 0x10dcb, 0x00 },   //   add eax, menus
    { 0x10e8e, 0x00 },   // Menus_CloseAll: mov esi, menus
    { 0x1403d, 0x48 },   // mov ecx, menus.window.flags
    { 0x19750, 0x00 },   // Menu_New: add ebx, menus
    { 0x197b6, 0x00 },   // mov edi, menus
    { 0x19a08, 0x04 },   // mov edx, menus + 4
    { 0x19b2e, 0x00 },   // mov ebx, menus
};

typedef HMODULE (WINAPI* LoadLibraryA_t)(LPCSTR);
LoadLibraryA_t g_orig_load = nullptr;
uint8_t*  g_table = nullptr;     // menuDef_t[256], reused across UI reloads (vid_restart)
uint8_t*  g_cave = nullptr;      // the new Menu_New test
uintptr_t g_patched_base = 0;

bool ends_with_ci(const char* s, const char* tail) {
    const size_t a = strlen(s), b = strlen(tail);
    if (a < b) return false;
    for (size_t i = 0; i < b; ++i)
        if (tolower((unsigned char)s[a - b + i]) != tolower((unsigned char)tail[i])) return false;
    return true;
}

// The page stays writable: ui_menu_limit (game thread, in LoadLibrary) and menu_hooks (watcher thread) patch ui_mp_x86.dll at
// the same moment, and the one that put the old protection back made the other's write crash the start of the game.
bool write(void* at, const void* bytes, size_t n) {
    DWORD old = 0;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, n);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}

void put_rel32(uint8_t* p, uintptr_t from_next, uintptr_t to) {
    const int32_t rel = (int32_t)(to - from_next);
    memcpy(p, &rel, 4);
}

void patch(uintptr_t base) {
    // check every byte first: a different UI build is left as it is
    for (const Ref& r : kRefs) {
        if (*(const uint32_t*)(base + r.rva) != (uint32_t)(base + RVA_MENUS + r.off)) {
            logger::logf("ui_menu_limit: ui_mp_x86.dll +0x%x is not the menu table (+0x%x) - not patched, %d menus",
                         (unsigned)r.rva, (unsigned)r.off, OLD_MAX);
            return;
        }
    }
    if (memcmp((const void*)(base + RVA_NEW_CMP), kCmp, sizeof(kCmp)) != 0) {
        logger::logf("ui_menu_limit: Menu_New's test is not the 1.5 one - not patched, %d menus", OLD_MAX);
        return;
    }
    if (!g_table)
        g_table = (uint8_t*)VirtualAlloc(nullptr, NEW_MAX * MENU_STRIDE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_cave)
        g_cave = (uint8_t*)VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!g_table || !g_cave) { logger::logf("ui_menu_limit: VirtualAlloc failed - not patched"); return; }
    memset(g_table, 0, NEW_MAX * MENU_STRIDE);   // the static table starts zeroed too

    // cave: cmp eax, 256 ; jge <full> ; jmp <ok>
    uint8_t c[16];
    c[0] = 0x3D; const uint32_t lim = NEW_MAX; memcpy(c + 1, &lim, 4);
    c[5] = 0x0F; c[6] = 0x8D; put_rel32(c + 7, (uintptr_t)g_cave + 11, base + RVA_NEW_FULL);
    c[11] = 0xE9;             put_rel32(c + 12, (uintptr_t)g_cave + 16, base + RVA_NEW_OK);
    memcpy(g_cave, c, sizeof(c));
    FlushInstructionCache(GetCurrentProcess(), g_cave, sizeof(c));

    for (const Ref& r : kRefs) {
        const uint32_t v = (uint32_t)((uintptr_t)g_table + r.off);
        if (!write((void*)(base + r.rva), &v, 4)) { logger::logf("ui_menu_limit: VirtualProtect failed"); return; }
    }
    uint8_t j[5] = { 0xE9 };
    put_rel32(j + 1, base + RVA_NEW_CMP + 5, (uintptr_t)g_cave);
    if (!write((void*)(base + RVA_NEW_CMP), j, 5)) { logger::logf("ui_menu_limit: VirtualProtect failed"); return; }
    g_patched_base = base;
    logger::logf("ui_menu_limit: ui_mp_x86.dll at 0x%08x - menu table moved to 0x%p, %d menus instead of %d",
                 (unsigned)base, (void*)g_table, NEW_MAX, OLD_MAX);
}

HMODULE WINAPI hook_LoadLibraryA(LPCSTR name) {
    HMODULE h = g_orig_load(name);
    if (h && name && ends_with_ci(name, "ui_mp_x86.dll")) {
        g_patched_base = 0;
        if (GetEnvironmentVariableA("COD1RELOADED_UI_MENUS_64", nullptr, 0) == 0)
            patch((uintptr_t)h);
        else
            logger::logf("ui_menu_limit: COD1RELOADED_UI_MENUS_64 set - the UI keeps 64 menus");
    }
    return h;
}

}  // namespace

void ui_menu_limit_install() {
    void* orig = iat_hook("kernel32.dll", "LoadLibraryA", (void*)hook_LoadLibraryA);
    if (!orig) { logger::logf("ui_menu_limit: CoDMP.exe's LoadLibraryA import not found - 64 menus"); return; }
    g_orig_load = (LoadLibraryA_t)orig;
}

uintptr_t ui_menus_table(uintptr_t ui_base) {
    return (g_table && g_patched_base == ui_base) ? (uintptr_t)g_table : ui_base + RVA_MENUS;
}

int ui_menus_capacity() { return g_patched_base ? NEW_MAX : OLD_MAX; }

float ui_pool_used_percent(uintptr_t ui_base) {
    if (!ui_base) return -1.0f;
    const int used = *(const int*)(ui_base + RVA_POOL_USED);
    if (used < 0 || used > POOL_SIZE) return -1.0f;
    return 100.0f * (float)used / (float)POOL_SIZE;
}

}  // namespace patches
