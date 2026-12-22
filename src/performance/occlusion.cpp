// occlusion.cpp - see occlusion.h
//
// CoDMP.exe 1.5:
//   0x506000 call 0x5057d0(cell, portal plane, frustum planes, 4, dlight bits)   the walk of the cells seen through
//                      the portals from the eye's cell (R_AddWorldSurfaces 0x505f10; cdecl). Everything around it stays:
//                      the entities' own culling before, 0x505e70 (surfaces past the far plane) after.
//   0x5055b0           what the walk does with a static model; its end: stamp [sm+0xb4] = frameCount 0x199cf28, then
//                      RE_AddRefEntityToScene 0x4e0800(sm, sm)
//   0x504e70 / 0x504860  entities (players, weapons, script models): the first, before the walk, marks each one in the
//                      frustum hidden (scene copy +0x2b4 = 2) and links it to its cells (cell +0x3c: {entity*, box, next +0x1c});
//                      the second, called for every cell the walk enters when the cvar at 0x199b8d4 is on, clears the mark. An
//                      entity whose mark stays is not drawn: the replacement has to clear them all.
//   0x502a60           what the walk does with a world surface that passed: eax = dlight bits, [esp+4] = the entry
//                      { int frameStamp, shader*, surface* }; stamps it and adds the draw surface
//   0x513d90           R_AddStaticModelSurfaces, top of the loop over the surfaces of the chosen LOD: esi = the scene's copy
//                      of the static model ([esi+0x2b0] = the model itself),
//                      edi = surface + 0xc, ebp / [esp+0x10] = the indices; the next surface is at 0x513f87
//   tr.world 0x199cf34: +0x120 / +0x124 cells (0x40 bytes: +0x18 surface tree, +0x38 static-model links {sm*, next}),
//                      +0x144 / +0x148 cull groups (0x24 bytes: +0x18 entries, +0x1c count)
//   tree node (0x28):  +0x18 entries (12 bytes each), +0x1c count, +0x20 children, +0x24 child count
//   world surface:     +0 type, +0xc / +0x18 bounds, +0x24 vertices, +0x40 xyz (float3), +0x44 index count, +0x48 u16 indices
//   shader:            +0 name, +0x58 sort (float, 5 = opaque), +0xa8 cull (0 front, 1 back, 2 none), +0xac deforms, +0x150 / +0x154
//                      stages; stage +0x684 state bits (0xff blend, 0x100 depth write, 0x70000000 alpha test)
//   static model:      +0x1c axis[3], +0x40 scale, +0x44 origin, +0x98 info, +0x9c / +0xa8 world box, +0xb4 stamp
//   info:              +4 LOD count, +0xc LOD*[]; LOD: int surface count, then surfaces of 0x30 bytes from +4:
//                      +8 shader, +0x10 / +0x12 index / vertex counts (u16), +0x1c xyz (float3), +0x20 u16 indices
//   tr.viewParms 0x199d530: origin, axis[3] (forward, left, up) +0xc, 0x199d638 portal view, 0x199d668 / 6c fov x / y
#include "performance/occlusion.h"
#include "performance/occl_core.h"
#include "performance/zone_vis.h"
#include "core/logger.h"

#include <windows.h>
#include <emmintrin.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

extern "C" int __cdecl cod1x_zvis_keep(const uint8_t* sm);

extern "C" {
volatile uint32_t cod1x_occl_surf_resume = 0x00513d96;
volatile uint32_t cod1x_occl_surf_next = 0x00513f87;
volatile uint32_t cod1x_occl_add_surface = 0x00502a60;
volatile long cod1x_occl_live = 0;      // 1 = this view's static-model surfaces are tested
}

namespace patches {
namespace {

constexpr uintptr_t VA_WALK_CALL   = 0x00506000;
constexpr uintptr_t VA_WALK        = 0x005057d0;
constexpr uintptr_t VA_SURF_LOOP   = 0x00513d90;
constexpr uintptr_t VA_ADD_ENTITY  = 0x004e0800;
constexpr uintptr_t WORLD_PTR      = 0x0199cf34;
constexpr uintptr_t WORLD_BASENAME = 0x014480a0;
constexpr uintptr_t FRAMECOUNT     = 0x0199cf28;
constexpr uintptr_t VIEW_ORIGIN    = 0x0199d530;
constexpr uintptr_t VIEW_AXIS      = 0x0199d53c;
constexpr uintptr_t VIEW_ISPORTAL  = 0x0199d638;
constexpr uintptr_t VIEW_FOVX      = 0x0199d668;
constexpr uintptr_t VIEW_FOVY      = 0x0199d66c;
constexpr uintptr_t FAR_PLANE_PTR  = 0x01448a40;     // plane* or 0 (no far cull)
constexpr uintptr_t CV_DRAWSMODELS = 0x0199ba68;     // cvar_t*: 0x505740 adds no static model when it is 0
constexpr uintptr_t CV_ENTITIES    = 0x0199b8d4;     // cvar_t*: 0x505380 leaves the entities hidden when it is 0
constexpr uintptr_t CVAR_GET       = 0x0043b880;

const uint8_t LOOP_BYTES[6] = {0x8b, 0x86, 0xb0, 0x02, 0x00, 0x00};   // mov eax, [esi+0x2b0]

typedef void* (__cdecl* CvarGet_t)(const char*, const char*, int);
typedef void (__cdecl* Walk_t)(void*, void*, void*, int, int);
typedef void (__cdecl* AddEntity_t)(void*, void*);

struct Box { float lo[3], hi[3]; };
struct Item {                       // a world surface entry, or one surface of a static model
    uint8_t* ptr;
    Box all;
    uint32_t first, count;          // its smaller boxes in g_boxes (count 0 = the whole box only)
};
struct Model { uint8_t* sm; };

bool g_installed = false;
void* g_cv = nullptr;
int g_mode = 0;

occl::Buffer* g_buf = nullptr;
std::vector<Box> g_boxes;
std::vector<Item> g_world;
std::vector<Model> g_models;
std::vector<Item> g_msurf;
struct Slot { const uint8_t *sm, *surf; uint32_t item; };
std::vector<Slot> g_slots;                       // (static model, surface) -> g_msurf, open addressing
uint32_t g_slot_mask = 0;

struct Key { const void *world, *cells, *models; int mode; char name[64]; };
Key g_key = {};
bool g_ready = false;
int g_last_fc = 0;

// counters of the 10 s line (main thread writes, watcher reads)
volatile long g_n_frames = 0, g_n_world = 0, g_n_world_in = 0, g_n_models = 0, g_n_surf = 0, g_n_surf_in = 0, g_n_ents = 0;
volatile long long g_t_render = 0, g_t_walk = 0, g_t_surf = 0;
double g_ms = 0.0;
ULONGLONG g_last_log = 0;

template <class T> T rd(uintptr_t a) { return *(const volatile T*)a; }
template <class T> T at(const void* p, int off) { return *(const T*)((const uint8_t*)p + off); }

long long now_ticks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

// VirtualQuery walks every page of the region it reports: 0.7 ms on the engine's hunk. The last good region is kept.
uintptr_t g_ok_lo = 0, g_ok_hi = 0;
bool readable(const void* p, size_t n) {
    if ((uintptr_t)p >= g_ok_lo && (uintptr_t)p + n <= g_ok_hi) return p != nullptr;
    MEMORY_BASIC_INFORMATION mbi;
    if (!p || !VirtualQuery(p, &mbi, sizeof mbi)) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
    const uintptr_t end = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    if ((uintptr_t)p + n <= end) { g_ok_lo = (uintptr_t)mbi.BaseAddress; g_ok_hi = end; return true; }
    return readable((const void*)end, (uintptr_t)p + n - end);
}

// one triangle's box, in xyz of a 16-byte aligned array (the vector holds floats, 4 to spare)
struct TriBox { __m128 lo, hi; };
std::vector<float> g_tb_mem;
TriBox* tri_boxes(const std::vector<float>& t, size_t* n) {
    *n = t.size() / 9;
    if (g_tb_mem.size() < *n * 8 + 4) g_tb_mem.resize(*n * 8 + 4);
    TriBox* tb = (TriBox*)(((uintptr_t)g_tb_mem.data() + 15) & ~(uintptr_t)15);
    for (size_t i = 0; i < *n; ++i) {
        const float* p = &t[i * 9];
        const __m128 a = _mm_set_ps(0, p[2], p[1], p[0]), b = _mm_set_ps(0, p[5], p[4], p[3]), c = _mm_set_ps(0, p[8], p[7], p[6]);
        tb[i].lo = _mm_min_ps(a, _mm_min_ps(b, c));
        tb[i].hi = _mm_max_ps(a, _mm_max_ps(b, c));
    }
    return tb;
}

struct Part { TriBox* tb; size_t n; Box box; float size; int axis; };

void measure(Part& p) {
    __m128 lo = _mm_set1_ps(1e30f), hi = _mm_set1_ps(-1e30f);
    for (size_t i = 0; i < p.n; ++i) { lo = _mm_min_ps(lo, p.tb[i].lo); hi = _mm_max_ps(hi, p.tb[i].hi); }
    alignas(16) float l[4], h[4];
    _mm_store_ps(l, lo);
    _mm_store_ps(h, hi);
    p.axis = 0;
    for (int k = 0; k < 3; ++k) { p.box.lo[k] = l[k]; p.box.hi[k] = h[k]; if (h[k] - l[k] > h[p.axis] - l[p.axis]) p.axis = k; }
    p.size = h[p.axis] - l[p.axis];
}

// the triangles of a surface in up to `most` boxes: the longest one split at its middle until they are 64 u
void split(const std::vector<float>& t, Item& it, int most) {
    size_t n = 0;
    TriBox* tb = tri_boxes(t, &n);
    Part part[16];
    int parts = 1;
    part[0].tb = tb;
    part[0].n = n;
    measure(part[0]);
    it.all = part[0].box;
    most = std::min(most, 16);
    while (parts < most) {
        int best = -1;
        for (int i = 0; i < parts; ++i)
            if (part[i].n > 1 && part[i].size > 64.0f && (best < 0 || part[i].size > part[best].size)) best = i;
        if (best < 0) break;
        Part &a = part[best], &b = part[parts];
        const float mid2 = a.box.lo[a.axis] + a.box.hi[a.axis];           // twice the middle, against lo + hi of a triangle
        TriBox* m = std::partition(a.tb, a.tb + a.n, [&](const TriBox& q) {
            alignas(16) float c[4];
            _mm_store_ps(c, _mm_add_ps(q.lo, q.hi));
            return c[a.axis] < mid2;
        });
        size_t k = (size_t)(m - a.tb);
        if (k == 0 || k == a.n) k = a.n / 2;
        b.tb = a.tb + k;
        b.n = a.n - k;
        a.n = k;
        measure(a);
        measure(b);
        ++parts;
    }
    it.first = (uint32_t)g_boxes.size();
    it.count = parts > 1 ? (uint32_t)parts : 0;
    for (int i = 0; it.count && i < parts; ++i) g_boxes.push_back(part[i].box);
}

bool world_triangles(const uint8_t* s, std::vector<float>& t) {
    const int nv = at<int>(s, 0x24), ni = at<int>(s, 0x44);
    const float* xyz = at<const float*>(s, 0x40);
    const uint16_t* ix = (const uint16_t*)(s + 0x48);
    t.clear();
    if (nv <= 0 || nv > 65536 || ni < 3 || ni > (1 << 22) || !readable(xyz, (size_t)nv * 12) || !readable(ix, (size_t)ni * 2)) return false;
    for (int i = 0; i + 2 < ni; i += 3)
        for (int c = 0; c < 3; ++c) {
            if (ix[i + c] >= nv) return false;
            t.insert(t.end(), xyz + ix[i + c] * 3, xyz + ix[i + c] * 3 + 3);
        }
    return true;
}

// The surfaces drawn from the GPU keep no vertices in memory: their triangles come from the map file. bsp v59: "IBSP",
// version, 33 x { length, offset }; lump 6 = surfaces { u16 material, lightmap, u32 first vertex, u16 vertices, indices,
// u32 first index }, 7 = vertices (44 bytes, xyz first), 8 = u16 indices, 27 = models (0x30: +0x18 first surface, count).
// The entries of tr.world are in the file's order; every surface is checked against the bounds the engine holds.
struct MapFile {
    std::vector<uint8_t> d;
    const uint8_t *surf = nullptr, *vert = nullptr, *idx = nullptr;
    uint32_t nsurf = 0, nvert = 0, nidx = 0;
};

bool open_map(MapFile& m) {
    char path[96];
    snprintf(path, sizeof path, "maps/mp/%.63s.bsp", (const char*)WORLD_BASENAME);
    if (engine_file_read(path, m.d, 0) < 0 || m.d.size() < 8 + 33 * 8 || memcmp(m.d.data(), "IBSP", 4) != 0 || at<int>(m.d.data(), 4) != 59) return false;
    auto lump = [&](int i, uint32_t unit, uint32_t* n) -> const uint8_t* {
        const uint32_t len = at<uint32_t>(m.d.data(), 8 + i * 8), off = at<uint32_t>(m.d.data(), 12 + i * 8);
        if (off > m.d.size() || len > m.d.size() - off) return nullptr;
        *n = len / unit;
        return m.d.data() + off;
    };
    m.surf = lump(6, 16, &m.nsurf);
    m.vert = lump(7, 44, &m.nvert);
    m.idx = lump(8, 2, &m.nidx);
    return m.surf && m.vert && m.idx;
}

bool file_triangles(const MapFile& m, uint32_t i, const uint8_t* s, std::vector<float>& t) {
    t.clear();
    if (!m.surf || i >= m.nsurf) return false;
    const uint8_t* f = m.surf + i * 16;
    const uint32_t fv = at<uint32_t>(f, 4), nv = at<uint16_t>(f, 8), ni = at<uint16_t>(f, 10), fi = at<uint32_t>(f, 12);
    if (ni < 3 || fv > m.nvert || nv > m.nvert - fv || fi > m.nidx || ni > m.nidx - fi) return false;
    Box b = {{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}};
    t.reserve((size_t)ni * 3);
    for (uint32_t k = 0; k + 2 < ni; k += 3)
        for (int c = 0; c < 3; ++c) {
            const uint32_t v = at<uint16_t>(m.idx, (int)((fi + k + c) * 2));
            if (v >= nv) return false;
            const float* p = (const float*)(m.vert + (size_t)(fv + v) * 44);
            for (int a = 0; a < 3; ++a) { t.push_back(p[a]); b.lo[a] = std::min(b.lo[a], p[a]); b.hi[a] = std::max(b.hi[a], p[a]); }
        }
    for (int a = 0; a < 3; ++a)                               // the same surface: the engine's bounds hold these triangles, closely
        if (std::fabs(b.lo[a] - at<float>(s, 0xc + a * 4)) > 1.5f || std::fabs(b.hi[a] - at<float>(s, 0x18 + a * 4)) > 1.5f) return false;
    return true;
}

bool model_triangles(const uint8_t* sm, const uint8_t* s, std::vector<float>& t) {
    const int ni = at<uint16_t>(s, 0x10), nv = at<uint16_t>(s, 0x12);
    const float* xyz = at<const float*>(s, 0x1c);
    const uint16_t* ix = at<const uint16_t*>(s, 0x20);
    const float *ax = (const float*)(sm + 0x1c), *o = (const float*)(sm + 0x44);
    t.clear();
    if (nv < 3 || ni < 3 || !readable(xyz, (size_t)nv * 12) || !readable(ix, (size_t)ni * 2)) return false;
    static std::vector<float> w;                              // the vertices in the world, once each
    w.resize((size_t)nv * 3);
    for (int i = 0; i < nv; ++i)
        for (int k = 0; k < 3; ++k) w[i * 3 + k] = xyz[i * 3] * ax[k] + xyz[i * 3 + 1] * ax[3 + k] + xyz[i * 3 + 2] * ax[6 + k] + o[k];
    t.resize((size_t)(ni / 3) * 9);
    for (int i = 0; i < ni / 3 * 3; ++i) {
        if (ix[i] >= nv) return false;
        memcpy(&t[i * 3], &w[ix[i] * 3], 12);
    }
    return true;
}

// a wall one cannot see through: sorted opaque, no deformation, and a first stage that covers every pixel (no blend, no
// alpha test, depth written). sides: 1 = its front, 2 = both, 0 = not a wall
int wall_sides(const uint8_t* sh) {
    if (!readable(sh, 0x174) || at<float>(sh, 0x58) != 5.0f || at<int>(sh, 0xac) != 0 || at<int>(sh, 0x150) < 1) return 0;
    const uint8_t* stage = at<const uint8_t*>(sh, 0x154);
    if (!readable(stage, 0x688)) return 0;
    const uint32_t bits = at<uint32_t>(stage, 0x684);
    if ((bits & 0xff) || (bits & 0x70000000) || !(bits & 0x100)) return 0;
    const int cull = at<int>(sh, 0xa8);
    return cull == 0 ? 1 : cull == 2 ? 2 : 0;
}
// vertices moved by the shader (wind, sprites): the boxes get some room
bool deformed(const uint8_t* sh) { return !readable(sh, 0x174) || at<int>(sh, 0xac) != 0; }

void loosen(Item& it, float by) {
    auto grow = [by](Box& b) { for (int k = 0; k < 3; ++k) { b.lo[k] -= by; b.hi[k] += by; } };
    grow(it.all);
    for (uint32_t i = 0; i < it.count; ++i) grow(g_boxes[it.first + i]);
}

void dump(const char* path, const std::vector<uint8_t*>& entries) {
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fwrite((const void*)0x0199d530, 1, 0x260, f);
    std::vector<const uint8_t*> seen;
    for (const uint8_t* e : entries) {
        const uint8_t* sh = at<const uint8_t*>(e, 4);
        if (std::find(seen.begin(), seen.end(), sh) != seen.end()) continue;
        seen.push_back(sh);
        uint8_t b[0x400] = {};
        if (readable(sh, 0x200)) memcpy(b, sh, 0x200);
        fwrite(&sh, 4, 1, f);
        fwrite(b, 1, 0x200, f);
        for (int k = 0; k < 8; ++k) {                         // its stages
            uint8_t s[0x688] = {};
            const uint8_t* p = at<const uint8_t*>(b, 0x154 + k * 4);
            if (k < at<int>(b, 0x150) && readable(p, 0x688)) memcpy(s, p, 0x688);
            fwrite(s, 1, 0x688, f);
        }
    }
    fclose(f);
    logger::logf("occlusion: %zu shaders dumped", seen.size());
}

void node_entries(const uint8_t* n, std::vector<uint8_t*>& out, int depth) {
    const int kids = at<int>(n, 0x24);
    if (kids > 0 && depth < 64) {
        const uint8_t* k = at<const uint8_t*>(n, 0x20);
        for (int i = 0; i < kids; ++i) node_entries(k + i * 0x28, out, depth + 1);
        return;
    }
    uint8_t* e = at<uint8_t*>(n, 0x18);
    for (int i = 0; i < at<int>(n, 0x1c); ++i) out.push_back(e + i * 12);
}

const uint8_t* first_model(const uint8_t* w) {
    const uint8_t* cells = at<const uint8_t*>(w, 0x124);
    for (int i = 0; i < at<int>(w, 0x120); ++i)
        if (const uint8_t* l = at<const uint8_t*>(cells + i * 0x40, 0x38)) return at<const uint8_t*>(l, 0);
    return nullptr;
}

uint32_t slot_hash(const void* a, const void* b) {
    return ((uint32_t)(uintptr_t)a >> 2) * 2654435761u ^ ((uint32_t)(uintptr_t)b >> 2) * 40503u * 65537u;
}

// the triangles of all the static models at their nearest LOD: what makes a map heavy. Below HEAVY_MAP the wall test costs
// more (0.25 ms) than it saves, so cod1x_occlusion 1 leaves the map to the engine's own walk; 2 = tested on every map.
constexpr long HEAVY_MAP = 500000;
long model_triangles_total(const std::vector<uint8_t*>& sms) {
    long n = 0;
    for (const uint8_t* sm : sms) {
        const uint8_t* info = at<const uint8_t*>(sm, 0x98);
        const uint8_t* lod = info && at<int>(info, 4) > 0 ? at<const uint8_t*>(info, 0xc) : nullptr;
        for (int k = 0; lod && k < at<int>(lod, 0); ++k) n += at<uint16_t>(lod + 4 + k * 0x30, 0x10) / 3;
    }
    return n;
}

void build(const uint8_t* w) {
    const long long t0 = now_ticks();
    g_ok_lo = g_ok_hi = 0;
    g_ready = false;
    g_boxes.clear(); g_world.clear(); g_models.clear(); g_msurf.clear(); g_slots.clear();
    if (!g_buf) g_buf = new occl::Buffer();
    g_buf->clear_occluders();
    const int ncells = at<int>(w, 0x120), ngroups = at<int>(w, 0x144);
    const uint8_t* cells = at<const uint8_t*>(w, 0x124);
    const uint8_t* groups = at<const uint8_t*>(w, 0x148);
    std::vector<uint8_t*> entries, sms;
    for (int i = 0; i < ncells; ++i) {
        const uint8_t* c = cells + i * 0x40;
        if (const uint8_t* root = at<const uint8_t*>(c, 0x18)) node_entries(root, entries, 0);
        for (const uint8_t* l = at<const uint8_t*>(c, 0x38); l; l = at<const uint8_t*>(l, 4)) sms.push_back(at<uint8_t*>(l, 0));
    }
    for (int i = 0; i < ngroups; ++i) {
        const uint8_t* g = groups + i * 0x24;
        for (int k = 0; k < at<int>(g, 0x1c); ++k) entries.push_back(at<uint8_t*>(g, 0x18) + k * 12);
    }
    auto uniq = [](std::vector<uint8_t*>& v) { std::sort(v.begin(), v.end()); v.erase(std::unique(v.begin(), v.end()), v.end()); };
    uniq(entries);
    uniq(sms);
    const long heavy = model_triangles_total(sms);
    if (g_mode == 1 && heavy < HEAVY_MAP) {
        logger::logf("occlusion: %s - %zu static models, %ld triangles: a light map, left to the engine (cod1x_occlusion 2 tests it anyway)",
                     (const char*)WORLD_BASENAME, sms.size(), heavy);
        return;
    }
    if (const char* path = getenv("COD1X_OCCL_DUMP")) dump(path, entries);
    std::vector<float> t;
    int odd = 0, solid = 0, from_file = 0;
    MapFile file;
    const bool have_file = open_map(file);
    const long long t1 = now_ticks();
    for (uint8_t* e : entries) {
        const uint8_t* s = at<const uint8_t*>(e, 8);
        Item it = {};
        it.ptr = e;
        const bool ff = have_file && file_triangles(file, (uint32_t)((e - entries[0]) / 12), s, t);
        from_file += ff;
        if (ff || (at<int>(s, 0) >= 0x18 && at<int>(s, 0) <= 0x1c && world_triangles(s, t))) {
            split(t, it, 12);
            const uint8_t* sh = at<const uint8_t*>(e, 4);
            if (deformed(sh)) loosen(it, 64.0f);
            if (const int sides = wall_sides(sh)) {
                ++solid;
                for (size_t i = 0; i < t.size(); i += 9) {
                    const float* p = &t[i];
                    const float a[3] = {p[3] - p[0], p[4] - p[1], p[5] - p[2]}, b[3] = {p[6] - p[0], p[7] - p[1], p[8] - p[2]};
                    const float n[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
                    if (n[0] * n[0] + n[1] * n[1] + n[2] * n[2] > 400.0f * 400.0f) {
                        g_buf->add_triangle(p, p + 3, p + 6);
                        if (sides == 2) g_buf->add_triangle(p, p + 6, p + 3);
                    }
                }
            }
        } else {
            ++odd;                                            // no triangles to read: its own box, never an occluder
            memcpy(&it.all, s + 0xc, sizeof it.all);
        }
        g_world.push_back(it);
    }
    g_buf->finish_occluders();
    std::vector<uint8_t>().swap(file.d);
    const long long t2 = now_ticks();
    int unread = 0;
    for (uint8_t* sm : sms) {
        g_models.push_back({sm});
        const uint8_t* info = at<const uint8_t*>(sm, 0x98);
        if (!info) continue;
        for (int l = 0; l < at<int>(info, 4); ++l) {
            uint8_t* lod = at<uint8_t*>(info, 0xc + l * 4);
            for (int k = 0; lod && k < at<int>(lod, 0); ++k) {
                Item it = {};
                it.ptr = lod + 4 + k * 0x30;
                if (!model_triangles(sm, it.ptr, t)) { ++unread; continue; }     // not in the table = drawn
                split(t, it, 12);
                if (deformed(at<const uint8_t*>(it.ptr, 8))) loosen(it, 64.0f);
                g_msurf.push_back({it});
                // remember whose surface it is until the table is made
                g_slots.push_back({sm, it.ptr, (uint32_t)g_msurf.size() - 1});
            }
        }
    }
    std::vector<Slot> pairs;
    pairs.swap(g_slots);
    uint32_t size = 1024;
    while (size < pairs.size() * 2) size *= 2;
    g_slots.assign(size, Slot{nullptr, nullptr, 0});
    g_slot_mask = size - 1;
    for (const Slot& p : pairs) {
        uint32_t h = slot_hash(p.sm, p.surf) & g_slot_mask;
        while (g_slots[h].sm) h = (h + 1) & g_slot_mask;
        g_slots[h] = p;
    }
    // the model boxes the engine tests, against the ones computed here: a wrong axis or layout would show at once
    float worst = 0.0f;
    for (const Slot& p : pairs) {
        const Item& it = g_msurf[p.item];
        for (int k = 0; k < 3; ++k) {
            if (deformed(at<const uint8_t*>(p.surf, 8))) break;
            worst = std::max(worst, at<float>(p.sm, 0x9c + k * 4) - it.all.lo[k]);
            worst = std::max(worst, it.all.hi[k] - at<float>(p.sm, 0xa8 + k * 4));
        }
    }
    g_ready = g_buf->occluder_count() >= 32 && !g_world.empty() && worst < 64.0f;
    logger::logf("occlusion: %s - %zu world surfaces (%d from the map file, %d opaque, %d without readable triangles), %zu wall triangles; %zu static models of %ld triangles, "
                 "%zu surfaces (%d not readable: always drawn), %zu boxes, %.1f u outside the models' own boxes at worst; %.0f ms (file %.0f, world %.0f, models %.0f) -> %s",
                 (const char*)WORLD_BASENAME, g_world.size(), from_file, solid, odd, g_buf->occluder_count(), g_models.size(), heavy, g_msurf.size(), unread,
                 g_boxes.size(), worst, (double)(now_ticks() - t0) * g_ms, (double)(t1 - t0) * g_ms, (double)(t2 - t1) * g_ms, (double)(now_ticks() - t2) * g_ms, g_ready ? "on" : "off for this map");
}

inline bool item_visible(const Item& it) {
    if (!g_buf->box_visible(it.all.lo, it.all.hi)) return false;
    if (!it.count) return true;
    const Box* b = &g_boxes[it.first];
    for (uint32_t i = 0; i < it.count; ++i)
        if (g_buf->box_visible(b[i].lo, b[i].hi)) return true;
    return false;
}

inline bool beyond(const float* plane, const Box& b) {      // the whole box behind the far plane
    float d = -plane[3];
    for (int k = 0; k < 3; ++k) d += plane[k] * (plane[k] > 0.0f ? b.hi[k] : b.lo[k]);
    return d < 0.0f;
}

// every entity the engine found in the frustum is drawn, wherever it stands: a player is never tested against the walls
long show_entities(const uint8_t* w) {
    const uint8_t* cv = rd<const uint8_t*>(CV_ENTITIES);
    if (cv && !at<int>(cv, 0x20)) return 0;
    long n = 0;
    const uint8_t* cells = at<const uint8_t*>(w, 0x124);
    for (int i = 0; i < at<int>(w, 0x120); ++i)
        for (const uint8_t* l = at<const uint8_t*>(cells + i * 0x40, 0x3c); l; l = at<const uint8_t*>(l, 0x1c)) {
            int* hidden = (int*)(at<uint8_t*>(l, 0) + 0x2b4);
            if (*hidden) { *hidden = 0; ++n; }
        }
    return n;
}

void add_world_surface(uint8_t* entry, int dlights) {
    __asm__ volatile(
        "pushl %1\n\t"
        "call *_cod1x_occl_add_surface\n\t"
        "addl $4, %%esp\n\t"
        : "+a"(dlights) : "r"(entry) : "ecx", "edx", "memory", "cc", "st");
}

// in place of the walk of the cells
void __cdecl walk(void* cell, void* portal, void* frustum, int nplanes, int dlights) {
    const Walk_t engine = (Walk_t)VA_WALK;
    const uint8_t* w = rd<const uint8_t*>(WORLD_PTR);
    cod1x_occl_live = 0;
    if (g_mode == 0 || !w || rd<int>(VIEW_ISPORTAL)) { engine(cell, portal, frustum, nplanes, dlights); return; }
    const int fc = rd<int>(FRAMECOUNT);
    Key k = {};
    k.world = w; k.cells = at<const void*>(w, 0x124); k.models = first_model(w); k.mode = g_mode;
    strncpy(k.name, (const char*)WORLD_BASENAME, sizeof k.name - 1);
    if (memcmp(&k, &g_key, sizeof k) != 0 || fc < g_last_fc) { g_key = k; build(w); }
    g_last_fc = fc;
    if (!g_ready) { engine(cell, portal, frustum, nplanes, dlights); return; }

    const long long t0 = now_ticks();
    g_n_ents = g_n_ents + show_entities(w);
    occl::View v;
    const float* ax = (const float*)VIEW_AXIS;
    memcpy(v.eye, (const void*)VIEW_ORIGIN, 12);
    for (int i = 0; i < 3; ++i) { v.fwd[i] = ax[i]; v.right[i] = -ax[3 + i]; v.up[i] = ax[6 + i]; }
    const float d2r = 3.14159265f / 360.0f;
    v.sx = 1.0f / std::tan(rd<float>(VIEW_FOVX) * d2r);
    v.sy = 1.0f / std::tan(rd<float>(VIEW_FOVY) * d2r);
    g_buf->render(v);
    const long long t1 = now_ticks();
    const float* far_plane = rd<const float*>(FAR_PLANE_PTR);
    long nw = 0;
    for (const Item& it : g_world) {
        if (at<int>(it.ptr, 0) == fc || (far_plane && beyond(far_plane, it.all)) || !item_visible(it)) continue;
        add_world_surface(it.ptr, dlights);
        ++nw;
    }
    long nm = 0;
    const uint8_t* draw = rd<const uint8_t*>(CV_DRAWSMODELS);
    if (!draw || at<int>(draw, 0x20)) {
        for (const Model& m : g_models) {
            const Box& b = *(const Box*)(m.sm + 0x9c);
            if (at<int>(m.sm, 0xb4) == fc || (far_plane && beyond(far_plane, b)) || !g_buf->box_visible(b.lo, b.hi)) continue;
            if (!cod1x_zvis_keep(m.sm)) continue;
            *(int*)(m.sm + 0xb4) = fc;
            ((AddEntity_t)VA_ADD_ENTITY)(m.sm, m.sm);
            ++nm;
        }
        cod1x_occl_live = 1;
    }
    const long long t2 = now_ticks();
    g_n_frames = g_n_frames + 1; g_n_world = g_n_world + nw; g_n_world_in = g_n_world_in + (long)g_world.size(); g_n_models = g_n_models + nm;
    g_t_render = g_t_render + (t1 - t0); g_t_walk = g_t_walk + (t2 - t1);
}

}  // namespace

// 1 = drawn, 0 = the walls hide this surface of the static model from the eye
extern "C" int __cdecl cod1x_occl_keep_surface(const uint8_t* sm, const uint8_t* surf) {
    uint32_t h = slot_hash(sm, surf) & g_slot_mask;
    g_n_surf_in = g_n_surf_in + 1;
    while (g_slots[h].sm) {
        if (g_slots[h].sm == sm && g_slots[h].surf == surf) {
            if (item_visible(g_msurf[g_slots[h].item])) break;
            return 0;
        }
        h = (h + 1) & g_slot_mask;
    }
    g_n_surf = g_n_surf + 1;
    return 1;
}

namespace {

// top of the surface loop; eax, ecx, edx are free there
__attribute__((naked)) void surf_loop_hook() {
    __asm__ volatile(
        "cmpl $0, _cod1x_occl_live\n\t"
        "je 1f\n\t"
        "leal -0xc(%%edi), %%eax\n\t"
        "pushl %%eax\n\t"
        "pushl 0x2b0(%%esi)\n\t"
        "call _cod1x_occl_keep_surface\n\t"
        "addl $8, %%esp\n\t"
        "testl %%eax, %%eax\n\t"
        "jnz 1f\n\t"
        "jmp *_cod1x_occl_surf_next\n\t"
        "1:\n\t"
        "movl 0x2b0(%%esi), %%eax\n\t"
        "jmp *_cod1x_occl_surf_resume\n\t"
        : : : "memory");
}

bool write_code(uintptr_t at_va, const uint8_t* b, size_t n) {
    DWORD old = 0;
    if (!VirtualProtect((void*)at_va, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy((void*)at_va, b, n);
    VirtualProtect((void*)at_va, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void*)at_va, n);
    return true;
}

}  // namespace

void occlusion_install() {
    if (g_installed) return;
    if ((uintptr_t)GetModuleHandleA(NULL) != 0x400000) return;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_ms = 1000.0 / (double)f.QuadPart;
    const uint8_t* call = (const uint8_t*)VA_WALK_CALL;
    int32_t rel;
    memcpy(&rel, call + 1, 4);
    if (call[0] != 0xE8 || VA_WALK_CALL + 5 + rel != VA_WALK || memcmp((const void*)VA_SURF_LOOP, LOOP_BYTES, 6) != 0) {
        logger::logf("occlusion: 0x%08x / 0x%08x are not 1.5's code - not installed", (unsigned)VA_WALK_CALL, (unsigned)VA_SURF_LOOP);
        return;
    }
    uint8_t jmp[6] = {0xE9, 0, 0, 0, 0, 0x90};
    rel = (int32_t)((uintptr_t)&surf_loop_hook - (VA_SURF_LOOP + 5));
    memcpy(jmp + 1, &rel, 4);
    uint8_t cal[5] = {0xE8, 0, 0, 0, 0};
    rel = (int32_t)((uintptr_t)&walk - (VA_WALK_CALL + 5));
    memcpy(cal + 1, &rel, 4);
    if (!write_code(VA_SURF_LOOP, jmp, 6) || !write_code(VA_WALK_CALL, cal, 5)) return;
    g_installed = true;
    logger::logf("occlusion: the walk of the visible cells (0x%08x) and the static-model surfaces (0x%08x) go through the wall test "
                 "(cod1x_occlusion)", (unsigned)VA_WALK_CALL, (unsigned)VA_SURF_LOOP);
}

void occlusion_frame() {
    if (!g_installed) return;
    if (!g_cv) g_cv = ((CvarGet_t)CVAR_GET)("cod1x_occlusion", "1", 0);      // not archived: the default can still change
    if (!g_cv) return;
    const int v = at<int>(g_cv, 0x20);
    if (v != g_mode) logger::logf("occlusion: cod1x_occlusion %d", v);
    g_mode = v;
    if (!v) cod1x_occl_live = 0;
}

void occlusion_tick() {
    if (!g_installed) return;
    const ULONGLONG now = GetTickCount64();
    if (g_last_log && now - g_last_log < 10000) return;
    static long long rep[8];
    const long long cur[8] = {g_n_frames, g_n_world, g_n_models, g_n_surf, g_n_surf_in, g_t_render, g_t_walk, g_n_ents};
    long long d[8];
    for (int i = 0; i < 8; ++i) { d[i] = cur[i] - rep[i]; rep[i] = cur[i]; }
    if (g_last_log && d[0] > 0) {
        const double n = (double)d[0];
        logger::logf("occlusion: last 10 s - %lld frames; per frame %.0f of %zu world surfaces, %.0f of %zu models, %.0f of their %.0f surfaces "
                     "drawn, %.1f entities; walls %.3f ms, tests %.3f ms", d[0], d[1] / n, g_world.size(), d[2] / n, g_models.size(), d[3] / n, d[4] / n, d[7] / n,
                     d[5] / n * g_ms, d[6] / n * g_ms);
    }
    g_last_log = now;
}

}  // namespace patches
