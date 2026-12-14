// feel_diag.h - what a player FEELS, in the log: "it stutters when I move".
//
// The bilan / rythme lines say how many frames there were and how regular they were. A
// player whose frames are perfect (4.000 ms +- 0.007) can still feel his movement snap:
// the server correcting the predicted position, snapshots arriving unevenly, a mouse that
// reports slower than the frame rate, or 250 fps on a 240 Hz screen. This adds:
//
//   - "jeu 60 s:" in the bilan - prediction corrections (count, mean, max, by size), the
//     interval between the server's packets (p50 / p99 / late ones), the mouse's report
//     rate and its gaps, frames that got no mouse movement in the middle of a movement;
//   - "ecran:" once per change - fps vs Hz without vsync: the drift that shows as a
//     tearing band rolling down the screen, and the render clock that aligns it;
//   - cod1x_mark: `bind F8 "cod1x_mark 1"`. The moment a player feels it, he presses the
//     key: the last 2 s are written frame group by frame group (100 ms) with every
//     long frame, packet gap and correction in them. Nothing is drawn, nothing changes in
//     game.
//
// Prediction corrections: Main/cgame_mp_x86.dll (md5 075e2af1, image base 0x30000000),
// CG_PredictPlayerState - after `fst [esp+0x14]` (the miss length = |old predicted origin -
// new one|) and the 0.1 test, `cmp [cg_showmiss.integer],ebx` at +0x2ab6e runs once per
// miss (the game's own "Prediction miss: %f" print). That 6-byte compare jumps to a stub
// that hands the length to us and compares the same way. cg.predictedError +0x20d240,
// cg.predictedErrorTime +0x20d23c (not read: the length is the stack value).
#ifndef COD1RELOADED_FEEL_DIAG_H
#define COD1RELOADED_FEEL_DIAG_H

#include <windows.h>

namespace patches {

bool feel_diag_install_cgame(HMODULE cgame);  // every cgame load (map change reloads it)
void feel_diag_frame(LONGLONG now_qpc);       // game thread, every frame boundary (frame_limiter)
void feel_diag_rx(LONGLONG now_qpc);          // game thread, a packet from the game server (net_diag)
void feel_diag_mouse_msg();                   // raw input thread, every WM_INPUT (rinput)
void feel_diag_mouse_take(bool moved);        // game thread, the engine's mouse read (rinput)
void feel_diag_tick();                        // watcher: registers cod1x_mark, writes a mark's lines
// session report: the "jeu" line (and "ecran" when the fps / Hz pair changes)
void feel_diag_report(const char* tag, double fps, int hz, bool exclusive, bool reset);

}  // namespace patches

#endif
