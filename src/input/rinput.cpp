// Raw mouse input for CoD1 - port of cod2x's m_rinput (src/mss32/rinput.cpp).
//
// cod2x could rewrite Mouse_ProcessMovement wholesale because it reimplements the
// window layer. Here the engine's two mouse functions stay untouched: both do
//     delta = GetCursorPos() - centre ; SetCursorPos(centre)
// and both are the only callers of GetCursorPos in CoDMP.exe, so answering
// "centre + raw delta" from a hooked GetCursorPos hands them the device counts and
// nothing else changes - the re-centre, the menu cursor and m_filter all keep working.
// This is also what the original RInput.dll does, for the same reason.

#include "input/rinput.h"

#include "core/iat.h"
#include "core/logger.h"
#include "netcode/protocol_patch.h"   // CODMP_CVAR_GET_VA, CODMP_CVAR_COUNT_VA
#include "netcode/competitive.h"      // CODMP_CVAR_SET_VA
#include "features/settings_menu.h"   // CODMP_CVAR_FINDVAR_VA
#include "performance/feel_diag.h"

#include <cstdio>
#include <cstring>

namespace patches {

RInputConfig g_rinput_config = {};

namespace {

constexpr int CVAR_OFF_INTEGER = 0x20;   // cvar_t layout, same as settings_menu.cpp
// CVAR_ARCHIVE / CVAR_ROM come from protocol_patch.h

constexpr int EXEC_APPEND = 2;   // Cbuf_ExecuteText: runs next frame on the main thread

typedef void* (__cdecl* Cvar_Get_t)(const char*, const char*, int);
typedef void* (__cdecl* Cvar_FindVar_t)(const char*);
typedef void* (__cdecl* Cvar_Set_t)(const char*, const char*);
typedef void  (__cdecl* Cbuf_ExecuteText_t)(int, const char*);

const Cvar_Get_t         Cvar_Get         = (Cvar_Get_t)CODMP_CVAR_GET_VA;
const Cvar_FindVar_t     Cvar_FindVar     = (Cvar_FindVar_t)CODMP_CVAR_FINDVAR_VA;
const Cvar_Set_t         Cvar_Set         = (Cvar_Set_t)CODMP_CVAR_SET_VA;
const Cbuf_ExecuteText_t Cbuf_ExecuteText = (Cbuf_ExecuteText_t)CODMP_CBUF_EXECTEXT_VA;

const char* kClassName = "COD1X_RawInput";

typedef BOOL (WINAPI *GetCursorPos_t)(LPPOINT);
GetCursorPos_t g_real_GetCursorPos = nullptr;

// Indirected rather than dereferenced inline so the hook can be exercised off-target.
volatile int* g_center_x = (volatile int*)CODMP_MOUSE_CENTER_X_VA;
volatile int* g_center_y = (volatile int*)CODMP_MOUSE_CENTER_Y_VA;

// --- shared with the raw-input thread ---------------------------------------------
CRITICAL_SECTION g_lock;
bool             g_lock_ready = false;
long             g_dx = 0, g_dy = 0;      // unread device counts
long             g_ui_dx = 0, g_ui_dy = 0; // unread counts for the menu overlay
volatile LONG    g_ui_capture = 0;         // overlay open: route deltas to the UI
volatile LONG    g_engine_read_tick = 0;   // GetTickCount of the engine's last mouse read
long             g_msg_total = 0;         // WM_INPUT messages ever seen (rate readout)

volatile LONG    g_active  = 0;           // hook answers raw only while this is 1
volatile LONG    g_thread_up = 0;
volatile LONG    g_thread_failed = 0;

HWND   g_rin_hwnd = NULL;
HANDLE g_thread   = NULL;
DWORD  g_tid      = 0;

bool at_preferred_base() { return (uintptr_t)GetModuleHandleA(NULL) == 0x400000; }

bool engine_ready() {
    return at_preferred_base() && *(volatile int*)CODMP_CVAR_COUNT_VA > 0;
}

int cvar_int(const char* name, int fallback) {
    void* cv = Cvar_FindVar(name);
    return cv ? *(int*)((char*)cv + CVAR_OFF_INTEGER) : fallback;
}

// --- accumulator -------------------------------------------------------------------

// Counts pile up in the accumulator whether or not the engine is reading it. It only
// reads while the mouse is captured, so anything that stops that for a moment - the
// ESC menu, the scoreboard, a map load, a stall - leaves the movement made in the
// meantime sitting there, and the first read afterwards applies the whole lot at once
// as a single violent snap. Reported in game as "my mouse is not working well".
//
// Movement older than this is not aim any more, it is history, and is dropped.
constexpr DWORD MAX_ACCUM_AGE_MS = 100;
DWORD g_last_take = 0;

void take_delta(long* x, long* y) {
    const DWORD now = GetTickCount();
    const bool stale = (g_last_take != 0) && (now - g_last_take > MAX_ACCUM_AGE_MS);
    g_last_take = now;

    EnterCriticalSection(&g_lock);
    if (stale) { g_dx = 0; g_dy = 0; }
    *x = g_dx; *y = g_dy;
    g_dx = 0;  g_dy = 0;
    LeaveCriticalSection(&g_lock);
}

void peek_delta(long* x, long* y) {
    EnterCriticalSection(&g_lock);
    *x = g_dx; *y = g_dy;
    LeaveCriticalSection(&g_lock);
}

void drop_delta() {
    EnterCriticalSection(&g_lock);
    g_dx = 0; g_dy = 0;
    LeaveCriticalSection(&g_lock);
}

void on_wm_input(LPARAM lParam) {
    // RAWINPUT for a mouse is 40 bytes; ask for exactly that and ignore anything else.
    UINT size = sizeof(RAWINPUT);
    RAWINPUT raw;
    if (GetRawInputData((HRAWINPUT)lParam, RID_INPUT, &raw, &size,
                        sizeof(RAWINPUTHEADER)) == (UINT)-1) return;
    if (raw.header.dwType != RIM_TYPEMOUSE) return;
    // MOUSE_MOVE_ABSOLUTE comes from tablets/RDP/some KVMs and carries screen
    // coordinates, not counts - adding it as a delta would fling the view.
    if (raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) return;

    EnterCriticalSection(&g_lock);
    if (g_ui_capture) {
        g_ui_dx += raw.data.mouse.lLastX;   // menu open: the OVERLAY owns the mouse
        g_ui_dy += raw.data.mouse.lLastY;   // (and the engine sees zero movement)
    } else {
        g_dx += raw.data.mouse.lLastX;
        g_dy += raw.data.mouse.lLastY;
    }
    g_msg_total++;
    LeaveCriticalSection(&g_lock);
    if (raw.data.mouse.lLastX || raw.data.mouse.lLastY) feel_diag_mouse_msg();
}

LRESULT CALLBACK rin_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INPUT) {
        on_wm_input(lp);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

// Own thread + own hidden window: raw input keeps flowing while the main thread is busy
// rendering, and a vid_restart (which destroys the game window) cannot unregister us.
DWORD WINAPI rin_thread(LPVOID) {
    WNDCLASSEXA wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = rin_wnd_proc;
    wc.hInstance     = GetModuleHandleA(NULL);
    wc.lpszClassName = kClassName;

    if (!RegisterClassExA(&wc)) {
        InterlockedExchange(&g_thread_failed, 1);
        return 1;
    }

    // Deliberately a plain zero-size top-level window, NOT HWND_MESSAGE: with
    // dwFlags 0 the system only delivers raw input to a foreground target, and
    // message-only windows are outside that path. This is the shape RInput.dll and
    // cod2x both use, and it is known to work.
    g_rin_hwnd = CreateWindowExA(0, kClassName, kClassName, 0, 0, 0, 0, 0,
                                 NULL, NULL, wc.hInstance, NULL);
    if (!g_rin_hwnd) {
        UnregisterClassA(kClassName, wc.hInstance);
        InterlockedExchange(&g_thread_failed, 1);
        return 1;
    }

    RAWINPUTDEVICE rid;
    rid.usUsagePage = 0x01;   // generic desktop
    rid.usUsage     = 0x02;   // mouse
    rid.dwFlags     = 0;      // foreground only: no input while alt-tabbed
    rid.hwndTarget  = g_rin_hwnd;
    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        DestroyWindow(g_rin_hwnd);
        g_rin_hwnd = NULL;
        UnregisterClassA(kClassName, wc.hInstance);
        InterlockedExchange(&g_thread_failed, 1);
        return 1;
    }

    InterlockedExchange(&g_thread_up, 1);

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    rid.dwFlags    = RIDEV_REMOVE;
    rid.hwndTarget = NULL;    // RIDEV_REMOVE requires a null target
    RegisterRawInputDevices(&rid, 1, sizeof(rid));

    DestroyWindow(g_rin_hwnd);
    g_rin_hwnd = NULL;
    UnregisterClassA(kClassName, wc.hInstance);
    return 0;
}

bool rinput_enable() {
    if (g_thread) return true;
    InterlockedExchange(&g_thread_up, 0);
    InterlockedExchange(&g_thread_failed, 0);
    drop_delta();

    g_thread = CreateThread(NULL, 0, rin_thread, NULL, 0, &g_tid);
    if (!g_thread) {
        logger::logf("rinput: CreateThread failed (err=%lu)", GetLastError());
        return false;
    }

    // The window and the device registration both live on that thread; wait for it.
    for (int i = 0; i < 2000; ++i) {
        if (InterlockedCompareExchange(&g_thread_up, 0, 0) == 1) {
            InterlockedExchange(&g_active, 1);
            logger::logf("rinput: raw mouse input ON (dedicated thread, hidden window)");
            return true;
        }
        if (InterlockedCompareExchange(&g_thread_failed, 0, 0) == 1) break;
        Sleep(1);
    }

    logger::logf("rinput: could not register the raw input device (err=%lu) - "
                 "staying on the system cursor", GetLastError());
    WaitForSingleObject(g_thread, 2000);
    CloseHandle(g_thread);
    g_thread = NULL;
    return false;
}

void rinput_disable() {
    InterlockedExchange(&g_active, 0);
    if (!g_thread) return;
    PostThreadMessageA(g_tid, WM_QUIT, 0, 0);
    if (WaitForSingleObject(g_thread, 2000) != WAIT_OBJECT_0)
        logger::logf("rinput: input thread did not exit in time");
    CloseHandle(g_thread);
    g_thread = NULL;
    g_tid    = 0;
    drop_delta();
    EnterCriticalSection(&g_lock);
    const long msgs = g_msg_total;
    LeaveCriticalSection(&g_lock);
    logger::logf("rinput: raw mouse input OFF (back to the system cursor, %ld raw messages so far)", msgs);
}

// --- the hook ----------------------------------------------------------------------

BOOL WINAPI hk_GetCursorPos(LPPOINT p) {
    if (p) InterlockedExchange(&g_engine_read_tick, (LONG)GetTickCount());
    // Menu overlay open. The engine must see no movement (the view would turn behind
    // the panel), and the menu cursor needs the movement instead. With m_rinput 1 the
    // raw thread already routes the counts to the UI. With m_rinput 0 there is no raw
    // thread, and WM_MOUSEMOVE cannot drive the cursor (coalesced, overwritten by the
    // engine's re-centre): the menu cursor was frozen for every m_rinput 0 player
    // while the mouse turned the view. The engine reads the cursor once a frame and
    // re-centres it right after, so what it is about to read IS this frame's movement:
    // it goes to the menu, and the engine gets the centre.
    if (p && InterlockedCompareExchange(&g_ui_capture, 0, 0) == 1 && *g_center_x > 0 && *g_center_y > 0) {
        if (InterlockedCompareExchange(&g_active, 0, 0) != 1 && g_real_GetCursorPos) {
            POINT real;
            if (g_real_GetCursorPos(&real)) {
                EnterCriticalSection(&g_lock);
                g_ui_dx += real.x - *g_center_x;
                g_ui_dy += real.y - *g_center_y;
                LeaveCriticalSection(&g_lock);
            }
        }
        p->x = *g_center_x;
        p->y = *g_center_y;
        return TRUE;
    }
    if (InterlockedCompareExchange(&g_active, 0, 0) != 1 || !p) {
        const BOOL r = g_real_GetCursorPos ? g_real_GetCursorPos(p) : FALSE;
        // the engine re-centres the cursor after each read: off centre = it moved this frame
        if (r && p && *g_center_x > 0 && *g_center_y > 0)
            feel_diag_mouse_take(p->x != *g_center_x || p->y != *g_center_y);
        return r;
    }

    long dx = 0, dy = 0;
    take_delta(&dx, &dy);
    feel_diag_mouse_take(dx != 0 || dy != 0);
    // Add exactly what the caller is about to subtract, so the centre's own value is
    // irrelevant and the caller ends up with the raw counts.
    p->x = *g_center_x + dx;
    p->y = *g_center_y + dy;
    return TRUE;
}

// --- polling rate readout ----------------------------------------------------------
// Messages seen over the last second = the mouse's effective polling rate. Comp players
// use it to check a 1000 Hz mouse really reports at 1000 Hz.

constexpr int   HZ_SLOTS   = 10;      // 10 x 100 ms
long  g_hz_slot[HZ_SLOTS]  = {0};
int   g_hz_index           = 0;
long  g_hz_sum             = 0;
long  g_hz_last_total      = 0;
long  g_hz_shown           = -1;   // last value pushed to the cvars
long  g_hz_shown_max       = -1;

void publish_hz() {
    // Le taux est un nombre de messages divise par un TEMPS, donc il faut mesurer ce
    // temps. L'ancienne version sommait dix tranches en supposant qu'elles faisaient
    // une seconde, alors qu'elle les caden�ait avec GetTickCount dont la resolution
    // est d'environ 15 ms : la fenetre reelle durait jusqu'a 1,15 s et le taux affiche
    // etait systematiquement sous-estime.
    static LARGE_INTEGER freq = {};
    static LONGLONG last_qpc = 0;
    static long last_total = 0;

    if (freq.QuadPart == 0) {
        QueryPerformanceFrequency(&freq);
        if (freq.QuadPart == 0) return;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (last_qpc == 0) { last_qpc = now.QuadPart; return; }

    const double dt = (double)(now.QuadPart - last_qpc) / (double)freq.QuadPart;
    if (dt < 0.5) return;                       // fenetre d'une demi-seconde minimum

    EnterCriticalSection(&g_lock);
    const long total = g_msg_total;
    LeaveCriticalSection(&g_lock);

    const long fresh = total - last_total;
    last_total = total;
    last_qpc   = now.QuadPart;

    // Souris immobile : elle n'emet rien, donc le taux est INCONNU, pas nul. Publier 0
    // faisait croire au joueur que son reglage avait ete efface - "je mets
    // m_rinput_hz 1000 et au bout d'un moment c'est 0" - d'autant que le nom ressemble
    // a un reglage alors que ce n'est qu'une mesure. On garde le dernier chiffre reel.
    // Une souris n'emet QUE lorsqu'elle bouge : immobile ou en micro-mouvement elle
    // envoie une poignee de rapports, et publier ca donnait 16, puis 38, puis 962 -
    // le joueur y lit une valeur qui "change toute seule", alors que c'est la mesure
    // d'un geste qu'il ne fait pas. En dessous de ce seuil il n'y a pas de mouvement
    // a mesurer : on garde le dernier chiffre reel plutot que d'afficher du bruit.
    // 0.5 s de fenetre, donc 100 rapports = 200 Hz, tres en dessous de toute souris
    // qui bouge vraiment.
    if (fresh < 100) return;

    const long hz = (long)((double)fresh / dt + 0.5);

    char cmd[96];
    if (hz != g_hz_shown) {
        g_hz_shown = hz;
        snprintf(cmd, sizeof(cmd), "set m_rinput_hz %ld\n", hz);
        Cbuf_ExecuteText(EXEC_APPEND, cmd);
    }
    if (hz > g_hz_shown_max) {
        g_hz_shown_max = hz;
        snprintf(cmd, sizeof(cmd), "set m_rinput_hz_max %ld\n", hz);
        Cbuf_ExecuteText(EXEC_APPEND, cmd);
    }
}


void reset_hz() {
    g_hz_sum = 0;
    g_hz_last_total = 0;
    g_hz_index = 0;
    g_hz_shown = 0;
    g_hz_shown_max = 0;
    memset(g_hz_slot, 0, sizeof(g_hz_slot));
    Cbuf_ExecuteText(EXEC_APPEND, "set m_rinput_hz 0\nset m_rinput_hz_max 0\n");
}

}  // namespace

void rinput_start() {
#ifdef COD1RELOADED_NO_RINPUT
    // Bisect build: leave the engine's mouse path completely alone. Not even the IAT
    // hook is installed, so GetCursorPos goes straight from CoDMP.exe to user32 and an
    // external RInput, if present, is the only thing in the chain.
    logger::logf("rinput: compiled out (COD1RELOADED_NO_RINPUT) - no GetCursorPos hook");
    return;
#else
    if (!g_lock_ready) {
        InitializeCriticalSection(&g_lock);
        g_lock_ready = true;
    }
    if (!at_preferred_base()) {
        logger::logf("rinput: CoDMP.exe is not at 0x400000 - raw input disabled");
        return;
    }
    void* real = iat_hook("user32.dll", "GetCursorPos", (void*)hk_GetCursorPos);
    if (!real) {
        logger::logf("rinput: GetCursorPos IAT hook FAILED - raw input unavailable");
        return;
    }
    g_real_GetCursorPos = (GetCursorPos_t)real;
    logger::logf("rinput: GetCursorPos IAT hook installed (idle until m_rinput 1)");
#endif
}

void rinput_tick() {
#ifdef COD1RELOADED_NO_RINPUT
    return;   // no hook, no cvar, nothing to follow
#else
    if (!g_real_GetCursorPos || !engine_ready()) return;

    static bool registered = false;
    static int  applied    = 0;
    if (!registered) {
        Cvar_Get("m_rinput", g_rinput_config.enable_default ? "1" : "0", CVAR_ARCHIVE);
        // Plain readouts, not ROM: we publish them with `set` through the command
        // buffer, and the engine rejects `set` on a ROM cvar.
        Cvar_Get("m_rinput_hz", "0", 0);
        Cvar_Get("m_rinput_hz_max", "0", 0);
        registered = true;
        logger::logf("rinput: m_rinput registered (default %d)",
                     g_rinput_config.enable_default ? 1 : 0);
    }

    const int want = cvar_int("m_rinput", 0) > 0 ? 1 : 0;
    if (want != applied) {
        if (want) {
            // Refuse to stack on top of an external RInput.dll: both would consume the
            // same movement and the mouse would feel half-speed.
            if (FindWindowA("Rinput", NULL) != NULL) {
                logger::logf("rinput: another raw-input tool is already running "
                             "-> m_rinput forced back to 0");
                Cvar_Set("m_rinput", "0");
                applied = 0;
                return;
            }
            applied = rinput_enable() ? 1 : 0;
            if (!applied) Cvar_Set("m_rinput", "0");
        } else {
            rinput_disable();
            applied = 0;
        }
        reset_hz();
    }

    if (applied) publish_hz();
#endif
}

void rinput_ui_capture(bool on) {
#ifdef COD1RELOADED_NO_RINPUT
    // No GetCursorPos hook in this build, so nothing hands the menu the engine's mouse
    // reads, and WM_MOUSEMOVE is useless while the engine re-centres the cursor every
    // frame: the Ctrl+M cursor never moved (1.6.19 no-rinput report). The raw input
    // listener runs ONLY while the menu is open, for the menu alone (g_ui_capture routes
    // every count to it); the engine's own mouse path stays untouched. Skipped when an
    // external RInput owns raw input: a second registration in the process would take
    // the device away from it, and with it the cursor is not pinned (WM_MOUSEMOVE works).
    if (!g_lock_ready) {
        InitializeCriticalSection(&g_lock);
        g_lock_ready = true;
    }
    InterlockedExchange(&g_ui_capture, on ? 1 : 0);
    EnterCriticalSection(&g_lock);
    g_ui_dx = 0; g_ui_dy = 0;
    LeaveCriticalSection(&g_lock);
    if (on && !g_thread) {
        if (FindWindowA("Rinput", NULL) != NULL)
            logger::logf("rinput: menu cursor - external RInput present, using window messages");
        else if (rinput_enable())
            logger::logf("rinput: menu cursor - raw input while the menu is open (no-rinput build)");
    } else if (!on && g_thread) {
        rinput_disable();
    }
    return;
#endif
    InterlockedExchange(&g_ui_capture, on ? 1 : 0);
    if (g_lock_ready) {
        EnterCriticalSection(&g_lock);
        g_ui_dx = 0; g_ui_dy = 0;           // no stale motion on open/close
        LeaveCriticalSection(&g_lock);
    }
}

void rinput_ui_take_delta(long* dx, long* dy) {
    *dx = 0; *dy = 0;
    if (!g_lock_ready) return;
    EnterCriticalSection(&g_lock);
    *dx = g_ui_dx; *dy = g_ui_dy;
    g_ui_dx = 0; g_ui_dy = 0;
    LeaveCriticalSection(&g_lock);
}

void rinput_peek_delta(long* dx, long* dy) {
    *dx = 0; *dy = 0;
    if (InterlockedCompareExchange(&g_ui_capture, 0, 0) == 1) return;   // the menu has the mouse
    if (InterlockedCompareExchange(&g_active, 0, 0) == 1) {
        if (g_lock_ready) peek_delta(dx, dy);
        return;
    }
    // m_rinput 0: the engine reads GetCursorPos - centre and re-centres once a frame, so
    // the cursor's current offset IS the movement it has not read yet
    if (*g_center_x <= 0 || *g_center_y <= 0) return;
    // ... unless an EXTERNAL raw-input tool (RInput) re-hooked the game's GetCursorPos after
    // us: the engine then reads that tool's raw counts while the real cursor below moves with
    // Windows' pointer speed and acceleration - the render clock turned the view between
    // commands by a different amount than the command did ("feels like another sensitivity /
    // acceleration", 1.6.14 report). Nothing is predicted then: the view turns with the
    // commands only, exactly what the tool gives (its hook is never called from here: whether
    // a read consumes its counts is not ours to know).
    {
        static DWORD s_checked = 0;
        static bool  s_foreign = false;
        const DWORD now = GetTickCount();
        if (!s_checked || now - s_checked >= 2000) {
            s_checked = now ? now : 1;
            void* cur = iat_peek("user32.dll", "GetCursorPos");
            // the no-rinput build never installs our hook (g_real_GetCursorPos stays null): Windows'
            // own function in the slot is not a foreign hook either
            static void* s_user32 = nullptr;
            if (!s_user32) s_user32 = (void*)GetProcAddress(GetModuleHandleA("user32.dll"), "GetCursorPos");
            const bool foreign = cur && cur != (void*)hk_GetCursorPos && cur != (void*)g_real_GetCursorPos &&
                                 cur != s_user32;
            if (foreign != s_foreign)
                logger::logf(foreign ? "rinput: GetCursorPos re-hooked by another tool (external RInput?) - the render clock no longer turns the view between commands"
                                     : "rinput: GetCursorPos back to ours - render clock view turning between commands restored");
            s_foreign = foreign;
        }
        if (s_foreign) return;
    }
    POINT real;
    const BOOL ok = g_real_GetCursorPos ? g_real_GetCursorPos(&real) : GetCursorPos(&real);
    if (!ok) return;
    *dx = real.x - *g_center_x;
    *dy = real.y - *g_center_y;
}

bool rinput_ui_cursor_pinned() {
    if (InterlockedCompareExchange(&g_active, 0, 0) == 1) return true;
    const DWORD last = (DWORD)InterlockedCompareExchange(&g_engine_read_tick, 0, 0);
    return last != 0 && GetTickCount() - last < 200;
}

void rinput_shutdown() {
#ifndef COD1RELOADED_NO_RINPUT
    rinput_disable();
#endif
}

}  // namespace patches
