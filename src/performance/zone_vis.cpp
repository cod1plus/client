// zone_vis.cpp - see zone_vis.h
//
// CoDMP.exe 1.5:
//   0x5134c0 / 0x513780  a misc_model becomes a static model: its own hunk block (0x248 + 4n bytes), origin = the
//                        entity's "origin" read with sscanf("%f %f %f") at +0x44, scale +0x40, world box +0x9c..+0xb0,
//                        frame stamp +0xb4; linked into the cells it touches (0x5123c0)
//   0x5057d0             per visible cell: its static models (list at cell+0x38), each one not stamped this frame ->
//   0x5055b0             the add: eax = frustum plane count, edx = planes, [esp+4] = the model; box vs frustum, the
//                        near/far plane, every occluder, then stamp (+0xb4 = frameCount 0x199cf28) and
//                        RE_AddRefEntityToScene 0x4e0800. Prologue `push ebp; mov ebp,[esp+8]` (5 bytes, no jump
//                        lands inside) -> our jmp. A skipped model is not stamped: a second cell asks again (cheap).
//   0x199d530            tr.viewParms origin (the eye; what the LOD distance 0x4e0f10 measures from)
//   0x199cf34 / 0x14480a0  tr.world (0 while none) / its base name "mp_liberation" (RE_LoadWorldMap 0x501cc0)
//
// FILE maps/mp/<map>.zvis (little-endian, zvis_build.py):
//   "ZVIS", u32 version 1, nplace, nzones, nsets, setbytes, f32 x0, y0, cell, u32 nx, ny, bsp_len, bsp_crc
//   nplace x f32[3] origin ; (nx*ny + 1) x u32 first zone of cell (j*nx + i) ; nzones x {f32 zlo, zhi, u32 set,
//   u32 mask_lo, mask_hi} ; nsets x u8[setbytes]
// A zone applies when the eye is in its cell, its height in [zlo, zhi] and one of the 3 x 3 spots (cell / 8) around
// the eye's spot is in its mask (a spot a player reaches); several zones = the union of their sets.
#include "performance/zone_vis.h"
#include "core/logger.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" {
volatile uint32_t cod1x_zvis_resume = 0x005055b5;   // the add after its 5 replaced bytes
}

namespace patches {
namespace {

constexpr uintptr_t VA_SMODEL_ADD  = 0x005055b0;
constexpr uintptr_t VIEWORG        = 0x0199d530;
constexpr uintptr_t FRAMECOUNT     = 0x0199cf28;
constexpr uintptr_t WORLD_PTR      = 0x0199cf34;
constexpr uintptr_t WORLD_BASENAME = 0x014480a0;
constexpr uintptr_t CVAR_GET       = 0x0043b880;
constexpr uintptr_t VA_FS_OPENREAD = 0x0042bc70;   // int FS_FOpenFileRead(qpath, int* f, 0, 0) -> length (minimap.cpp)
constexpr uintptr_t VA_FS_READ     = 0x0042c610;   // int FS_Read(buf, len, f)
constexpr uintptr_t VA_FS_CLOSE    = 0x0042b600;   // FS_FCloseFile(f)
constexpr uintptr_t VA_FS_OPENFLAG = 0x01908e60;   // set to 1 by every caller of FS_FOpenFileRead

const uint8_t ADD_PROLOGUE[9] = { 0x55, 0x8b, 0x6c, 0x24, 0x08, 0x56, 0x57, 0x8b, 0xf8 };

typedef void* (__cdecl* CvarGet_t)(const char*, const char*, int);
typedef int   (__cdecl* FS_FOpenFileRead_t)(const char*, int*, int, int);
typedef int   (__cdecl* FS_Read_t)(void*, int, int);
typedef void  (__cdecl* FS_FCloseFile_t)(int);

struct Zone { float zlo, zhi; uint32_t set, mlo, mhi; };

struct Table {
    char map[64] = {};
    const void* world = nullptr;
    uint32_t nplace = 0, nsets = 0, setbytes = 0, nx = 0, ny = 0;
    float x0 = 0, y0 = 0, cell = 0;
    std::vector<float> ox, oy, oz;          // sorted by x
    std::vector<uint32_t> oidx;             // -> placement (bit) index
    std::vector<uint32_t> starts;
    std::vector<Zone> zones;
    std::vector<uint8_t> sets;
};

bool g_installed = false;
Table* g_table = nullptr;          // the loaded map's table (main thread only)
Table* g_active = nullptr;         // g_table while cod1x_zvis != 0, else null
int g_mode = 1;
void* g_cv = nullptr;
char g_checked_map[64] = {};       // last map looked up (file or not)
const void* g_checked_world = nullptr;

// per frame (the stub, main thread)
int g_frame = -1;
float g_eye[3] = {0, 0, 0};
const uint8_t* g_set = nullptr;    // null = draw everything this frame
std::vector<uint8_t> g_union;

// counters for the 10 s line (main thread writes, watcher reads: approximate is fine)
volatile long g_frames = 0, g_frames_zoned = 0, g_tested = 0, g_skipped = 0, g_unknown = 0;
long g_rep[5] = {0, 0, 0, 0, 0};
ULONGLONG g_last_log = 0;

uint32_t crc32(const uint8_t* p, size_t n) {
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
    }
    return ~c;
}

#ifdef ZONE_VIS_TEST
}  // namespace
const char* g_test_root = "";      // the offline test reads the files from a folder
namespace {
int fs_read(const char* path, std::vector<uint8_t>& out, int max_bytes) {
    char full[512];
    snprintf(full, sizeof full, "%s/%s", g_test_root, path);
    FILE* fp = fopen(full, "rb");
    if (!fp) return -1;
    fseek(fp, 0, SEEK_END);
    const int len = (int)ftell(fp);
    fseek(fp, 0, SEEK_SET);
    const int want = (max_bytes > 0 && len > max_bytes) ? max_bytes : len;
    out.resize(want > 0 ? (size_t)want : 0);
    const int got = want > 0 ? (int)fread(out.data(), 1, (size_t)want, fp) : 0;
    fclose(fp);
    return got == want ? len : -1;
}
#else
// whole file through the engine's file system (pk3 aware), into our own buffer
int fs_read(const char* path, std::vector<uint8_t>& out, int max_bytes) {
    int f = 0;
    *(volatile int*)VA_FS_OPENFLAG = 1;
    const int len = ((FS_FOpenFileRead_t)VA_FS_OPENREAD)(path, &f, 0, 0);
    if (!f) return -1;
    const int want = (max_bytes > 0 && len > max_bytes) ? max_bytes : len;
    out.resize(want > 0 ? (size_t)want : 0);
    const int got = want > 0 ? ((FS_Read_t)VA_FS_READ)(out.data(), want, f) : 0;
    ((FS_FCloseFile_t)VA_FS_CLOSE)(f);
    if (got != want) return -1;
    return len;
}
#endif

template <typename T> T rd(const uint8_t* p) { T v; memcpy(&v, p, sizeof v); return v; }

Table* load_table(const char* map, const void* world) {
    char path[160];
    snprintf(path, sizeof path, "maps/mp/%s.zvis", map);
    std::vector<uint8_t> d;
    if (fs_read(path, d, 0) < 0) {
        logger::logf("zone_vis: no %s - every static model of the frustum drawn as before", path);
        return nullptr;
    }
    const size_t H = 4 + 12 * 4;
    if (d.size() < H || memcmp(d.data(), "ZVIS", 4) != 0 || rd<uint32_t>(&d[4]) != 1) {
        logger::logf("zone_vis: %s is not a version 1 table - ignored", path);
        return nullptr;
    }
    Table* t = new Table();
    const uint8_t* p = d.data() + 8;
    t->nplace = rd<uint32_t>(p); const uint32_t nz = rd<uint32_t>(p + 4);
    t->nsets = rd<uint32_t>(p + 8); t->setbytes = rd<uint32_t>(p + 12);
    t->x0 = rd<float>(p + 16); t->y0 = rd<float>(p + 20); t->cell = rd<float>(p + 24);
    t->nx = rd<uint32_t>(p + 28); t->ny = rd<uint32_t>(p + 32);
    const uint32_t bsp_len = rd<uint32_t>(p + 36), bsp_crc = rd<uint32_t>(p + 40);
    const uint64_t need = H + (uint64_t)t->nplace * 12 + ((uint64_t)t->nx * t->ny + 1) * 4 + (uint64_t)nz * 20 +
                          (uint64_t)t->nsets * t->setbytes;
    if (t->nplace == 0 || t->nplace > 65536 || t->setbytes != (t->nplace + 7) / 8 || !(t->cell > 0.0f) ||
        (uint64_t)t->nx * t->ny > (1u << 22) || need != d.size()) {
        logger::logf("zone_vis: %s is malformed (%u bytes, %u expected) - ignored", path, (unsigned)d.size(),
                     (unsigned)need);
        delete t;
        return nullptr;
    }
    // the table must be the one built for THIS bsp: its length and the crc of its lump directory
    char bsp[160];
    snprintf(bsp, sizeof bsp, "maps/mp/%s.bsp", map);
    std::vector<uint8_t> hdr;
    const int blen = fs_read(bsp, hdr, 256);
    if (blen < 0 || hdr.size() != 256 || (uint32_t)blen != bsp_len || crc32(hdr.data(), 256) != bsp_crc) {
        logger::logf("zone_vis: %s was built for another %s (length %u / crc %08x, loaded %d / %08x) - ignored",
                     path, bsp, bsp_len, bsp_crc, blen, hdr.size() == 256 ? crc32(hdr.data(), 256) : 0u);
        delete t;
        return nullptr;
    }
    p = d.data() + H;
    std::vector<uint32_t> order(t->nplace);
    std::vector<float> x(t->nplace), y(t->nplace), z(t->nplace);
    for (uint32_t i = 0; i < t->nplace; ++i) {
        x[i] = rd<float>(p + i * 12); y[i] = rd<float>(p + i * 12 + 4); z[i] = rd<float>(p + i * 12 + 8);
        order[i] = i;
    }
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return x[a] < x[b]; });
    for (uint32_t i : order) { t->ox.push_back(x[i]); t->oy.push_back(y[i]); t->oz.push_back(z[i]); t->oidx.push_back(i); }
    p += t->nplace * 12;
    t->starts.resize((size_t)t->nx * t->ny + 1);
    memcpy(t->starts.data(), p, t->starts.size() * 4);
    p += t->starts.size() * 4;
    t->zones.resize(nz);
    memcpy(t->zones.data(), p, (size_t)nz * 20);
    p += (size_t)nz * 20;
    t->sets.assign(p, p + (size_t)t->nsets * t->setbytes);
    bool ok = t->starts[0] == 0 && t->starts.back() == nz;
    for (size_t i = 0; ok && i + 1 < t->starts.size(); ++i) ok = t->starts[i] <= t->starts[i + 1];
    for (uint32_t i = 0; ok && i < nz; ++i) ok = t->zones[i].set < t->nsets;
    if (!ok) {
        logger::logf("zone_vis: %s has bad zone indices - ignored", path);
        delete t;
        return nullptr;
    }
    snprintf(t->map, sizeof t->map, "%s", map);
    t->world = world;
    logger::logf("zone_vis: %s - %u static models, %u zones in %ux%u cells of %.0f u, %u visibility sets (%u bytes); "
                 "a model hidden from the eye's zone is not drawn (cod1x_zvis %d)",
                 path, t->nplace, nz, t->nx, t->ny, t->cell, t->nsets, (unsigned)d.size(), g_mode);
    return t;
}

// the placement whose origin is the model's (sscanf'd floats, the table's float32: equal, 0.05 u of slack)
int find_model(const Table* t, const float* o) {
    const float e = 0.05f;
    size_t i = std::lower_bound(t->ox.begin(), t->ox.end(), o[0] - e) - t->ox.begin();
    for (; i < t->ox.size() && t->ox[i] <= o[0] + e; ++i)
        if (fabsf(t->oy[i] - o[1]) <= e && fabsf(t->oz[i] - o[2]) <= e) return (int)t->oidx[i];
    return -1;
}

const uint8_t* zone_set(const Table* t, const float* eye) {
    const float fx = (eye[0] - t->x0) / t->cell, fy = (eye[1] - t->y0) / t->cell;
    if (!(fx >= 0.0f && fy >= 0.0f && fx < (float)t->nx && fy < (float)t->ny)) return nullptr;
    const int i = (int)fx, j = (int)fy;
    const int si = std::min(7, std::max(0, (int)((fx - i) * 8.0f)));
    const int sj = std::min(7, std::max(0, (int)((fy - j) * 8.0f)));
    uint64_t around = 0;
    for (int a = si - 1; a <= si + 1; ++a)
        for (int c = sj - 1; c <= sj + 1; ++c)
            if (a >= 0 && a < 8 && c >= 0 && c < 8) around |= 1ull << (c * 8 + a);
    const uint32_t ci = (uint32_t)j * t->nx + (uint32_t)i;
    const uint8_t* one = nullptr;
    int n = 0;
    for (uint32_t k = t->starts[ci]; k < t->starts[ci + 1]; ++k) {
        const Zone& z = t->zones[k];
        const uint64_t m = ((uint64_t)z.mhi << 32) | z.mlo;
        if (eye[2] < z.zlo || eye[2] > z.zhi || !(m & around)) continue;
        const uint8_t* s = &t->sets[(size_t)z.set * t->setbytes];
        if (n == 0) {
            one = s;
        } else {
            if (n == 1) g_union.assign(one, one + t->setbytes);
            for (uint32_t b = 0; b < t->setbytes; ++b) g_union[b] |= s[b];
        }
        ++n;
    }
    return n > 1 ? g_union.data() : one;
}

}  // namespace

// 1 = let the engine test and add it, 0 = not drawn (the add returns at once)
extern "C" int __cdecl cod1x_zvis_keep(const uint8_t* sm) {
    const Table* t = g_active;
    if (!t) return 1;
    const int fc = *(volatile int*)FRAMECOUNT;
    const float* eye = (const float*)VIEWORG;
    // a new frame, or another view inside the same frame (the eye moved): pick the zone again
    if (fc != g_frame || eye[0] != g_eye[0] || eye[1] != g_eye[1] || eye[2] != g_eye[2]) {
        const bool new_frame = fc != g_frame;
        g_frame = fc;
        memcpy(g_eye, eye, sizeof g_eye);
        g_set = nullptr;
        if (*(const void* volatile*)WORLD_PTR == t->world && strncmp((const char*)WORLD_BASENAME, t->map, 64) == 0)
            g_set = zone_set(t, g_eye);
        if (new_frame) {
            ++g_frames;
            if (g_set) ++g_frames_zoned;
        }
    }
    if (!g_set) return 1;
    const int k = find_model(t, (const float*)(sm + 0x44));
    if (k < 0) { ++g_unknown; return 1; }
    ++g_tested;
    if (g_set[k >> 3] & (1u << (k & 7))) return 1;
    ++g_skipped;
    if (g_mode == 2) return 1;
    // stamped like a model already in the scene: the walk (0x5057a8 `cmp [model+0xb4], frameCount`) skips it in
    // every other leaf it is linked into. Unstamped, a hidden model came back once per leaf - 19 000 calls a frame
    // for ~450 models in the 01:43 session. The only other reader, 0x516ad8 (adds a list without culling), skips it
    // as well: hidden for this frame there too.
    *(volatile int*)(sm + 0xb4) = fc;
    return 0;
}

namespace {

// entered as 0x5055b0: [esp+4] = the static model, eax/edx = the frustum (kept for the engine's code)
__attribute__((naked)) void smodel_add_hook() {
    __asm__ volatile(
        "pushl %%eax\n\t"
        "pushl %%ecx\n\t"
        "pushl %%edx\n\t"
        "pushl 0x10(%%esp)\n\t"
        "call _cod1x_zvis_keep\n\t"
        "addl $4, %%esp\n\t"
        "testl %%eax, %%eax\n\t"
        "popl %%edx\n\t"
        "popl %%ecx\n\t"
        "popl %%eax\n\t"
        "jz 1f\n\t"
        "pushl %%ebp\n\t"
        "movl 0x8(%%esp), %%ebp\n\t"
        "jmp *_cod1x_zvis_resume\n\t"
        "1:\n\t"
        "ret\n\t"
        : : : "memory");
}

}  // namespace

#ifndef ZONE_VIS_TEST
int engine_file_read(const char* path, std::vector<uint8_t>& out, int max_bytes) { return fs_read(path, out, max_bytes); }
#endif

void zone_vis_install() {
    if (g_installed) return;
    if ((uintptr_t)GetModuleHandleA(NULL) != 0x400000) return;
    uint8_t* site = (uint8_t*)VA_SMODEL_ADD;
    if (memcmp(site, ADD_PROLOGUE, sizeof ADD_PROLOGUE) != 0) {
        logger::logf("zone_vis: the static-model add 0x%08x starts %02x %02x %02x (not 1.5's, or hooked) - not installed",
                     (unsigned)VA_SMODEL_ADD, site[0], site[1], site[2]);
        return;
    }
    DWORD old = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) return;
    site[0] = 0xE9;
    const int32_t rel = (int32_t)((uintptr_t)&smodel_add_hook - (VA_SMODEL_ADD + 5));
    memcpy(site + 1, &rel, 4);
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    g_installed = true;
    logger::logf("zone_vis: static-model add 0x%08x hooked - a map's maps/mp/<map>.zvis hides the models its zones cannot see",
                 (unsigned)VA_SMODEL_ADD);
}

void zone_vis_frame() {
    if (!g_installed) return;
    if (!g_cv) g_cv = ((CvarGet_t)CVAR_GET)("cod1x_zvis", "1", 0x01);   // CVAR_ARCHIVE
    if (g_cv) {
        const int v = *(const int*)((const uint8_t*)g_cv + 0x20);        // cvar_t.integer
        if (v != g_mode) logger::logf("zone_vis: cod1x_zvis %d (%s)", v, v == 1 ? "on" : v == 2 ? "count only, all drawn" : "off");
        g_mode = v;
    }
    const void* world = *(const void* volatile*)WORLD_PTR;
    const char* map = (const char*)WORLD_BASENAME;
    if (world && map[0] && (world != g_checked_world || strncmp(map, g_checked_map, 64) != 0)) {
        g_active = nullptr;
        delete g_table;
        g_table = nullptr;
        char name[64];
        memcpy(name, map, 63);
        name[63] = 0;
        g_table = load_table(name, world);
        memcpy(g_checked_map, name, 64);
        g_checked_world = world;
        g_frame = -1;
    }
    g_active = (g_mode != 0) ? g_table : nullptr;
}

#ifdef ZONE_VIS_TEST
// offline: the same parse / lookups the game runs, on files from disk
void* zvis_test_load(const char* map) { return load_table(map, (const void*)1); }
int zvis_test_find(void* t, const float* o) { return find_model((const Table*)t, o); }
const uint8_t* zvis_test_zone(void* t, const float* eye) { return zone_set((const Table*)t, eye); }
unsigned zvis_test_setbytes(void* t) { return ((const Table*)t)->setbytes; }
#endif

void zone_vis_tick() {
    if (!g_installed) return;
    const ULONGLONG now = GetTickCount64();
    if (g_last_log && now - g_last_log < 10000) return;
    const long cur[5] = {g_frames, g_frames_zoned, g_tested, g_skipped, g_unknown};
    long d[5];
    for (int i = 0; i < 5; ++i) { d[i] = cur[i] - g_rep[i]; g_rep[i] = cur[i]; }
    if (g_last_log && d[0] > 0 && g_table) {
        logger::logf("zone_vis: last 10 s - %ld frames, %ld with the eye in a zone; per zoned frame %.0f static models "
                     "asked, %.0f hidden from the zone (%s), %.1f not in the table",
                     d[0], d[1], d[1] ? (double)d[2] / d[1] : 0.0, d[1] ? (double)d[3] / d[1] : 0.0,
                     g_mode == 2 ? "counted, drawn anyway" : "not drawn", d[1] ? (double)d[4] / d[1] : 0.0);
    }
    g_last_log = now;
}

}  // namespace patches
