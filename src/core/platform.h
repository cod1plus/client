#ifndef COD1RELOADED_PLATFORM_H
#define COD1RELOADED_PLATFORM_H

// Which machine the DLL runs on: real Windows, or Wine (a Mac through Siliconium /
// CrossOver, or Linux). Under Wine the "mac profile" is applied: everything that only
// tunes Windows itself (priorities, MMCSS, power throttling, FSO, working set, timer
// resolution tricks), that fights the host's own window/display/gamma handling
// (Siliconium's winemac patches, WineMetalGL's GPU gamma LUT), or that waits for the GPU
// (glFinish on Metal = no CPU/GPU overlap) is turned off. Gameplay, netcode and the
// competitive rules are NOT touched: protocol 10, version gate, ruleset, lean / swing /
// hitbox, script_block, snaps / maxpackets caps stay exactly as on Windows.
//
// Decided once, in DllMain, before load_config:
//   COD1X_PLATFORM=windows|mac in the environment  > platform_profile = windows|mac in
//   cod1reloaded.ini > CMake COD1RELOADED_FORCE_MAC_PROFILE > auto (Wine detected).

namespace patches {

struct PlatformInfo {
    bool wine;                 // ntdll exports wine_get_version, or HKCU\Software\Wine exists
    bool mac;                  // the mac profile is active (what the rest of the DLL tests)
    bool siliconium;           // Siliconium's launcher environment (WineMetalGL / GLDirect variables)
    char wine_version[48];     // "8.0.1" ... or "" (hidden / unknown)
    char host[96];             // "Darwin 24.1.0" ... or ""
    char reason[96];           // why the profile is what it is (logged)
};

extern PlatformInfo g_platform;

struct MacProfileConfig {
    int  wait_margin_us;       // the limiter's spin tail before the deadline (adaptive from here)
    bool updater;              // the DLL's own updater (Siliconium already updates the DLL)
};
extern MacProfileConfig g_mac_config;

// DllMain, after logger::init and before load_config: detection only (no side effect)
void platform_detect();
// load_config: the ini's word (platform_profile = auto|windows|mac, mac_* keys)
void platform_read_ini(const char* ini_path);
// DllMain, right after load_config: the mac profile overrides the configs it concerns
void platform_apply_profile();

inline bool platform_mac() { return g_platform.mac; }

// the first frame (inside SwapBuffers, a GL context is current): GL_VENDOR / RENDERER /
// VERSION in the log - tells WineMetalGL from GLDirect from Apple's OpenGL
void platform_log_gl_once();
// watcher thread, ~1/s once in game: a com_maxfps below 250 on a Mac is almost always
// Siliconium's "Frame-rate cap" (written to config_mp.cfg at every launch) - one log line
void platform_tick();

}  // namespace patches

#endif
