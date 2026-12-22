// occl_core.cpp - see occl_core.h
#include "performance/occl_core.h"

#include <emmintrin.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace occl {
namespace {

constexpr float NEAR_W = 4.0f;          // the engine's near plane is 4 u or closer to the eye; nothing nearer occludes
#ifndef OCCL_MINPX
#define OCCL_MINPX 12.0f
#endif
constexpr float MIN_PIXELS = OCCL_MINPX;      // a triangle smaller than this on the buffer is not worth drawing
constexpr int CLUSTER_QUADS = 16;       // 64 triangles

inline void* aligned(size_t bytes, void** mem) {
    *mem = malloc(bytes + 64);
    return *mem ? (void*)(((uintptr_t)*mem + 63) & ~(uintptr_t)63) : nullptr;
}

inline uint32_t spread(uint32_t v) {    // 10 bits -> every third bit
    v &= 0x3ff;
    v = (v | (v << 16)) & 0x030000ff;
    v = (v | (v << 8)) & 0x0300f00f;
    v = (v | (v << 4)) & 0x030c30c3;
    v = (v | (v << 2)) & 0x09249249;
    return v;
}

}  // namespace

struct Buffer::Quad {
    float v[3][3][4];                   // [corner][axis][lane]
    float n[3][4], d[4];                // cross(b - a, c - a) and its plane distance: n.eye < d = the front side
    float c[3][4], r2[4];               // centroid, squared radius around it
};

Buffer::Buffer() {
    z_ = (float*)aligned((W * H + TW * TH + 32) * sizeof(float), &z_mem_);
    if (z_) memset(z_, 0, (W * H + TW * TH + 32) * sizeof(float));
    tile_ = z_ ? z_ + W * H + 16 : nullptr;
}

Buffer::~Buffer() {
    free(z_mem_);
    free(quads_mem_);
}

void Buffer::clear_occluders() {
    raw_.clear();
    clusters_.clear();
    free(quads_mem_);
    quads_mem_ = nullptr;
    quads_ = nullptr;
    ntri_ = 0;
}

void Buffer::add_triangle(const float* a, const float* b, const float* c) {
    raw_.insert(raw_.end(), a, a + 3);
    raw_.insert(raw_.end(), b, b + 3);
    raw_.insert(raw_.end(), c, c + 3);
}

void Buffer::finish_occluders() {
    ntri_ = raw_.size() / 9;
    if (!ntri_) return;
    // order: big / small apart, then where they stand and which way they face, so that a cluster is small and the
    // triangles of a quad are mostly accepted or refused together
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (size_t i = 0; i < raw_.size(); ++i) {
        lo[i % 3] = std::min(lo[i % 3], raw_[i]);
        hi[i % 3] = std::max(hi[i % 3], raw_[i]);
    }
    std::vector<std::pair<uint64_t, uint32_t>> order(ntri_);
    for (size_t t = 0; t < ntri_; ++t) {
        const float* p = &raw_[t * 9];
        uint32_t q[3];
        float ext = 0.0f;
        for (int k = 0; k < 3; ++k) {
            const float m = (p[k] + p[3 + k] + p[6 + k]) / 3.0f, range = std::max(1.0f, hi[k] - lo[k]);
            q[k] = (uint32_t)std::min(1023.0f, std::max(0.0f, (m - lo[k]) / range * 1023.0f));
            ext = std::max(ext, std::max(p[k], std::max(p[3 + k], p[6 + k])) - std::min(p[k], std::min(p[3 + k], p[6 + k])));
        }
        const float e1[3] = {p[3] - p[0], p[4] - p[1], p[5] - p[2]}, e2[3] = {p[6] - p[0], p[7] - p[1], p[8] - p[2]};
        const float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
        int ax = 0;
        for (int k = 1; k < 3; ++k) if (std::fabs(n[k]) > std::fabs(n[ax])) ax = k;
        const uint64_t face = (uint64_t)(ax * 2 + (n[ax] < 0.0f ? 1 : 0));
        const uint64_t morton = spread(q[0]) | (spread(q[1]) << 1) | (spread(q[2]) << 2);
        const uint64_t big = ext > 512.0f ? 0 : 1;
        // ~256 u cells first, then the side it faces, then the position inside the cell
        order[t] = {(big << 40) | ((morton >> 15) << 20) | (face << 16) | ((morton >> 0) & 0x7fff), (uint32_t)t};
    }
    std::sort(order.begin(), order.end());
    const size_t nq = (ntri_ + 3) / 4;
    quads_ = (Quad*)aligned(nq * sizeof(Quad), &quads_mem_);
    if (!quads_) { ntri_ = 0; return; }
    memset((void*)quads_, 0, nq * sizeof(Quad));
    for (size_t i = 0; i < nq * 4; ++i) {
        Quad& q = quads_[i / 4];
        const int l = (int)(i & 3);
        if (i >= ntri_) { q.d[l] = -1e30f; continue; }        // never on its front side
        const float* p = &raw_[order[i].second * 9];
        const float e1[3] = {p[3] - p[0], p[4] - p[1], p[5] - p[2]}, e2[3] = {p[6] - p[0], p[7] - p[1], p[8] - p[2]};
        const float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
        float r2 = 0.0f;
        for (int k = 0; k < 3; ++k) {
            for (int c = 0; c < 3; ++c) q.v[c][k][l] = p[c * 3 + k];
            q.n[k][l] = n[k];
            q.c[k][l] = (p[k] + p[3 + k] + p[6 + k]) / 3.0f;
        }
        q.d[l] = n[0] * p[0] + n[1] * p[1] + n[2] * p[2];
        for (int c = 0; c < 3; ++c) {
            float s = 0.0f;
            for (int k = 0; k < 3; ++k) { const float d = p[c * 3 + k] - q.c[k][l]; s += d * d; }
            r2 = std::max(r2, s);
        }
        q.r2[l] = r2;
    }
    clusters_.clear();
    for (size_t f = 0; f < nq; f += CLUSTER_QUADS) {
        Cluster c;
        c.first = (int)f;
        c.count = (int)std::min((size_t)CLUSTER_QUADS, nq - f);
        for (int k = 0; k < 3; ++k) {
            float a = 1e30f, b = -1e30f;
            for (size_t i = f * 4; i < std::min(ntri_, (f + c.count) * 4); ++i)
                for (int j = 0; j < 3; ++j) { const float x = quads_[i / 4].v[j][k][i & 3]; a = std::min(a, x); b = std::max(b, x); }
            c.c[k] = (a + b) * 0.5f;
            c.e[k] = (b - a) * 0.5f;
        }
        clusters_.push_back(c);
    }
    std::vector<float>().swap(raw_);
}

// one projected triangle (buffer pixels, 1/w linear on the screen): every pixel whose centre is inside keeps the
// nearest wall, each wall counted at the farthest depth it has inside the pixel
void Buffer::raster(const float* x, const float* y, const float* iw) {
    int a = 0, b = 1, c = 2;
    if (y[b] < y[a]) std::swap(a, b);
    if (y[c] < y[b]) { std::swap(b, c); if (y[b] < y[a]) std::swap(a, b); }
    const int y0 = (int)(std::max(y[a], 0.0f) + 0.5f), y1 = (int)(std::min(std::max(y[c], 0.0f), (float)H) + 0.5f) - 1;
    if (y0 > y1 || y0 >= H) return;
    const float x1 = x[1] - x[0], ya = y[1] - y[0], x2 = x[2] - x[0], yb = y[2] - y[0];
    const float det = x1 * yb - x2 * ya;
    if (std::fabs(det) < 1e-3f) return;
    const float z1 = iw[1] - iw[0], z2 = iw[2] - iw[0], inv = 1.0f / det;
    const float dzx = (z1 * yb - z2 * ya) * inv, dzy = (x1 * z2 - x2 * z1) * inv;
    const float slack = (std::fabs(dzx) + std::fabs(dzy)) * 0.5f;
    const float sac = (x[c] - x[a]) / (y[c] - y[a]);
    const float sab = y[b] > y[a] ? (x[b] - x[a]) / (y[b] - y[a]) : 0.0f;
    const float sbc = y[c] > y[b] ? (x[c] - x[b]) / (y[c] - y[b]) : 0.0f;
    const __m128 step = _mm_mul_ps(_mm_set1_ps(dzx), _mm_set_ps(3, 2, 1, 0)), step4 = _mm_set1_ps(dzx * 4.0f);
    // rows above / below the middle corner: the long edge on one side, one short edge on the other
    const bool long_left = (x[b] - (x[a] + (y[b] - y[a]) * sac)) > 0.0f;
    const float dz_row = dzy, zbase = iw[0] - slack + (0.5f - x[0]) * dzx;
    int py = y0;
    for (int half = 0; half < 2; ++half) {
        const int yend = half ? y1 : std::min(y1, (int)std::min(std::max(y[b] + 0.5f, 0.0f), (float)H + 1.0f) - 1);
        if (py > yend) continue;
        const float yc = (float)py + 0.5f;
        float xlong = x[a] + (yc - y[a]) * sac, xshort = half ? x[b] + (yc - y[b]) * sbc : x[a] + (yc - y[a]) * sab;
        const float dshort = half ? sbc : sab;
        float zr = zbase + (yc - y[0]) * dz_row;
        float* row = z_ + py * W;
        for (; py <= yend; ++py, row += W, xlong += sac, xshort += dshort, zr += dz_row) {
            const float l = long_left ? xlong : xshort, r = long_left ? xshort : xlong;
            int i = l <= 0.0f ? 0 : l >= (float)W ? W : (int)(l + 0.5f);        // first centre past l
            const int e = (r >= (float)W ? W : r <= 0.0f ? 0 : (int)(r + 0.5f)) - 1;   // last centre before r
            if (i > e) continue;
            __m128 z = _mm_add_ps(_mm_set1_ps(zr + (float)i * dzx), step);
            for (; i + 3 <= e; i += 4) {
                _mm_storeu_ps(row + i, _mm_max_ps(_mm_loadu_ps(row + i), z));
                z = _mm_add_ps(z, step4);
            }
            for (; i <= e; ++i) {
                _mm_store_ss(row + i, _mm_max_ss(_mm_load_ss(row + i), z));
                z = _mm_shuffle_ps(z, z, 0x39);
            }
        }
    }
}

void Buffer::raster_clipped(const float* v) {
    float out[4][3];
    int n = 0;
    for (int i = 0; i < 3; ++i) {
        const float *a = v + i * 3, *b = v + ((i + 1) % 3) * 3;
        const float da = a[2] - NEAR_W, db = b[2] - NEAR_W;
        if (da >= 0.0f) { memcpy(out[n], a, 12); ++n; }
        if ((da >= 0.0f) != (db >= 0.0f)) {
            const float s = da / (da - db);
            for (int k = 0; k < 3; ++k) out[n][k] = a[k] + (b[k] - a[k]) * s;
            out[n][2] = NEAR_W;
            ++n;
        }
    }
    if (n < 3) return;
    float x[4], y[4], w[4];
    for (int i = 0; i < n; ++i) {
        w[i] = 1.0f / out[i][2];
        x[i] = out[i][0] * w[i];
        y[i] = out[i][1] * w[i];
    }
    for (int i = 1; i + 1 < n; ++i) {
        const float tx[3] = {x[0], x[i], x[i + 1]}, ty[3] = {y[0], y[i], y[i + 1]}, tw[3] = {w[0], w[i], w[i + 1]};
        raster(tx, ty, tw);
    }
}

void Buffer::render(const View& v) {
    v_ = v;
    st_ = Stats{};
    if (!z_) return;
    // clip rows already in pixels: px = cx / w, py = cy / w
    const float hx = 0.5f * W, hy = 0.5f * H;
    for (int k = 0; k < 3; ++k) {
        m_[2][k] = v.fwd[k];
        m_[0][k] = v.right[k] * v.sx * hx + v.fwd[k] * hx;
        m_[1][k] = -v.up[k] * v.sy * hy + v.fwd[k] * hy;
    }
    for (int r = 0; r < 3; ++r) m_[r][3] = -(m_[r][0] * v.eye[0] + m_[r][1] * v.eye[1] + m_[r][2] * v.eye[2]);
    {
        const __m128 zero = _mm_setzero_ps();
        for (int i = 0; i < W * H; i += 8) { _mm_store_ps(z_ + i, zero); _mm_store_ps(z_ + i + 4, zero); }
    }
    // the four side planes + near, for the clusters: inside = n.p + d >= 0
    float pl[5][4];
    for (int k = 0; k < 4; ++k) {
        pl[0][k] = m_[0][k];
        pl[1][k] = W * m_[2][k] - m_[0][k];
        pl[2][k] = m_[1][k];
        pl[3][k] = H * m_[2][k] - m_[1][k];
        pl[4][k] = m_[2][k];
    }
    pl[4][3] -= NEAR_W;
    __m128 m[3][4];
    for (int r = 0; r < 3; ++r) for (int k = 0; k < 4; ++k) m[r][k] = _mm_set1_ps(m_[r][k]);
    const __m128 ex = _mm_set1_ps(v.eye[0]), ey = _mm_set1_ps(v.eye[1]), ez = _mm_set1_ps(v.eye[2]);
    // projected area in pixels = |n.(eye - a)| / 2 / dist^3 x sx x sy x W x H / 4; compared squared
    const float area_k = v.sx * v.sy * W * H * 0.125f / MIN_PIXELS;
    const __m128 ak = _mm_set1_ps(area_k * area_k);
    const __m128 zero = _mm_setzero_ps(), nearw = _mm_set1_ps(NEAR_W), fw = _mm_set1_ps((float)W), fh = _mm_set1_ps((float)H);
    const __m128 one = _mm_set1_ps(1.0f), four = _mm_set1_ps(4.0f);
    // nearest first: once the first walls are in, the clusters behind them are skipped whole
    order_.clear();
    for (size_t i = 0; i < clusters_.size(); ++i) {
        const Cluster& c = clusters_[i];
        bool out = false;
        for (int p = 0; p < 5 && !out; ++p) {
            const float d = pl[p][0] * c.c[0] + pl[p][1] * c.c[1] + pl[p][2] * c.c[2] + pl[p][3];
            const float r = std::fabs(pl[p][0]) * c.e[0] + std::fabs(pl[p][1]) * c.e[1] + std::fabs(pl[p][2]) * c.e[2];
            out = d < -r;
        }
        if (out) continue;
        float d2 = 0.0f;
        for (int k = 0; k < 3; ++k) { const float d = std::max(0.0f, std::fabs(v.eye[k] - c.c[k]) - c.e[k]); d2 += d * d; }
        order_.push_back({d2, (int)i});
    }
    std::sort(order_.begin(), order_.end());
    st_.clusters = (int)order_.size();
    int until_tiles = 24;
    bool have_tiles = false;
    for (const auto& o : order_) {
        const Cluster& c = clusters_[o.second];
        if (until_tiles == 0) { tiles(); have_tiles = true; until_tiles = 48; }
        if (have_tiles) {
            const float lo[3] = {c.c[0] - c.e[0], c.c[1] - c.e[1], c.c[2] - c.e[2]}, hi[3] = {c.c[0] + c.e[0], c.c[1] + c.e[1], c.c[2] + c.e[2]};
            if (!box_visible(lo, hi)) { ++st_.hidden; continue; }
        }
        --until_tiles;
        for (int qi = c.first; qi < c.first + c.count; ++qi) {
            const Quad& q = quads_[qi];
            const __m128 ne = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_load_ps(q.n[0]), ex), _mm_mul_ps(_mm_load_ps(q.n[1]), ey)),
                                         _mm_mul_ps(_mm_load_ps(q.n[2]), ez));
            const __m128 s = _mm_sub_ps(_mm_load_ps(q.d), ne);                 // > 0 = seen from its front
            __m128 ok = _mm_cmpgt_ps(s, zero);
            if (!_mm_movemask_ps(ok)) continue;
            const __m128 dx = _mm_sub_ps(ex, _mm_load_ps(q.c[0])), dy = _mm_sub_ps(ey, _mm_load_ps(q.c[1])), dz = _mm_sub_ps(ez, _mm_load_ps(q.c[2]));
            const __m128 d2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(dx, dx), _mm_mul_ps(dy, dy)), _mm_mul_ps(dz, dz));
            const __m128 big = _mm_cmpgt_ps(_mm_mul_ps(_mm_mul_ps(s, s), ak), _mm_mul_ps(d2, _mm_mul_ps(d2, d2)));
            const __m128 close = _mm_cmplt_ps(d2, _mm_mul_ps(four, _mm_load_ps(q.r2)));   // the formula needs a small triangle
            ok = _mm_and_ps(ok, _mm_or_ps(big, close));
            if (!_mm_movemask_ps(ok)) continue;
            __m128 cx[3], cy[3], cw[3];
            for (int k = 0; k < 3; ++k) {
                const __m128 px = _mm_load_ps(q.v[k][0]), py = _mm_load_ps(q.v[k][1]), pz = _mm_load_ps(q.v[k][2]);
                auto row = [&](int r) {
                    return _mm_add_ps(_mm_add_ps(_mm_mul_ps(m[r][0], px), _mm_mul_ps(m[r][1], py)), _mm_add_ps(_mm_mul_ps(m[r][2], pz), m[r][3]));
                };
                cx[k] = row(0); cy[k] = row(1); cw[k] = row(2);
            }
            // off screen: the three corners outside one plane
            auto all3 = [&](__m128 a, __m128 b, __m128 d) { return _mm_and_ps(a, _mm_and_ps(b, d)); };
            __m128 off = all3(_mm_cmplt_ps(cw[0], nearw), _mm_cmplt_ps(cw[1], nearw), _mm_cmplt_ps(cw[2], nearw));
            off = _mm_or_ps(off, all3(_mm_cmplt_ps(cx[0], zero), _mm_cmplt_ps(cx[1], zero), _mm_cmplt_ps(cx[2], zero)));
            off = _mm_or_ps(off, all3(_mm_cmplt_ps(cy[0], zero), _mm_cmplt_ps(cy[1], zero), _mm_cmplt_ps(cy[2], zero)));
            off = _mm_or_ps(off, all3(_mm_cmpgt_ps(cx[0], _mm_mul_ps(fw, cw[0])), _mm_cmpgt_ps(cx[1], _mm_mul_ps(fw, cw[1])), _mm_cmpgt_ps(cx[2], _mm_mul_ps(fw, cw[2]))));
            off = _mm_or_ps(off, all3(_mm_cmpgt_ps(cy[0], _mm_mul_ps(fh, cw[0])), _mm_cmpgt_ps(cy[1], _mm_mul_ps(fh, cw[1])), _mm_cmpgt_ps(cy[2], _mm_mul_ps(fh, cw[2]))));
            const int mask = _mm_movemask_ps(_mm_andnot_ps(off, ok));
            if (!mask) continue;
            const int front = _mm_movemask_ps(all3(_mm_cmpge_ps(cw[0], nearw), _mm_cmpge_ps(cw[1], nearw), _mm_cmpge_ps(cw[2], nearw)));
            alignas(16) float X[3][4], Y[3][4], Z[3][4];
            if (mask & front) {
                for (int k = 0; k < 3; ++k) {
                    const __m128 iw = _mm_div_ps(one, cw[k]);
                    _mm_store_ps(Z[k], iw);
                    _mm_store_ps(X[k], _mm_mul_ps(cx[k], iw));
                    _mm_store_ps(Y[k], _mm_mul_ps(cy[k], iw));
                }
                for (int l = 0; l < 4; ++l) {
                    if (!((mask & front) >> l & 1)) continue;
                    const float tx[3] = {X[0][l], X[1][l], X[2][l]}, ty[3] = {Y[0][l], Y[1][l], Y[2][l]}, tz[3] = {Z[0][l], Z[1][l], Z[2][l]};
                    raster(tx, ty, tz);
                    ++st_.drawn;
                }
            }
            if (mask & ~front) {
                for (int k = 0; k < 3; ++k) { _mm_store_ps(X[k], cx[k]); _mm_store_ps(Y[k], cy[k]); _mm_store_ps(Z[k], cw[k]); }
                for (int l = 0; l < 4; ++l) {
                    if (!((mask & ~front) >> l & 1)) continue;
                    const float t[9] = {X[0][l], Y[0][l], Z[0][l], X[1][l], Y[1][l], Z[1][l], X[2][l], Y[2][l], Z[2][l]};
                    raster_clipped(t);
                    ++st_.clipped;
                }
            }
        }
    }
    tiles();
}

void Buffer::tiles() {
    for (int ty = 0; ty < TH; ++ty) {
        const float* p = z_ + ty * 8 * W;
        for (int tx = 0; tx < TW; ++tx, p += 8) {
            __m128 a = _mm_min_ps(_mm_load_ps(p), _mm_load_ps(p + 4));
            for (int r = 1; r < 8; ++r) a = _mm_min_ps(a, _mm_min_ps(_mm_load_ps(p + r * W), _mm_load_ps(p + r * W + 4)));
            a = _mm_min_ps(a, _mm_movehl_ps(a, a));
            a = _mm_min_ss(a, _mm_shuffle_ps(a, a, 1));
            _mm_store_ss(&tile_[ty * TW + tx], a);
        }
    }
}

bool Buffer::box_visible(const float* lo, const float* hi) const {
    if (!z_) return true;
    const __m128 bx = _mm_set_ps(hi[0], lo[0], hi[0], lo[0]), by = _mm_set_ps(hi[1], hi[1], lo[1], lo[1]);
    __m128 r[3][2];
    for (int k = 0; k < 3; ++k) {
        const __m128 xy = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(m_[k][0]), bx), _mm_mul_ps(_mm_set1_ps(m_[k][1]), by)), _mm_set1_ps(m_[k][3]));
        r[k][0] = _mm_add_ps(xy, _mm_set1_ps(m_[k][2] * lo[2]));
        r[k][1] = _mm_add_ps(xy, _mm_set1_ps(m_[k][2] * hi[2]));
    }
    const __m128 zero = _mm_setzero_ps(), fw = _mm_set1_ps((float)W), fh = _mm_set1_ps((float)H), nw = _mm_set1_ps(NEAR_W);
    auto all = [&](__m128 a, __m128 b) { return _mm_movemask_ps(_mm_and_ps(a, b)) == 15; };
    // off screen, exact planes (one plane with the 8 corners outside)
    if (all(_mm_cmplt_ps(r[2][0], zero), _mm_cmplt_ps(r[2][1], zero)) ||
        all(_mm_cmplt_ps(r[0][0], zero), _mm_cmplt_ps(r[0][1], zero)) || all(_mm_cmplt_ps(r[1][0], zero), _mm_cmplt_ps(r[1][1], zero)) ||
        all(_mm_cmpgt_ps(r[0][0], _mm_mul_ps(fw, r[2][0])), _mm_cmpgt_ps(r[0][1], _mm_mul_ps(fw, r[2][1]))) ||
        all(_mm_cmpgt_ps(r[1][0], _mm_mul_ps(fh, r[2][0])), _mm_cmpgt_ps(r[1][1], _mm_mul_ps(fh, r[2][1])))) return false;
    if (_mm_movemask_ps(_mm_or_ps(_mm_cmplt_ps(r[2][0], nw), _mm_cmplt_ps(r[2][1], nw)))) return true;   // around the eye
    const __m128 one = _mm_set1_ps(1.0f), i0 = _mm_div_ps(one, r[2][0]), i1 = _mm_div_ps(one, r[2][1]);
    const __m128 x0 = _mm_mul_ps(r[0][0], i0), x1 = _mm_mul_ps(r[0][1], i1), y0 = _mm_mul_ps(r[1][0], i0), y1 = _mm_mul_ps(r[1][1], i1);
    auto hmin = [](__m128 a, __m128 b) { a = _mm_min_ps(a, b); a = _mm_min_ps(a, _mm_movehl_ps(a, a)); return _mm_cvtss_f32(_mm_min_ss(a, _mm_shuffle_ps(a, a, 1))); };
    auto hmax = [](__m128 a, __m128 b) { a = _mm_max_ps(a, b); a = _mm_max_ps(a, _mm_movehl_ps(a, a)); return _mm_cvtss_f32(_mm_max_ss(a, _mm_shuffle_ps(a, a, 1))); };
    const float zn = hmax(i0, i1) * 1.0005f;                 // the box's nearest point, a hair closer
    const int px0 = (int)std::max(0.0f, hmin(x0, x1) - 1.0f), px1 = (int)std::min((float)(W - 1), std::max(0.0f, hmax(x0, x1) + 1.0f));
    const int py0 = (int)std::max(0.0f, hmin(y0, y1) - 1.0f), py1 = (int)std::min((float)(H - 1), std::max(0.0f, hmax(y0, y1) + 1.0f));
    const __m128 zz = _mm_set1_ps(zn);
    for (int ty = py0 >> 3; ty <= py1 >> 3; ++ty) {
        const float* tr = tile_ + ty * TW;
        for (int tx = px0 >> 3; tx <= px1 >> 3; ++tx) {
            if (tr[tx] > zn) continue;                       // the whole tile is walls in front of the box
            const int ax = std::max(px0, tx * 8), bxx = std::min(px1, tx * 8 + 7), ay = std::max(py0, ty * 8), byy = std::min(py1, ty * 8 + 7);
            const int lanes = ((0xff << (ax & 7)) & (0xff >> (7 - (bxx & 7)))) & 0xff;
            for (int y = ay; y <= byy; ++y) {
                const float* p = z_ + y * W + tx * 8;
                const int open = _mm_movemask_ps(_mm_cmple_ps(_mm_load_ps(p), zz)) | (_mm_movemask_ps(_mm_cmple_ps(_mm_load_ps(p + 4), zz)) << 4);
                if (open & lanes) return true;
            }
        }
    }
    return false;
}

}  // namespace occl
