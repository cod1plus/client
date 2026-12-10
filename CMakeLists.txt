cmake_minimum_required(VERSION 3.16)
# C is here for src/shared/, which is plain C so that cod1plus.so (gcc, no C++) can
# compile the very same file. See src/shared/lean_controllers.h.
project(cod1reloaded LANGUAGES C CXX)

# CoD1 is a 32-bit game. Force 32-bit build.
if (NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR
        "cod1reloaded must be built as 32-bit. "
        "Use a 32-bit MinGW (e.g. i686-w64-mingw32-g++) or pass -m32.")
endif()

# Native multilib gcc (msys2) needs -m32 to force 32-bit. The i686-w64-mingw32
# cross-compiler is already 32-bit and rejects -m32, so only add it natively.
if (NOT CMAKE_CROSSCOMPILING)
    add_compile_options(-m32)
    add_link_options(-m32)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(COD1RELOADED_SOURCES
    # Compiled into cod1plus.so as well, from a byte-identical copy in that repo.
    # If you change it here, copy it there (and vice versa) - both sides print
    # lc_banner() at install so a drift shows up in the two logs.
    src/shared/lean_controllers.c
    src/core/main.cpp
    src/core/patches.cpp
    src/gameplay/viewheight_fix.cpp
    src/gameplay/lean_fix.cpp
    src/gameplay/swing_fix.cpp
    src/core/logger.cpp
    src/core/iat.cpp
    src/core/wndhub.cpp
    src/features/news.cpp
    src/input/rinput.cpp
    src/input/sensitivity_mg.cpp
    src/input/script_block.cpp
    src/core/hunk_min.cpp
    src/netcode/version_patch.cpp
    src/netcode/protocol_patch.cpp
    src/netcode/competitive.cpp
    src/netcode/cheat_scan.cpp
    src/netcode/ruleset_eval.cpp
    src/netcode/ruleset_parse.cpp
    src/netcode/ruleset_fetch.cpp
    src/features/pam_install.cpp
    src/features/pkg_frame.cpp
    src/features/workshop.cpp
    src/netcode/ruleset.cpp
    src/netcode/version_gate.cpp
    src/video/window_patch.cpp
    src/video/fullscreen_patch.cpp
    src/video/display_probe.cpp
    src/video/mode_guard.cpp
    src/performance/fps_cap.cpp
    src/performance/frame_limiter.cpp
    src/performance/pacing_stats.cpp
    src/performance/render_clock.cpp
    src/performance/smodel_fast.cpp
    src/performance/trace_cull.cpp
    src/performance/smodel_light.cpp
    src/performance/bench.cpp
    src/performance/smodel_lod.cpp
    src/performance/smodel_path.cpp
    src/performance/stall_trace.cpp
    src/performance/gpu_sync.cpp
    src/core/session_report.cpp
    src/core/hook_prof.cpp
    src/core/ini_lock.cpp
    src/netcode/net_diag.cpp
    src/features/demo_index.cpp
    src/features/pak_checksum.cpp
    src/ui/demo_library.cpp
    src/ui/demo_seek.cpp
    src/ui/demo_mod.cpp
    src/ui/eye_debug.cpp
    src/features/updater.cpp
    src/features/demo_upload.cpp
    src/core/toast.cpp
    src/performance/cpu_affinity.cpp
    src/performance/process_priority.cpp
    src/performance/working_set.cpp
    src/performance/fso_disable.cpp
    src/video/widescreen_fix.cpp
    src/video/gamma_fix.cpp
    src/features/avatar_overlay.cpp
    src/features/engine_2d.cpp
    src/features/hitbox_view.cpp
    src/features/discord_rpc.cpp
    src/features/settings_menu.cpp
    src/gameplay/stance_fix.cpp
    src/gameplay/anim_clamp.cpp
    src/gameplay/bone_probe.cpp
    src/gameplay/hitbox_client.cpp
    src/gameplay/inspect.cpp
    src/gameplay/use_pickup.cpp
    src/netcode/antilag.cpp
    src/core/single_instance.cpp
    src/core/platform.cpp
    src/core/platform_state.cpp
    src/ui/gl_overlay.cpp
    src/ui/ui_draw.cpp
    src/ui/modern_menu.cpp
    src/ui/home_menu.cpp
    src/ui/menu_hooks.cpp
    src/ui/player_preview.cpp
    src/ui/streamer_hud.cpp
    src/ui/game_image.cpp
    src/ui/radar_map.cpp
    src/ui/minimap.cpp
    src/ui/hud_editor.cpp
    src/ui/hud_layout.cpp
    src/ui/workshop_tab.cpp
)

add_library(cod1reloaded SHARED
    ${COD1RELOADED_SOURCES}
)

add_library(mss32 SHARED
    ${COD1RELOADED_SOURCES}
    src/mss32_proxy.def
)

# The shipped cod1reloaded.ini goes into the DLL as a byte array (build/generated/
# ini_template.h): a launch without the file next to mss32.dll writes it back instead of
# running the compiled defaults in silence. Re-generated whenever the .ini changes.
file(READ "${CMAKE_SOURCE_DIR}/cod1reloaded.ini" COD1RELOADED_INI_HEX HEX)
string(LENGTH "${COD1RELOADED_INI_HEX}" _ini_hex_len)
math(EXPR COD1RELOADED_INI_SIZE "${_ini_hex_len} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," COD1RELOADED_INI_BYTES "${COD1RELOADED_INI_HEX}")
configure_file("${CMAKE_SOURCE_DIR}/src/core/ini_template.h.in"
               "${CMAKE_BINARY_DIR}/generated/ini_template.h" @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/cod1reloaded.ini")

target_include_directories(cod1reloaded PRIVATE src "${CMAKE_BINARY_DIR}/generated")
target_include_directories(mss32 PRIVATE src "${CMAKE_BINARY_DIR}/generated")

# Build a DLL that never touches the mouse at all, for bisecting input problems.
# `raw_mouse_input = off` in the ini is NOT the same thing: it only sets the default of
# the m_rinput cvar, while rinput_start() still installs the GetCursorPos IAT hook at
# DllMain. With this option the hook is never installed and the engine's mouse path is
# exactly vanilla.
#     cmake -S . -B build-norinput -DCOD1RELOADED_NO_RINPUT=ON ...
option(COD1RELOADED_NO_RINPUT "Do not install the raw-input GetCursorPos hook" OFF)

# The two variants MUST NOT share an output directory. Both build trees resolve their
# output against CMAKE_SOURCE_DIR, so before this they both wrote <source>/build/mss32.dll
# and whichever was built last silently replaced the other - a release could ship the
# wrong one with nothing to show for it. The DLL cannot be renamed (it is a proxy and has
# to be called mss32.dll), so the variants are separated by DIRECTORY instead.
set(COD1RELOADED_OUTPUT_DIR "${CMAKE_SOURCE_DIR}/build")
if (COD1RELOADED_NO_RINPUT)
    target_compile_definitions(cod1reloaded PRIVATE COD1RELOADED_NO_RINPUT=1)
    target_compile_definitions(mss32 PRIVATE COD1RELOADED_NO_RINPUT=1)
    set(COD1RELOADED_OUTPUT_DIR "${CMAKE_SOURCE_DIR}/build/norinput")
    message(STATUS "cod1reloaded: raw input DISABLED at compile time (no GetCursorPos hook)")
    message(STATUS "cod1reloaded: output -> ${COD1RELOADED_OUTPUT_DIR}")
endif()

# Mac (Siliconium / Wine). Every build detects Wine at run time and applies the mac profile
# by itself (core/platform.cpp) - this option only FORCES it, to test the profile on Windows.
# Its DLL goes to build/mac/ so it never replaces the standard one.
#     cmake -S . -B build-mac -DCOD1RELOADED_FORCE_MAC_PROFILE=ON ...
option(COD1RELOADED_FORCE_MAC_PROFILE "Apply the mac (Wine) profile even on Windows (tests)" OFF)
if (COD1RELOADED_FORCE_MAC_PROFILE)
    target_compile_definitions(cod1reloaded PRIVATE COD1RELOADED_FORCE_MAC_PROFILE=1)
    target_compile_definitions(mss32 PRIVATE COD1RELOADED_FORCE_MAC_PROFILE=1)
    set(COD1RELOADED_OUTPUT_DIR "${COD1RELOADED_OUTPUT_DIR}/mac")
    message(STATUS "cod1reloaded: mac profile FORCED (tests on Windows)")
    message(STATUS "cod1reloaded: output -> ${COD1RELOADED_OUTPUT_DIR}")
endif()

# Weapon inspect (gameplay/inspect.cpp, `cod1x_inspect`, Ctrl+M > Inspect) waits for a later
# version: OFF = the view weapon hook is never installed, its cvars are never registered and
# the Inspect tab is not in the rail. The code still compiles, so it cannot rot meanwhile.
#     cmake -S . -B build-inspect -DCOD1RELOADED_WEAPON_INSPECT=ON ...
option(COD1RELOADED_WEAPON_INSPECT "Weapon inspect (cod1x_inspect) and the Ctrl+M Inspect tab" OFF)
if (COD1RELOADED_WEAPON_INSPECT)
    target_compile_definitions(cod1reloaded PRIVATE COD1RELOADED_WEAPON_INSPECT=1)
    target_compile_definitions(mss32 PRIVATE COD1RELOADED_WEAPON_INSPECT=1)
    message(STATUS "cod1reloaded: weapon inspect ON")
endif()

# Dev builds only: core/ini_lock.cpp imposes nothing - the seven locked keys are taken as
# written in cod1reloaded.ini (e.g. gpu_sync = on to force the sync instead of auto) and
# r_fullscreen / r_displayRefresh are left to the engine. The log says so at every launch.
# Never ship this: the whole point of the lock is that everybody plays the same.
#     cmake -S . -B build-devunlock -DCOD1RELOADED_DEV_UNLOCK=ON ...
option(COD1RELOADED_DEV_UNLOCK "ini_lock imposes nothing: the .ini is taken as written (dev only)" OFF)
if (COD1RELOADED_DEV_UNLOCK)
    target_compile_definitions(cod1reloaded PRIVATE COD1RELOADED_DEV_UNLOCK=1)
    target_compile_definitions(mss32 PRIVATE COD1RELOADED_DEV_UNLOCK=1)
    set(COD1RELOADED_OUTPUT_DIR "${COD1RELOADED_OUTPUT_DIR}/devunlock")
    message(STATUS "cod1reloaded: DEV UNLOCK - ini_lock imposes nothing (do not ship)")
    message(STATUS "cod1reloaded: output -> ${COD1RELOADED_OUTPUT_DIR}")
endif()

target_compile_options(cod1reloaded PRIVATE
    -Wall -Wextra -Wno-unused-parameter
    -O2
)
target_compile_options(mss32 PRIVATE
    -Wall -Wextra -Wno-unused-parameter
    -O2
)

target_link_options(cod1reloaded PRIVATE
    -static -static-libgcc -static-libstdc++
    # -static embeds libwinpthread so the DLL has zero non-Windows deps.
    # No --kill-at: we want plain symbol names for now.
)
target_link_options(mss32 PRIVATE
    -static -static-libgcc -static-libstdc++
)

target_link_libraries(cod1reloaded PRIVATE
    kernel32 user32 winmm wininet shell32 advapi32 gdiplus gdi32 opengl32 ole32
)
target_link_libraries(mss32 PRIVATE
    kernel32 user32 winmm wininet shell32 advapi32 gdiplus gdi32 opengl32 ole32
)

set_target_properties(cod1reloaded PROPERTIES
    PREFIX ""
    OUTPUT_NAME "cod1reloaded"
    RUNTIME_OUTPUT_DIRECTORY "${COD1RELOADED_OUTPUT_DIR}"
)

set_target_properties(mss32 PROPERTIES
    PREFIX ""
    OUTPUT_NAME "mss32"
    RUNTIME_OUTPUT_DIRECTORY "${COD1RELOADED_OUTPUT_DIR}"
)

# Offline render of the native streamer overlay (tools/hud_preview/main.cpp): the same
# drawing code as the DLL, into a PNG - how its look is checked before shipping.
#     mingw32-make hud_preview && build/hud_preview.exe scene.txt out.png
add_executable(hud_preview EXCLUDE_FROM_ALL
    tools/hud_preview/main.cpp
    src/ui/ui_draw.cpp
    src/ui/streamer_hud.cpp
    src/ui/game_image.cpp
    src/ui/radar_map.cpp
)
target_include_directories(hud_preview PRIVATE src)
target_compile_options(hud_preview PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
target_link_options(hud_preview PRIVATE -static -static-libgcc -static-libstdc++)
target_link_libraries(hud_preview PRIVATE user32 gdi32 gdiplus opengl32 ole32)
set_target_properties(hud_preview PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${COD1RELOADED_OUTPUT_DIR}")

# Offline render of the minimap (tools/minimap_preview/main.cpp): the same drawing code as
# the DLL, on a game screenshot, from a map's BSP or a minimaps pack - how it is tuned.
#     mingw32-make minimap_preview && build/minimap_preview.exe scene.txt
add_executable(minimap_preview EXCLUDE_FROM_ALL
    tools/minimap_preview/main.cpp
    src/ui/ui_draw.cpp
    src/ui/minimap.cpp
    src/ui/radar_map.cpp
)
target_include_directories(minimap_preview PRIVATE src)
target_compile_options(minimap_preview PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
target_link_options(minimap_preview PRIVATE -static -static-libgcc -static-libstdc++)
target_link_libraries(minimap_preview PRIVATE user32 gdi32 gdiplus opengl32 ole32)
set_target_properties(minimap_preview PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${COD1RELOADED_OUTPUT_DIR}")

# Offline render of the Ctrl+M > Workshop tab (tools/workshop_preview/main.cpp) against a real
# catalog; it installs into its own folder, so copy the exe to a scratch folder first.
#     mingw32-make workshop_preview && workshop_preview.exe <catalog url> out.png [w h] [--install]
add_executable(workshop_preview EXCLUDE_FROM_ALL
    tools/workshop_preview/main.cpp
    src/ui/ui_draw.cpp
    src/ui/workshop_tab.cpp
    src/features/workshop.cpp
    src/features/pam_install.cpp
)
target_include_directories(workshop_preview PRIVATE src)
target_compile_options(workshop_preview PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
target_link_options(workshop_preview PRIVATE -static -static-libgcc -static-libstdc++)
target_link_libraries(workshop_preview PRIVATE user32 gdi32 gdiplus opengl32 ole32 wininet advapi32)
set_target_properties(workshop_preview PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${COD1RELOADED_OUTPUT_DIR}")
