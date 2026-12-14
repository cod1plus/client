// feel_diag.cpp - see feel_diag.h
#include "performance/feel_diag.h"
#include "core/logger.h"
#include "netcode/net_diag.h"
#include "netcode/protocol_patch.h"   // CODMP_CVAR_GET_VA, CODMP_CVAR_COUNT_VA
#include "netcode/competitive.h"      // CODMP_CVAR_SET_VA
#include "features/settings_menu.h"   // CODMP_CVAR_FINDVAR_VA

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace patches {

namespace {

typedef void* (__cdecl* Cvar_Get_t)(const char*, const char*, int);
typedef void* (__cdecl* Cvar_FindVar_t)(const char*);
typedef void* (__cdecl* Cvar_Set_t)(const char*, const char*);
constexpr int CV_INT = 0x20;

// ---- cgame (md5 075e2af1, image base 0x30000000) ----
constexpr uintptr_t CGAME_IMAGE_BASE = 0x30000000;
constexpr uintptr_t MISS_TEST_RVA    = 0x2ab59;    // fst [esp+0x14]; fcomp [0.1f]; fnstsw; test ah,0x41; jne
constexpr uintptr_t MISS_SITE_RVA    = 0x2ab6e;    // cmp [cg_showmiss.integer],ebx (39 1d imm32), then je
constexpr uintptr_t SHOWMISS_INT_VA  = 0x3029c36c;
constexpr uintptr_t MISS_LIMIT_VA    = 0x3006b7a8; // 0.1f
const uint8_t MISS_TEST[16] = { 0xd9, 0x54, 0x24, 0x14, 0xd8, 0x1d, 0, 0, 0, 0, 0xdf, 0xe0, 0xf6, 0xc4, 0x41, 0x0f };

constexpr double PERIOD_S    = 2.0;     // what a mark writes
constexpr int    BUCKET_MS   = 100;
constexpr int    MAX_MARKS   = 20;      // per session
constexpr int    MAX_EVENTS  = 24;      // per mark
constexpr unsigned RING      = 2048;    // frames (2 s up to 1000 fps)

LARGE_INTEGER g_freq = {};
double ms_of(LONGLONG ticks) { return g_freq.QuadPart ? (double)ticks * 1000.0 / (double)g_freq.QuadPart : 0.0; }
LONGLONG qpc_now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
void init_freq() { if (!g_freq.QuadPart) QueryPerformanceFrequency(&g_freq); }

// ---- prediction misses (game thread: the stub runs inside CG_PredictPlayerState) ----
volatile LONG g_miss_hooked = 0;
uintptr_t g_showmiss = 0;                 // &cg_showmiss.integer of this cgame load
uintptr_t g_back = 0;                     // the je after the compare
void*     g_note_fn = nullptr;

long   g_cur_miss_n = 0;                  // this frame
float  g_cur_miss_max = 0;
// cumulative (game thread writes, the watcher diffs)
volatile long g_miss_total = 0;
double g_miss_sum = 0;
long   g_miss_lt1 = 0, g_miss_1to4 = 0, g_miss_ge4 = 0;
float  g_miss_win_max = 0;
volatile LONG g_win_gen = 0;              // the watcher starts a new window
LONG   g_miss_gen_seen = 0;

extern "C" void __cdecl feel_note_miss(uint32_t bits) {
    float len;
    memcpy(&len, &bits, sizeof(len));
    if (!(len > 0.0f) || len > 100000.0f) return;
    ++g_cur_miss_n;
    if (len > g_cur_miss_max) g_cur_miss_max = len;
    const LONG gen = g_win_gen;
    if (gen != g_miss_gen_seen) { g_miss_gen_seen = gen; g_miss_win_max = 0; }
    if (len > g_miss_win_max) g_miss_win_max = len;
    g_miss_sum += len;
    if (len < 1.0f) ++g_miss_lt1; else if (len < 4.0f) ++g_miss_1to4; else ++g_miss_ge4;
    ++g_miss_total;
}

// In place of `cmp [cg_showmiss.integer],ebx` (6 bytes): the miss length is the float the
// game just stored at [esp+0x14]; the compare is redone on the same operands for the je.
__attribute__((naked)) void miss_stub() {
    __asm__ volatile(
        "pushal\n\t"
        "pushl 0x34(%%esp)\n\t"           /* [esp+0x14] + pushal (32) */
        "call *%0\n\t"
        "addl $4, %%esp\n\t"
        "popal\n\t"
        "pushl %%eax\n\t"
        "movl %1, %%eax\n\t"
        "cmpl %%ebx, (%%eax)\n\t"         /* = cmp [cg_showmiss.integer],ebx */
        "popl %%eax\n\t"                  /* pop leaves the flags alone */
        "jmp *%2\n\t"
        : : "m"(g_note_fn), "m"(g_showmiss), "m"(g_back));
}

// ---- server packets: intervals, 1 ms bins (game thread) ----
constexpr int RX_BINS = 256;
volatile long g_rx_hist[RX_BINS] = {};
LONGLONG g_rx_prev = 0;

// ---- mouse (raw input thread): report intervals in motion, 0.05 ms bins ----
constexpr int    MS_BINS   = 400;          // up to 20 ms
constexpr double MS_BIN_MS = 0.05;
constexpr double MS_MOTION_MS = 50.0;      // a longer gap = the mouse stopped
volatile long g_ms_hist[MS_BINS + 1] = {}; // last = 20..50 ms
volatile long g_ms_total = 0;              // messages
volatile long g_ms_motion_n = 0;           // intervals in motion
double g_ms_motion_sum = 0;                // their sum, ms
float  g_ms_win_max = 0;
LONG   g_ms_gen_seen = 0;
LONGLONG g_ms_prev = 0;

// ---- mouse as the engine reads it (game thread) ----
bool g_take_prev1 = false, g_take_prev2 = false;
bool g_take_this = false;                  // this frame's read moved
volatile long g_take_moving = 0;           // frames with movement
volatile long g_take_holes = 0;            // still frame between two moving ones

// ---- per-frame ring (game thread) ----
struct Frame {
    LONGLONG t;
    float    dt_ms;
    float    miss_max;
    uint16_t rx;
    uint16_t mmsg;
    uint8_t  moved;
    uint8_t  miss_n;
};
Frame    g_ring[RING];
unsigned g_ring_n = 0;                     // frames ever written
LONGLONG g_frame_prev = 0;
long     g_rx_seen = 0;
long     g_ms_seen = 0;

// ---- marks ----
void* volatile g_mark_cv = nullptr;        // cod1x_mark (registered by the watcher)
volatile LONG g_dump_pending = 0;
Frame    g_dump[RING];
unsigned g_dump_n = 0;
int      g_marks = 0;
bool     g_hint_logged = false;
LONGLONG g_last_mark = 0;

bool engine_ready() {
    return (uintptr_t)GetModuleHandleA(NULL) == 0x400000 && *(volatile int*)CODMP_CVAR_COUNT_VA > 0;
}
int cvar_int(const char* name, int fallback) {
    void* cv = ((Cvar_FindVar_t)CODMP_CVAR_FINDVAR_VA)(name);
    return cv ? *(int*)((char*)cv + CV_INT) : fallback;
}

// percentile of a histogram: the bin where the cumulated count passes q
int hist_pct(const long* h, int bins, long n, double q) {
    if (n <= 0) return -1;
    const long want = (long)ceil(q * (double)n);
    long acc = 0;
    for (int i = 0; i < bins; ++i) { acc += h[i]; if (acc >= want) return i; }
    return bins - 1;
}

// ---- a mark: the last 2 s, from the copy the game thread made ----
void write_mark() {
    const unsigned total = g_dump_n;
    if (!total) return;
    const unsigned avail = total < RING ? total : RING;
    const Frame& last = g_dump[(total - 1) % RING];
    const LONGLONG span = (LONGLONG)(PERIOD_S * (double)g_freq.QuadPart);
    unsigned first = total - 1, count = 1;
    while (count < avail) {
        const Frame& f = g_dump[(first - 1) % RING];
        if (last.t - f.t > span) break;
        --first; ++count;
    }
    // median frame time = what "normal" was
    static float sorted[RING];
    for (unsigned i = 0; i < count; ++i) sorted[i] = g_dump[(first + i) % RING].dt_ms;
    for (unsigned i = 1; i < count; ++i) {          // insertion sort, <= 2048 values once per mark
        float v = sorted[i]; int j = (int)i - 1;
        while (j >= 0 && sorted[j] > v) { sorted[j + 1] = sorted[j]; --j; }
        sorted[j + 1] = v;
    }
    const float med = sorted[count / 2];
    const float long_ms = med * 1.5f > med + 2.0f ? med * 1.5f : med + 2.0f;

    // summary
    float dt_max = 0, miss_max = 0, rx_gap_max = 0;
    long longs = 0, rx = 0, mmsg = 0, moved = 0, holes = 0, misses = 0;
    LONGLONG rx_last = 0;
    for (unsigned i = 0; i < count; ++i) {
        const Frame& f = g_dump[(first + i) % RING];
        if (f.dt_ms > dt_max) dt_max = f.dt_ms;
        if (f.dt_ms > long_ms) ++longs;
        rx += f.rx; mmsg += f.mmsg; moved += f.moved; misses += f.miss_n;
        if (f.miss_max > miss_max) miss_max = f.miss_max;
        if (f.rx) {
            if (rx_last) { const float g = (float)ms_of(f.t - rx_last); if (g > rx_gap_max) rx_gap_max = g; }
            rx_last = f.t;
        }
        if (i >= 1 && !f.moved && g_dump[(first + i - 1) % RING].moved && i + 1 < count &&
            g_dump[(first + i + 1) % RING].moved) ++holes;
    }
    const double secs = ms_of(last.t - g_dump[first % RING].t) / 1000.0;
    ++g_marks;
    logger::logf("MARK #%d (cod1x_mark): les %.1f dernieres s | images %ld, median %.2f ms, max %.1f ms, %ld longue(s) | "
                 "serveur %ld pq (ecart max %.0f ms) | souris %ld msg, %ld image(s) en mouvement, %ld trou(s) | "
                 "corrections %ld (max %.2f u)%s",
                 g_marks, secs, (long)count, med, dt_max, longs, rx, rx_gap_max, mmsg, moved, holes, misses, miss_max,
                 g_miss_hooked ? "" : " [corrections non mesurees: cgame inconnu]");

    // 100 ms groups, oldest first, time relative to the mark
    const LONGLONG t_end = last.t;
    const int groups = (int)(PERIOD_S * 1000.0 / BUCKET_MS);
    for (int gi = groups - 1; gi >= 0; --gi) {
        const double from = -(gi + 1) * (double)BUCKET_MS, to = -gi * (double)BUCKET_MS;
        long n = 0, grx = 0, gmsg = 0, gmoved = 0, gmiss = 0;
        float gmax = 0, gmissmax = 0;
        for (unsigned i = 0; i < count; ++i) {
            const Frame& f = g_dump[(first + i) % RING];
            const double rel = -ms_of(t_end - f.t);
            if (rel <= from || rel > to) continue;
            ++n; grx += f.rx; gmsg += f.mmsg; gmoved += f.moved; gmiss += f.miss_n;
            if (f.dt_ms > gmax) gmax = f.dt_ms;
            if (f.miss_max > gmissmax) gmissmax = f.miss_max;
        }
        if (!n) continue;
        char corr[48] = "";
        if (gmiss) snprintf(corr, sizeof(corr), " | corr %ld (max %.2f u)", gmiss, gmissmax);
        logger::logf("mark %+6.1f s: %3ld img (max %5.1f ms) | %2ld pq | souris %3ld msg, %3ld img en mvt%s",
                     to / 1000.0, n, gmax, grx, gmsg, gmoved, corr);
    }

    // what stood out, oldest first
    int events = 0;
    rx_last = 0;
    for (unsigned i = 0; i < count && events < MAX_EVENTS; ++i) {
        const Frame& f = g_dump[(first + i) % RING];
        const double rel = -ms_of(t_end - f.t);
        if (f.dt_ms > long_ms) { logger::logf("mark %+7.0f ms: image de %.1f ms", rel, f.dt_ms); ++events; }
        if (f.rx) {
            if (rx_last) {
                const double g = ms_of(f.t - rx_last);
                if (g > 40.0 && events < MAX_EVENTS) { logger::logf("mark %+7.0f ms: %.0f ms sans paquet du serveur", rel, g); ++events; }
            }
            rx_last = f.t;
        }
        if (f.miss_n && f.miss_max >= 0.5f && events < MAX_EVENTS) {
            logger::logf("mark %+7.0f ms: correction du serveur %.2f u", rel, f.miss_max); ++events;
        }
    }
}

// ---- "jeu" line: differences of the cumulative counters since the last report ----
struct Prev {
    long miss_total = 0, lt1 = 0, b14 = 0, ge4 = 0;
    double miss_sum = 0;
    long rx_hist[RX_BINS] = {};
    long ms_hist[MS_BINS + 1] = {};
    long ms_motion_n = 0;
    double ms_motion_sum = 0;
    long moving = 0, holes = 0;
} g_prev;

int g_screen_fps = -1, g_screen_hz = -1, g_screen_rc = -1, g_screen_swap = -1;

}  // namespace

bool feel_diag_install_cgame(HMODULE cgame) {
    init_freq();
    if (!cgame) return false;
    const uintptr_t base = (uintptr_t)cgame, delta = base - CGAME_IMAGE_BASE;
    uint8_t* site = (uint8_t*)(base + MISS_SITE_RVA);
    const uintptr_t back = (uintptr_t)site + 6;
    if (site[0] == 0xE9) {                              // already ours (same load)?
        const uintptr_t to = (uintptr_t)site + 5 + (intptr_t)*(const int32_t*)(site + 1);
        if (to == (uintptr_t)&miss_stub) return true;
    }
    uint8_t want[16];
    memcpy(want, MISS_TEST, sizeof(want));
    const uint32_t limit = (uint32_t)(MISS_LIMIT_VA + delta);
    memcpy(want + 6, &limit, 4);
    if (memcmp((const void*)(base + MISS_TEST_RVA), want, sizeof(want)) != 0 ||
        site[0] != 0x39 || site[1] != 0x1d || *(const uint32_t*)(site + 2) != SHOWMISS_INT_VA + delta ||
        *(const uint8_t*)back != 0x74) {
        InterlockedExchange(&g_miss_hooked, 0);
        logger::logf("feel_diag: CG_PredictPlayerState not as expected at cgame+0x%x - different cgame build? "
                     "corrections not measured", (unsigned)MISS_SITE_RVA);
        return false;
    }
    g_showmiss = SHOWMISS_INT_VA + delta;
    g_back = back;
    g_note_fn = (void*)&feel_note_miss;
    DWORD old = 0;
    if (!VirtualProtect(site, 6, PAGE_EXECUTE_READWRITE, &old)) return false;
    site[5] = 0x90;
    *(int32_t*)(site + 1) = (int32_t)((uintptr_t)&miss_stub - ((uintptr_t)site + 5));
    site[0] = 0xE9;
    VirtualProtect(site, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 6);
    InterlockedExchange(&g_miss_hooked, 1);
    logger::logf("feel_diag: prediction corrections counted (cgame+0x%x, the 'Prediction miss' test) - "
                 "'jeu' line in the bilan, cod1x_mark writes the last 2 s", (unsigned)MISS_SITE_RVA);
    return true;
}

void feel_diag_rx(LONGLONG now) {
    init_freq();
    if (g_rx_prev) {
        const double g = ms_of(now - g_rx_prev);
        if (g < 1000.0) {
            int b = (int)g;
            if (b >= RX_BINS) b = RX_BINS - 1;
            InterlockedIncrement(&g_rx_hist[b]);
        }
    }
    g_rx_prev = now;
}

void feel_diag_mouse_msg() {
    init_freq();
    const LONGLONG t = qpc_now();
    InterlockedIncrement(&g_ms_total);
    if (g_ms_prev) {
        const double g = ms_of(t - g_ms_prev);
        if (g < MS_MOTION_MS) {
            int b = (int)(g / MS_BIN_MS);
            if (b > MS_BINS) b = MS_BINS;
            InterlockedIncrement(&g_ms_hist[b]);
            InterlockedIncrement(&g_ms_motion_n);
            g_ms_motion_sum += g;
            const LONG gen = g_win_gen;
            if (gen != g_ms_gen_seen) { g_ms_gen_seen = gen; g_ms_win_max = 0; }
            if ((float)g > g_ms_win_max) g_ms_win_max = (float)g;
        }
    }
    g_ms_prev = t;
}

void feel_diag_mouse_take(bool moved) {
    if (moved) g_take_this = true;
}

void feel_diag_frame(LONGLONG now) {
    init_freq();
    // the engine's mouse reads of the frame that just ended
    const bool moved = g_take_this;
    g_take_this = false;
    if (moved) InterlockedIncrement(&g_take_moving);
    if (g_take_prev2 && !g_take_prev1 && moved) InterlockedIncrement(&g_take_holes);
    g_take_prev2 = g_take_prev1;
    g_take_prev1 = moved;

    const long rx_total = net_diag_rx_total();
    const long ms_total = g_ms_total;
    Frame& f = g_ring[g_ring_n % RING];
    f.t = now;
    f.dt_ms = g_frame_prev ? (float)ms_of(now - g_frame_prev) : 0.0f;
    const long rx = rx_total - g_rx_seen, mm = ms_total - g_ms_seen;
    f.rx = (uint16_t)(rx < 0 ? 0 : rx > 0xffff ? 0xffff : rx);
    f.mmsg = (uint16_t)(mm < 0 ? 0 : mm > 0xffff ? 0xffff : mm);
    f.moved = moved ? 1 : 0;
    f.miss_n = (uint8_t)(g_cur_miss_n > 255 ? 255 : g_cur_miss_n);
    f.miss_max = g_cur_miss_max;
    ++g_ring_n;
    g_rx_seen = rx_total;
    g_ms_seen = ms_total;
    g_frame_prev = now;
    g_cur_miss_n = 0;
    g_cur_miss_max = 0;

    // cod1x_mark: copy the ring for the watcher, put the cvar back to 0 (game thread)
    void* cv = g_mark_cv;
    if (cv && *(volatile int*)((char*)cv + CV_INT)) {
        ((Cvar_Set_t)CODMP_CVAR_SET_VA)("cod1x_mark", "0");
        const bool too_soon = g_last_mark && ms_of(now - g_last_mark) < 1000.0;
        if (!g_dump_pending && !too_soon && g_marks < MAX_MARKS) {
            memcpy(g_dump, g_ring, sizeof(g_ring));
            g_dump_n = g_ring_n;
            g_last_mark = now;
            InterlockedExchange(&g_dump_pending, 1);
        }
    }
}

void feel_diag_tick() {
    init_freq();
    if (!g_mark_cv && engine_ready()) {
        g_mark_cv = ((Cvar_Get_t)CODMP_CVAR_GET_VA)("cod1x_mark", "0", 0);
        if (g_mark_cv && !g_hint_logged) {
            g_hint_logged = true;
            logger::logf("feel_diag: cod1x_mark ready - bind a key (bind F8 \"cod1x_mark 1\") and press it the moment "
                         "the game feels wrong: the last 2 s go to this log");
        }
    }
    if (InterlockedCompareExchange(&g_dump_pending, 0, 0)) {
        write_mark();
        InterlockedExchange(&g_dump_pending, 0);
    }
}

void feel_diag_report(const char* tag, double fps, int hz, bool exclusive, bool reset) {
    init_freq();
    // corrections
    char corr[160];
    const long mt = g_miss_total, mn = mt - g_prev.miss_total;
    if (!g_miss_hooked && !mt) {
        snprintf(corr, sizeof(corr), "corrections -");
    } else {
        const double sum = g_miss_sum - g_prev.miss_sum;
        snprintf(corr, sizeof(corr), "corrections %ld (moy %.2f u, max %.2f u | <1 u %ld, 1-4 u %ld, >4 u %ld)",
                 mn, mn > 0 ? sum / mn : 0.0, mn > 0 ? (double)g_miss_win_max : 0.0,
                 g_miss_lt1 - g_prev.lt1, g_miss_1to4 - g_prev.b14, g_miss_ge4 - g_prev.ge4);
    }
    // server packet intervals
    long rxh[RX_BINS], rxn = 0;
    for (int i = 0; i < RX_BINS; ++i) { rxh[i] = g_rx_hist[i] - g_prev.rx_hist[i]; rxn += rxh[i]; }
    char srv[96];
    if (rxn < 20) {
        snprintf(srv, sizeof(srv), "serveur -");
    } else {
        const int p50 = hist_pct(rxh, RX_BINS, rxn, 0.50), p99 = hist_pct(rxh, RX_BINS, rxn, 0.99);
        const int late_from = p50 * 3 / 2 > p50 + 8 ? p50 * 3 / 2 : p50 + 8;
        long late = 0;
        for (int i = late_from + 1; i < RX_BINS; ++i) late += rxh[i];
        snprintf(srv, sizeof(srv), "serveur ecart p50 %d ms p99 %d ms, %ld en retard (> %d ms)", p50, p99, late, late_from);
    }
    // mouse
    long msh[MS_BINS + 1], msn = 0;
    for (int i = 0; i <= MS_BINS; ++i) { msh[i] = g_ms_hist[i] - g_prev.ms_hist[i]; msn += msh[i]; }
    const double ms_sum = g_ms_motion_sum - g_prev.ms_motion_sum;
    const long moving = g_take_moving - g_prev.moving, holes = g_take_holes - g_prev.holes;
    char mouse[160];
    if (msn >= 50 && ms_sum > 0) {
        const int p99 = hist_pct(msh, MS_BINS + 1, msn, 0.99);
        snprintf(mouse, sizeof(mouse), "souris ~%.0f Hz (ecart p99 %.2f ms, max %.1f) | %ld image(s) sans souris en mouvement sur %ld",
                 (double)msn * 1000.0 / ms_sum, p99 >= MS_BINS ? 20.0 : (p99 + 1) * MS_BIN_MS, (double)g_ms_win_max, holes, moving);
    } else {
        snprintf(mouse, sizeof(mouse), "souris brute - | %ld image(s) sans souris en mouvement sur %ld", holes, moving);
    }
    if (mn > 0 || rxn >= 20 || msn >= 50 || moving > 0)
        logger::logf("jeu %s: %s | %s | %s", tag, corr, srv, mouse);

    // the screen: fps vs Hz without vsync, written when the pair changes
    if (hz > 0 && fps > 30.0) {
        const int swap = cvar_int("r_swapInterval", 0), rc = cvar_int("cod1x_render_clock", 0);
        const int f5 = (int)(fps / 5.0 + 0.5) * 5;
        if (f5 != g_screen_fps || hz != g_screen_hz || rc != g_screen_rc || swap != g_screen_swap) {
            g_screen_fps = f5; g_screen_hz = hz; g_screen_rc = rc; g_screen_swap = swap;
            const double beat = fabs(fps - (double)hz);
            if (swap) {
                logger::logf("ecran: vsync (r_swapInterval %d) a %d Hz %s - images calees sur l'ecran, +1 image de retard environ",
                             swap, hz, exclusive ? "exclusif" : "fenetre");
            } else if (rc > 0) {
                logger::logf("ecran: render clock %d images/s sur %d Hz (commandes a %.0f fps)", rc, hz, fps);
            } else if (beat >= 1.0 && beat < hz * 0.5) {
                logger::logf("ecran: %.0f fps sur %d Hz sans vsync -> l'image se decale %.0f fois/s (bande de dechirure "
                             "qui defile, surtout visible en se deplacant) ; cod1x_render_clock %d cale l'affichage sur l'ecran",
                             fps, hz, beat, hz);
            } else {
                logger::logf("ecran: %.0f fps sur %d Hz sans vsync", fps, hz);
            }
        }
    }

    if (reset) {
        g_prev.miss_total = mt; g_prev.miss_sum = g_miss_sum;
        g_prev.lt1 = g_miss_lt1; g_prev.b14 = g_miss_1to4; g_prev.ge4 = g_miss_ge4;
        for (int i = 0; i < RX_BINS; ++i) g_prev.rx_hist[i] = g_rx_hist[i];
        for (int i = 0; i <= MS_BINS; ++i) g_prev.ms_hist[i] = g_ms_hist[i];
        g_prev.ms_motion_n = g_ms_motion_n; g_prev.ms_motion_sum = g_ms_motion_sum;
        g_prev.moving = g_take_moving; g_prev.holes = g_take_holes;
        InterlockedIncrement(&g_win_gen);
        g_miss_win_max = 0;
        g_ms_win_max = 0;
    }
}

}  // namespace patches
