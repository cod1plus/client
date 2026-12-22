// zone_vis.h - per-zone static-model visibility: a model hidden behind the walls from where the player stands is not
// added to the scene.
//
// CoD1 culls the world by cell and portal but adds every static model (misc_model) of the frustum (CoDMP.exe 1.5
// 0x5057d0 -> 0x5055b0: box vs frustum and occluder volumes only), even one three buildings away, and each costs draw
// calls - 2.3 us apiece when the driver runs single-threaded (memory 10-27, mp_liberation). A map can ship
// maps/mp/<map>.zvis (map_creator/zvis/zvis_build.py): for each zone of the map (a 128 u cell x a floor where a
// player stands), the models that can be seen from it. 0x5055b0 jumps here first; a model the eye's zone does not
// list returns before any test. Everything else is the engine's: no file, an eye in no zone (a free spectator in the
// air), a model the file does not list, a table built for another bsp (length + header crc differ).
//
// cvar cod1x_zvis (archived): 1 = on (default), 0 = off, 2 = decide and count but draw everything (A/B).
#ifndef COD1RELOADED_ZONE_VIS_H
#define COD1RELOADED_ZONE_VIS_H

#include <cstdint>
#include <vector>

namespace patches {

// a whole file (or its first max_bytes) through the engine's file system, pk3s included; its length, -1 = none
int engine_file_read(const char* path, std::vector<uint8_t>& out, int max_bytes);

void zone_vis_install();   // DllMain: the jmp at 0x5055b0
void zone_vis_frame();     // main thread, every frame (bench.cpp): the cvar, a new map -> load its table
void zone_vis_tick();      // watcher thread: the 10 s line

}  // namespace patches

#endif
