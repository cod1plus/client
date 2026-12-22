// occl_core.h - software occlusion buffer: the opaque walls rasterised on the CPU at low resolution, then "is this box
// hidden behind them?". No engine or Windows dependency: the offline bench (tools/occl_bench) runs the same code.
//
// The answer only ever errs towards "visible":
//   - an occluder covers a pixel only when the pixel's centre is inside it, with the FARTHEST depth it has there
//   - the box is tested on its screen rectangle grown by one pixel on every side, with its NEAREST depth
//   - a box that touches the near plane is visible
// What is left: something seen only through a slit thinner than one buffer pixel (5 pixels of a 1080p screen).
#pragma once
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace occl {

#ifndef OCCL_W
#define OCCL_W 384
#endif
constexpr int W = OCCL_W, H = (W * 9 / 16 + 7) / 8 * 8;            // the buffer (whole tiles)
constexpr int TW = W / 8, TH = H / 8;      // 8x8 tiles, their farthest depth

struct View {
    float eye[3];
    float right[3], up[3], fwd[3];         // unit axes
    float sx, sy;                          // 1 / tan(fov / 2), horizontal and vertical
};

struct Stats { int clusters, hidden, drawn, clipped; };

class Buffer {
public:
    Buffer();
    ~Buffer();
    void clear_occluders();
    void add_triangle(const float* a, const float* b, const float* c);   // front = clockwise seen from the front (the engine's winding)
    void finish_occluders();                                             // sort and pack; call once after the adds
    size_t occluder_count() const { return ntri_; }

    void render(const View& v);                                          // the whole buffer for this view
    bool box_visible(const float* lo, const float* hi) const;            // world box; false = certainly hidden (or off screen)
    const Stats& stats() const { return st_; }
    const float* depth() const { return z_; }                            // 1/w, W x H, 0 = nothing

private:
    struct Quad;                                                         // 4 triangles, structure of arrays
    struct Cluster { float c[3], e[3]; int first, count; };              // centre / half size, its quads
    void tiles();                                                        // the farthest depth of each 8x8 tile
    void raster(const float* x, const float* y, const float* iw);        // one projected triangle
    void raster_clipped(const float* v);                                 // 3 x (cx, cy, w), one side behind the near plane
    std::vector<float> raw_;
    Quad* quads_ = nullptr;
    void* quads_mem_ = nullptr;
    std::vector<Cluster> clusters_;
    std::vector<std::pair<float, int>> order_;                           // this view's clusters, nearest first
    size_t ntri_ = 0;
    float* z_ = nullptr;
    float* tile_ = nullptr;
    void* z_mem_ = nullptr;
    View v_{};
    float m_[3][4]{};                                                    // world -> (cx, cy, w), rows
    Stats st_{};
};

}  // namespace occl
