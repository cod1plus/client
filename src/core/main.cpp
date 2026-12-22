// gamex86.dll / cgame_mp_x86.dll load lazily, so patch via watcher thread, not DllMain.
// mss32 proxy not implemented yet; inject manually.

#include <windows.h>
#include <cstring>

#include "core/patches.h"
#include "core/single_instance.h"
#include "features/pam_install.h"
#include "features/news.h"
#include "netcode/cheat_scan.h"
#include "netcode/ruleset.h"
#include "gameplay/viewheight_fix.h"
#include "gameplay/lean_fix.h"
#include "gameplay/inspect.h"
#include "gameplay/use_pickup.h"
#include "core/logger.h"
#include "netcode/version_patch.h"
#include "netcode/protocol_patch.h"
#include "netcode/competitive.h"
#include "netcode/version_gate.h"
#include "video/window_patch.h"
#include "video/fullscreen_patch.h"
#include "video/display_probe.h"
#include "video/mode_guard.h"
#include "input/rinput.h"
#include "input/sensitivity_mg.h"
#include "input/script_block.h"
#include "core/hunk_min.h"
#include "gameplay/bone_probe.h"
#include "features/hitbox_view.h"
#include "performance/fps_cap.h"
#include "performance/frame_limiter.h"
#include "performance/render_clock.h"
#include "performance/smodel_fast.h"
#include "performance/trace_cull.h"
#include "performance/smodel_light.h"
#include "performance/smodel_lod.h"
#include "performance/zone_vis.h"
#include "performance/occlusion.h"
#include "performance/smodel_path.h"
#include "performance/gpu_sync.h"
#include "core/session_report.h"
#include "core/ini_lock.h"
#include "netcode/net_diag.h"
#include "ui/demo_seek.h"
#include "ui/demo_mod.h"
#include "features/updater.h"
#include "features/demo_upload.h"
#include "core/toast.h"
#include "performance/cpu_affinity.h"
#include "performance/process_priority.h"
#include "performance/working_set.h"
#include "performance/fso_disable.h"
#include "video/widescreen_fix.h"
#include "features/avatar_overlay.h"
#include "ui/gl_overlay.h"
#include "ui/menu_hooks.h"
#include "ui/ui_menu_limit.h"
#include "performance/feel_diag.h"
#include "features/engine_2d.h"
#include "features/discord_rpc.h"
#include "features/settings_menu.h"
#include "video/gamma_fix.h"
#include "netcode/antilag.h"

namespace {

bool    g_gamex86_patched = false;
HMODULE g_cgame_applied   = nullptr;  // cgame base we last successfully patched

void try_patch_gamex86() {
    if (g_gamex86_patched) return;
    HMODULE game = GetModuleHandleA("gamex86.dll");
    if (!game) return;
    logger::logf("gamex86.dll detected (base=0x%08x), applying patches...",
                 (unsigned)(uintptr_t)game);
    if (patches::apply_viewheight_fix(game)) {
        g_gamex86_patched = true;
        logger::logf("  [OK] viewheight_lerp_speed patched -> %.2f",
                     patches::g_viewheight_config.viewheight_lerp_speed);
    } else {
        logger::logf("  [FAIL] gamex86 patch aborted");
    }
}

bool apply_cgame_patches(HMODULE cgame, bool fresh) {
    if (fresh) {
        logger::logf("cgame_mp_x86.dll detected (base=0x%08x)", (unsigned)(uintptr_t)cgame);
        if (patches::g_lean_fix_config.enable)
            logger::logf("  applying lean fix (diag_fix=%d ctrl_smooth=%d in_stand=%d)...",
                         patches::g_lean_fix_config.move_diag_fix,
                         patches::g_lean_fix_config.ctrl_smooth_enable,
                         patches::g_lean_fix_config.apply_in_stand);
    } else {
        logger::logf("cgame_mp_x86.dll reloaded (map change) -> re-applying patches");
    }

    // CG_Draw2D hook = discord in-match heartbeat (engine_2d_last_hud_tick)
    if (patches::g_discord_rpc_config.enable &&
        patches::g_discord_rpc_config.client_id[0] != '\0') {
        patches::engine_2d_install_hook(cgame);
    }
    // server-tested hit boxes overlay (cod1x_drawhitbox): needs the 'hb' server command
    // intercepted on EVERY cgame load, whatever else is enabled
    patches::hitbox_view_install(cgame);
    // render clock: the view of frames drawn between two commands (inert while cod1x_render_clock 0)
    patches::render_clock_install_cgame(cgame);
#ifdef COD1RELOADED_WEAPON_INSPECT
    // weapon inspect (cod1x_inspect): the view weapon's call site, on every cgame load
    patches::inspect_install(cgame);
#endif
    // weapons on the ground: no walk-over pickup predicted (cod1x_use_pickup), on every cgame load
    patches::use_pickup_install(cgame);
    // prediction corrections counted for the bilan's 'jeu' line and cod1x_mark, on every cgame load
    patches::feel_diag_install_cgame(cgame);

    const bool ok = patches::apply_to_cgame(cgame);
    logger::logf("  [%s] cgame patches applied (lean=%d)", ok ? "OK" : "RETRY",
                 patches::g_lean_fix_config.enable);
    if (ok && fresh) patches::avatar_overlay_show_test();
    return ok;
}

// Re-applies cgame patches on first load AND after a map-change reload (the engine
// reloads cgame_mp_x86.dll, reverting our hooks). Only latches the base on success
// so a mid-load detection retries.
void monitor_cgame() {
    HMODULE cgame = GetModuleHandleA("cgame_mp_x86.dll");
    if (!cgame) { g_cgame_applied = nullptr; return; }
    const bool fresh = (cgame != g_cgame_applied);
    if (fresh || patches::cgame_needs_reapply(cgame)) {
        if (apply_cgame_patches(cgame, fresh))
            g_cgame_applied = cgame;
    }
}

DWORD WINAPI patch_watcher_thread(LPVOID) {
    // Runs for the whole process. cgame_mp_x86.dll must be caught within a few ms of
    // load (else CG_Init -> CG_RegisterCgameShaders runs before hooks are in), AND it
    // is reloaded on every map change, so we keep monitoring + re-applying forever.
    for (;;) {
        if (!g_gamex86_patched) try_patch_gamex86();
        // register the version userinfo cvar as soon as the engine cvar system is up
        if (*(volatile int*)patches::CODMP_CVAR_COUNT_VA > 0) {
            patches::register_client_version_cvar();
            patches::competitive_force_cvars();  // force/lock snaps+cl_maxpackets+rate for 40-tick
            patches::settings_menu_tick();       // register/poll cod1x_* cvars + cg_fov unlock + hotkey
            patches::cheat_scan_tick();          // cvar-name cheat detection -> userinfo cod1x_ac
            patches::ruleset_tick();             // embedded PB ruleset (sv_competitive_ruleset) -> userinfo cod1x_rs
            patches::rinput_tick();              // follow m_rinput, publish m_rinput_hz
            patches::netmode_tick();             // follow cod1x_masterlist (1.6 <-> legacy 1.5)
            patches::session_report_tick();      // one 'bilan' line a minute in the log
            patches::render_clock_tick();        // cod1x_render_clock
            patches::process_priority_mmcss_tick();  // cod1x_mmcss
            patches::gpu_sync_tick();            // cod1x_gpu_fence
            patches::smodel_fast_tick();         // cod1x_smodel_fast
            patches::sensitivity_mg_tick();      // sensitivity_mg
            patches::trace_cull_tick();          // inline-model trace bounds test: the 10 s line
            patches::smodel_light_tick();        // DIAGNOSTIC: static-model surfaces relit, the 10 s line
            patches::smodel_lod_tick();          // detail clusters culled at their distance, the 10 s line
            patches::occlusion_tick();           // what the walls hide is not drawn (cod1x_occlusion), the 10 s line
            patches::zone_vis_tick();            // static models hidden from the eye's zone (maps/mp/<map>.zvis), the 10 s line
            patches::smodel_path_tick();         // DIAGNOSTIC: static-model surfaces on the CPU path
            patches::use_pickup_tick();          // cod1x_use_pickup
            patches::ini_lock_tick();            // r_fullscreen read-only, r_displayRefresh at max
            patches::net_diag_tick();            // a network silence still open gets its line
            patches::feel_diag_tick();           // cod1x_mark: the last 2 s in the log
        }
        patches::widescreen_update_stretch();    // drive the stretched-mode vfov ratio (live)
        patches::overlay_tick();                 // SwapBuffers hook still running? (diagnostic)
        patches::menu_hooks_tick();              // ui_mp_x86.dll: which engine menu is on top (home screen)
        patches::gamma_fix_tick();               // per-monitor gamma: focus/monitor transitions
        monitor_cgame();
        Sleep(5);
    }
    return 0;
}

}  // namespace

extern "C" BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved) {
    switch (reason) {
        case DLL_PROCESS_ATTACH:
            DisableThreadLibraryCalls(hModule);
            // FIRST, before we touch any file: a duplicate CoDMP.exe must not
            // get as far as sharing this install's config/logs (AMD alt-tab).
            patches::single_instance_guard();   // may ExitProcess
            // pk3s a previous PAM download could not replace (mod in use) -> swap now,
            // before the engine opens any pak
            patches::pam_install_swap_pending();
            // apply pending update (rename .new -> .dll) before file gets locked
            patches::updater_apply_pending();
            logger::init(hModule);
            logger::logf("cod1reloaded DLL_PROCESS_ATTACH (loaded as 0x%08x, version %s%s)",
                         (unsigned)(uintptr_t)hModule, patches::COD1RELOADED_VERSION,
#ifdef COD1RELOADED_DEV_UNLOCK
                         " DEV UNLOCK build - ini lock off, do not ship"
#else
                         ""
#endif
                         );
            patches::load_config(hModule);

            // must run before FS_InitFilesystem so the first pak scan picks it up (~150ms sync on cache miss)
            patches::avatar_overlay_prepare_pk3_blocking();

            patches::updater_start();
            patches::demo_upload_start();
            patches::discord_rpc_start();

            // phase 0: read-only offset validation; no-op unless antilag_diag_enable. see docs/lag_compensation_cod1_plan.md
            patches::antilag_start();

            // server-side: reject clients running an older cod1reloaded (ClientConnect gate)
            patches::version_gate_start();

            // 1ms timer res for precise com_maxfps; process-wide so set early
            patches::fps_cap_init();

            patches::cpu_affinity_apply();
            patches::process_priority_apply();
            patches::working_set_apply();
            patches::fso_disable_apply();

            patches::widescreen_fix_apply();
            patches::settings_menu_start();  // in-game 1.6X settings menu (FOV + screen ratio)
            patches::overlay_start();        // modern GL settings menu (Ctrl+M)
            patches::news_start();           // main-menu announcement card (news.txt online)

            // per-monitor hardware gamma (dual-screen light bugs; must precede vid init)
            patches::gamma_fix_start();

            // patch before Com_Init declares the dvar via Cvar_Get
            patches::apply_short_version_patch();

            // protocol 6 -> 10 (separate from vanilla) + repoint master server
            patches::apply_protocol_patch();

            // competitive: lift snaps (server-side) + cl_maxpackets (client-side) caps for real 40-tick
            patches::apply_competitive_caps();
            patches::settings_menu_patch_refresh_cap();   // r_displayRefresh: 200 -> 1000

            // A resolution the desktop is not already in can ONLY be presented by an
            // exclusive-fullscreen mode switch. Must run before the two patches below,
            // which it can turn off for this launch.
            patches::display_mode_guard();
            // `fullscreen = on/off` in the .ini beats a stale `seta r_fullscreen` left in
            // config_mp.cfg by an older build (players windowed without knowing why)
            patches::enforce_ini_fullscreen();
            // a crash in the middle of a demo fast-forward left mss_volume 0 in config_mp.cfg
            patches::demo_seek_startup_recover();
            // `demo <name>` switches to the demo's mod when its map lives there (rPAM map packs)
            patches::demo_mod_install();
            // refresh_rate = max: a custom res the driver lists below the panel's max Hz
            // is swapped for the res that has it (4:3 stretch emulated by the mod)
            patches::enforce_max_hz_native();

            // log every ChangeDisplaySettingsA + auto-retry a refused mode without
            // the forced refresh/bpp (AMD alt-tab restore failure -> white console)
            patches::mode_guard_start();

            // r_fullscreen default "0"; window_patch then makes it borderless (alt-tab works)
            patches::apply_fullscreen_patch();

            patches::apply_frame_limiter_patch();
            patches::render_clock_install();     // CL_Frame's draw: on the render clock when cod1x_render_clock > 0
            patches::smodel_fast_install();      // scene overflow (> 1021 models): heap, not the engine's sqrt scan
            patches::sensitivity_mg_install();   // CL_MouseMove's turret branch: sensitivity_mg
            patches::script_block_install();     // exec / vstr refused in binds and typed in the console
            patches::hunk_min_install();         // com_hunkMegs at least 256 (mp_liberation needs 167)
            patches::trace_cull_install();       // CM_BoxTrace: bounds test before an inline model's leaf trace
            patches::smodel_light_install();     // DIAGNOSTIC: count the static-model surface lighting (0x513ded)
            patches::smodel_lod_install();       // <map>_dtNNN detail clusters: distance cull under r_lodscale 0 (0x513d1f)
            patches::occlusion_install();        // the walk of the visible cells 0x506000: what the walls hide is not drawn
            patches::zone_vis_install();         // static-model add 0x5055b0: models the eye's zone cannot see are not drawn
            patches::smodel_path_install();      // DIAGNOSTIC: rb_surfaceTable[11] (RB_SurfaceStaticModel) wrapped
            patches::bone_probe_install();      // DEV DIAGNOSTIC: drawn bone positions (2026-09-29)

            // one frame in flight: glFinish after every SwapBuffers (gpu_sync = off to skip)
            patches::gpu_sync_start();

            // UDP packets and silences per direction -> bilan line + one line per gap (999 diagnosis)
            patches::net_diag_start();
            patches::ui_menu_limit_install();   // the UI's 64 menus -> 256 (hooks LoadLibraryA before the UI loads)

            // raw mouse input: hook GetCursorPos now, stays idle until m_rinput 1
            patches::rinput_start();

            // window doesn't exist at DllMain yet
            patches::start_window_watcher();

            try_patch_gamex86();
            monitor_cgame();
            if (HANDLE thread = CreateThread(NULL, 0, patch_watcher_thread, NULL, 0, NULL)) {
                CloseHandle(thread);
            }
            break;
        case DLL_PROCESS_DETACH:
            patches::session_report_final("fin");
            logger::flush();                 // ExitProcess already killed the writer thread
            if (reserved) {
                // PROCESS TERMINATION (ExitProcess / a crash): every other thread is already dead. Anything that
                // joins a thread or goes through Windows subsystems here hangs the dying process forever - the
                // gamma restore (SetDeviceGammaRamp -> mscms -> DisplayColorManagement, waits on a worker that
                // no longer exists) turned a map-load crash into a frozen full-screen window (10-26). Leave it:
                // Windows resets the gamma ramp with the process.
                patches::fps_cap_shutdown();     // timeEndPeriod only
                break;
            }
            patches::demo_seek_restore_now();
            patches::rinput_shutdown();      // unregister the raw input device + join its thread
            patches::gamma_fix_shutdown();   // never leave the desktop gamma modified
            patches::fps_cap_shutdown();
            patches::toast_shutdown();
            patches::avatar_overlay_shutdown();
            patches::discord_rpc_shutdown();
            break;
    }
    return TRUE;
}
