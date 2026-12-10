// Wine / Mac detection and the "mac profile" (see platform.h).
//
// What Siliconium does with CoD1 + COD1Plus (read in its kit/launch.sh, 1.5.3, 2026-12-10):
//  - the game runs from an APFS clone of the Steam folder; Siliconium copies ITS cached
//    mss32.dll (releases/latest of cod1plus/client) over ours at every launch when they differ;
//  - opengl32.dll = its forwarder to WineMetalGL (OpenGL -> Metal, macOS 15+), or GLDirect 5
//    (OpenGL -> D3D9 -> mtld3d / DXVK) as a fallback; the forwarder JMP-patches
//    gdi32!SetDeviceGammaRamp/GetDeviceGammaRamp and applies the ramp as a GPU LUT;
//  - no present cap for COD1Plus (WINEMETALGL_MAX_FRAME_RATE=0): com_maxfps, written into
//    config_mp.cfg at every launch from its "Frame-rate cap" setting, is the only limit;
//  - winemac patches: mouse look (WINE_MAC_MOUSELOOK=2), hide on Cmd-Tab, display mode.
// So under Wine our own gamma / window / display / priority machinery only gets in the way.

#include "core/platform.h"

#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>

#include "core/logger.h"
#include "features/settings_menu.h"     // CODMP_CVAR_FINDVAR_VA
#include "features/updater.h"
#include "features/news.h"
#include "features/discord_rpc.h"
#include "performance/cpu_affinity.h"
#include "performance/process_priority.h"
#include "performance/working_set.h"
#include "performance/fso_disable.h"
#include "performance/gpu_sync.h"
#include "performance/frame_limiter.h"
#include "video/gamma_fix.h"
#include "video/window_patch.h"
#include "input/rinput.h"

namespace patches {

namespace {

enum class Want { Auto, Windows, Mac };
Want g_ini_want = Want::Auto;
void decide();

Want parse_want(const char* s) {
    if (!s || !*s) return Want::Auto;
    if (!_stricmp(s, "mac") || !_stricmp(s, "wine") || !_stricmp(s, "on")) return Want::Mac;
    if (!_stricmp(s, "windows") || !_stricmp(s, "off")) return Want::Windows;
    return Want::Auto;
}

bool env_set(const char* name) {
    char buf[8];
    const DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    return n > 0;
}

}  // namespace

void platform_detect() {
    PlatformInfo& p = g_platform;
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    typedef const char* (__cdecl* wine_get_version_t)(void);
    typedef void (__cdecl* wine_get_host_version_t)(const char** sysname, const char** release);
    wine_get_version_t gv = ntdll ? (wine_get_version_t)(void*)GetProcAddress(ntdll, "wine_get_version") : nullptr;
    wine_get_host_version_t gh = ntdll ? (wine_get_host_version_t)(void*)GetProcAddress(ntdll, "wine_get_host_version") : nullptr;
    if (gv) {
        p.wine = true;
        const char* v = gv();
        snprintf(p.wine_version, sizeof(p.wine_version), "%s", v ? v : "?");
    }
    if (gh) {
        const char* sys = nullptr; const char* rel = nullptr;
        gh(&sys, &rel);
        snprintf(p.host, sizeof(p.host), "%s %s", sys ? sys : "?", rel ? rel : "");
    }
    // wine_get_* can be hidden (Siliconium's WINE_HIDE_WINE_EXPORTS=1, used for boiii only):
    // Wine's own registry key is always there
    if (!p.wine) {
        HKEY k;
        if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Wine", 0, KEY_READ, &k) == ERROR_SUCCESS) {
            RegCloseKey(k);
            p.wine = true;
        }
    }
    // Wine passes the host environment through: Siliconium's launcher variables
    p.siliconium = env_set("SIL_WMGL_GAMMA_FILE") || env_set("WINEMETALGL_MAX_FRAME_RATE") ||
                   env_set("SIL_COD1_CINEMATIC_FIX") || env_set("CX_ROOT");
    if (!p.host[0] && p.wine && env_set("CX_ROOT")) snprintf(p.host, sizeof(p.host), "Darwin (CrossOver)");
}

void platform_read_ini(const char* ini_path) {
    if (!ini_path || !*ini_path) return;
    char buf[32];
    GetPrivateProfileStringA("cod1reloaded", "platform_profile", "auto", buf, sizeof(buf), ini_path);
    g_ini_want = parse_want(buf);
    const int m = GetPrivateProfileIntA("cod1reloaded", "mac_wait_margin_us", g_mac_config.wait_margin_us, ini_path);
    if (m >= 100 && m <= 4000) g_mac_config.wait_margin_us = m;
    GetPrivateProfileStringA("cod1reloaded", "mac_updater", g_mac_config.updater ? "on" : "off", buf, sizeof(buf), ini_path);
    g_mac_config.updater = !_stricmp(buf, "on") || !_stricmp(buf, "true") || !_stricmp(buf, "1");
    decide();     // before ini_lock_apply, which leaves the file alone on a Mac
}

namespace {
bool g_decided = false;

void decide() {
    if (g_decided) return;
    g_decided = true;
    PlatformInfo& p = g_platform;
    char env[16] = "";
    GetEnvironmentVariableA("COD1X_PLATFORM", env, sizeof(env));
    const Want ew = parse_want(env);
    if (ew != Want::Auto) {
        p.mac = ew == Want::Mac;
        snprintf(p.reason, sizeof(p.reason), "COD1X_PLATFORM=%s", env);
    } else if (g_ini_want != Want::Auto) {
        p.mac = g_ini_want == Want::Mac;
        snprintf(p.reason, sizeof(p.reason), "platform_profile = %s in cod1reloaded.ini", p.mac ? "mac" : "windows");
    } else {
#ifdef COD1RELOADED_FORCE_MAC_PROFILE
        p.mac = true;
        snprintf(p.reason, sizeof(p.reason), "COD1RELOADED_FORCE_MAC_PROFILE build");
#else
        p.mac = p.wine;
        snprintf(p.reason, sizeof(p.reason), p.wine ? "Wine detected" : "Windows");
#endif
    }
}
}  // namespace

void platform_apply_profile() {
    decide();
    PlatformInfo& p = g_platform;
    logger::logf("platform: %s%s%s%s%s%s -> %s profile (%s)",
                 p.wine ? "Wine " : "Windows",
                 p.wine ? (p.wine_version[0] ? p.wine_version : "(version hidden)") : "",
                 p.host[0] ? " on " : "", p.host,
                 p.siliconium ? ", Siliconium launcher" : "", "",
                 p.mac ? "MAC" : "windows", p.reason);
    if (!p.mac) return;

    // --- display, window, gamma: the host's (winemac / Siliconium / WineMetalGL) ---
    g_gamma_fix_config.enable = false;                 // WineMetalGL/GLDirect apply the ramp on the GPU
    g_window_config.borderless_enable = false;         // no restyle, no resize, no SetForegroundWindow
    g_window_config.minimize_on_focus_loss = false;    // Siliconium hides the game on Cmd-Tab itself
    // --- Windows-only tuning: nothing to gain under Wine, something to lose ---
    g_cpu_affinity_config.cores_count = 0;
    g_process_priority_config.process_priority = ProcessPriorityLevel::Default;
    g_process_priority_config.main_thread_priority = ThreadPriorityLevel::Default;
    g_process_priority_config.disable_power_throttling = false;
    g_process_priority_config.mmcss_games = false;
    g_working_set_config.enable = false;
    g_fso_disable_config.enable = false;
    // --- the GPU: measured, never waited for (glFinish on Metal = no CPU/GPU overlap) ---
    g_gpu_sync_config.mode = GPU_SYNC_MEASURE;
    // --- the frame cadence: the limiter stays (a real 250), with the Wine wait ---
    g_frame_limiter_config.enable = true;
    g_frame_limiter_config.late_input = true;
    // --- network side features with no use here ---
    g_discord_rpc_config.enable = false;               // no Discord pipe inside Wine
    g_news_config.enable = false;
    if (!g_mac_config.updater) g_updater_config.enable = false;   // Siliconium updates the DLL
    // --- raw input: m_rinput stays 0 (the GetCursorPos hook is a pass-through; see rinput.cpp) ---
    g_rinput_config.enable_default = false;

    logger::logf("platform: mac profile - off: gamma_fix, borderless/minimize, priorities/MMCSS/power/working set/FSO/"
                 "affinity, glFinish (SwapBuffers measured only), Discord, news, render clock, m_rinput%s; "
                 "limiter wait = Wine sleep + %d us spin (adaptive); gameplay/netcode/rules unchanged",
                 g_updater_config.enable ? "" : ", updater (Siliconium updates the DLL)",
                 g_mac_config.wait_margin_us);
}

void platform_log_gl_once() {
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    HMODULE gl = GetModuleHandleA("opengl32.dll");
    if (!gl) return;
    typedef const unsigned char* (APIENTRY* glGetString_t)(unsigned);
    glGetString_t gs = (glGetString_t)(void*)GetProcAddress(gl, "glGetString");
    if (!gs) return;
    const char* v = (const char*)gs(0x1F00);   // GL_VENDOR
    const char* r = (const char*)gs(0x1F01);   // GL_RENDERER
    const char* s = (const char*)gs(0x1F02);   // GL_VERSION
    char path[MAX_PATH] = "";
    GetModuleFileNameA(gl, path, sizeof(path));
    logger::logf("platform: GL \"%s\" / \"%s\" / \"%s\" (opengl32 = %s%s)", v ? v : "?", r ? r : "?", s ? s : "?",
                 path, GetModuleHandleA("winemetalgl.dll") ? ", WineMetalGL loaded" : "");
}

void platform_tick() {
    if (!g_platform.mac) return;
    static DWORD s_last = 0;
    static int s_warned = -1;
    const DWORD now = GetTickCount();
    if (s_last && now - s_last < 1000) return;
    s_last = now;
    typedef void* (__cdecl* Cvar_FindVar_t)(const char*);
    void* cv = ((Cvar_FindVar_t)CODMP_CVAR_FINDVAR_VA)("com_maxfps");
    if (!cv) return;
    const int fps = *(int*)((char*)cv + 0x20);
    if (fps == s_warned) return;
    s_warned = fps;
    if (fps > 0 && fps < 250)
        logger::logf("platform: com_maxfps %d - on a Mac this is Siliconium's \"Frame-rate cap\" (rewritten at every "
                     "launch): choose \"250 (max COD1Plus)\" or \"No cap\" in its per-game settings for 250", fps);
    else
        logger::logf("platform: com_maxfps %d", fps);
}

}  // namespace patches
