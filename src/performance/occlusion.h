// occlusion.h - what the walls hide from the player's eye is not drawn (cod1x_occlusion: 0 off, 1 =
// mp_liberation only (default), 2 = every map - the switch of the Ctrl+M menu).
//
// The engine culls a map by its portals and a few occluder volumes; on a map without them (mp_liberation: one big
// outdoor cell) it draws the whole frustum, walls or not - up to 2000 model surfaces for 130 that can be seen. This
// replaces the walk of the visible cells: the opaque walls are rasterised in a small depth buffer (occl_core), then
// every world surface and static model of the map is added only when a piece of it is not behind them. Players,
// weapons, effects and moving parts are never tested: everything in the frustum is drawn, as the engine marks them.
#pragma once

namespace patches {
void occlusion_install();   // DllMain: the call at 0x506000 and the static-model surface loop 0x513d90
void occlusion_frame();     // main thread, every frame: the cvar
void occlusion_tick();      // watcher thread: the 10 s line
}
