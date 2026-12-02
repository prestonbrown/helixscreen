// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_heightfield.h"

#include "screensaver_buffer.h"
#include "screensaver_fast_math.h"
#include "screensaver_motion.h"
#include "screensaver_pixel_writer.h"
#include "screensaver_workers.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace helix::ui {

namespace {

template <typename T> void resize_to(std::vector<T>& v, size_t n) {
    if (v.size() != n) {
        v.resize(n);
    }
}

} // namespace

float HeightfieldFog::at(float z) const {
    const float span = end - start;
    const float t =
        span > 0.0f ? std::clamp((z - start) / span, 0.0f, 1.0f) : (z >= end ? 1.0f : 0.0f);
    const float u = falling ? 1.0f - t : t;
    if (u <= 0.0f) {
        return 0.0f;
    }
    return power == 1.0f ? u : std::pow(u, power);
}

void build_heightfield_slices(const HeightfieldView& view, std::vector<HeightfieldSlice>& out) {
    const size_t n = std::max<size_t>(1, view.slices);
    out.resize(n);
    const double depth = static_cast<double>(view.z_far) - view.z_near;
    const double grow = view.dz_grow;
    double dz = std::fabs(grow - 1.0) < 1e-9
                    ? depth / static_cast<double>(n)
                    : depth * (grow - 1.0) / (std::pow(grow, static_cast<double>(n)) - 1.0);
    double z = view.z_near;
    const float half_w = static_cast<float>(view.w) / 2.0f;
    const float focal_x = view.focal_x > 0.0f ? view.focal_x : 1.0f;
    for (size_t i = 0; i < n; i++) {
        HeightfieldSlice& s = out[i];
        s.z = static_cast<float>(z);
        s.inv_z = 1.0f / s.z;
        s.dz = static_cast<float>(dz);
        s.sink = view.sink_depth > 0.0f
                     ? screensaver::smoothstep01((s.z - view.z_near) / view.sink_depth)
                     : 1.0f;
        s.fog = view.fog.at(s.z);
        s.x_step = s.z / focal_x;
        s.x_left = (0.5f - half_w) * s.x_step;
        z += dz;
        dz *= grow;
    }
}

float bilinear_sample(const float* grid, int32_t w, int32_t h, float u, float v, bool wrap) {
    if (w <= 0 || h <= 0) {
        return 0.0f;
    }
    int32_t i0 = 0;
    int32_t i1 = 0;
    int32_t j0 = 0;
    int32_t j1 = 0;
    float fu = 0.0f;
    float fv = 0.0f;
    if (wrap) {
        const float u0 = saver_floor(u);
        const float v0 = saver_floor(v);
        fu = u - u0;
        fv = v - v0;
        i0 = screensaver::wrap_index(static_cast<int32_t>(u0), w);
        j0 = screensaver::wrap_index(static_cast<int32_t>(v0), h);
        i1 = i0 + 1 == w ? 0 : i0 + 1;
        j1 = j0 + 1 == h ? 0 : j0 + 1;
    } else {
        u = std::clamp(u, 0.0f, static_cast<float>(w - 1));
        v = std::clamp(v, 0.0f, static_cast<float>(h - 1));
        i0 = std::min(static_cast<int32_t>(u), std::max(0, w - 2));
        j0 = std::min(static_cast<int32_t>(v), std::max(0, h - 2));
        i1 = std::min(i0 + 1, w - 1);
        j1 = std::min(j0 + 1, h - 1);
        fu = u - static_cast<float>(i0);
        fv = v - static_cast<float>(j0);
    }
    const float a = grid[j0 * w + i0] + (grid[j0 * w + i1] - grid[j0 * w + i0]) * fu;
    const float b = grid[j1 * w + i0] + (grid[j1 * w + i1] - grid[j1 * w + i0]) * fu;
    return a + (b - a) * fv;
}

// ---------- HeightfieldRenderer ----------

void HeightfieldRenderer::init(const HeightfieldView& view) {
    set_view(view);
}

void HeightfieldRenderer::set_view(const HeightfieldView& view) {
    view_ = view;
    build_heightfield_slices(view_, slices_);
    const auto w = static_cast<size_t>(std::max(0, view_.w));
    const auto h = static_cast<size_t>(std::max(0, view_.h));
    resize_to(color_, w * h);
    resize_to(cover_, w * h);
    if (view_.track_depth) {
        resize_to(depth_, w * h);
    } else {
        release_buffer(depth_);
    }
    // A new view leaves whatever the buffers held: the next render clears them whole.
    written_lo_.assign(w, 0);
    written_hi_.assign(w, static_cast<int32_t>(h));
    resize_to(top_, w);
    resize_to(silhouette_, w);
    resize_to(silhouette_color_, w);
    resize_to(front_top_, w);
    resize_to(front_color_, w);
    resize_to(last_color_, w);
    resize_to(last_drew_, w);
    resize_to(heights_, w);
    resize_to(next_heights_, w);
    resize_to(wanted_, w);
    resize_to(rows_, w);
    resize_to(next_rows_, w);
    resize_to(colors_, w);
    resize_to(edge_color_, w * 3);
    resize_to(edge_cover_, w * 3);
}

void HeightfieldRenderer::render(HeightfieldScene& scene, SaverWorkers* workers) {
    const int32_t W = view_.w;
    const int32_t H = view_.h;
    samples_ = 0;
    shaded_ = 0;
    span_pixels_ = 0;
    if (W <= 0 || H <= 0) {
        return;
    }
    const size_t lanes = workers == nullptr ? 1
                                            : std::min({workers->lanes(), scene.max_lanes(),
                                                        kMaxRenderLanes, static_cast<size_t>(W)});
    std::array<LaneTally, kMaxRenderLanes> tally{};
    if (lanes <= 1) {
        tally[0] = render_columns(scene, {0, W, 0});
    } else {
        // Lanes pull chunks of columns until none are left, so a lane on a slower core simply
        // draws fewer of them.
        const int32_t chunks = (W + kRenderChunkColumns - 1) / kRenderChunkColumns;
        std::atomic<int32_t> next{0};
        workers->run(lanes, [&](size_t lane) {
            for (;;) {
                const int32_t k = next.fetch_add(1, std::memory_order_relaxed);
                if (k >= chunks) {
                    break;
                }
                const int32_t x0 = k * kRenderChunkColumns;
                const int32_t x1 = std::min(W, x0 + kRenderChunkColumns);
                const LaneTally t = render_columns(scene, {x0, x1, lane});
                tally[lane].samples += t.samples;
                tally[lane].shaded += t.shaded;
                tally[lane].span_pixels += t.span_pixels;
            }
        });
    }
    for (size_t lane = 0; lane < lanes; lane++) {
        samples_ += tally[lane].samples;
        shaded_ += tally[lane].shaded;
        span_pixels_ += tally[lane].span_pixels;
    }
    if (view_.edge != HeightfieldEdge::SOFT_UNDER) {
        feather_silhouette();
    }
}

HeightfieldRenderer::LaneTally HeightfieldRenderer::render_columns(HeightfieldScene& scene,
                                                                   const HeightfieldColumns& cols) {
    const int32_t H = view_.h;
    const int32_t X0 = cols.x0;
    const int32_t X1 = cols.x1;
    LaneTally tally;
    // Only what the last render wrote needs clearing.
    const bool track_depth = !depth_.empty();
    for (int32_t x = X0; x < X1; x++) {
        const size_t base = static_cast<size_t>(x) * H;
        const int32_t lo = written_lo_[x];
        const int32_t hi = written_hi_[x];
        if (lo < hi) {
            std::fill(color_.begin() + base + lo, color_.begin() + base + hi, Rgb{});
            std::fill(cover_.begin() + base + lo, cover_.begin() + base + hi, uint8_t{0});
            if (track_depth) {
                std::fill(depth_.begin() + base + lo, depth_.begin() + base + hi, kNoDepth);
            }
        }
        written_lo_[x] = H;
        written_hi_[x] = 0;
    }
    const auto Hf = static_cast<float>(H);
    std::fill(top_.begin() + X0, top_.begin() + X1, Hf);
    std::fill(silhouette_.begin() + X0, silhouette_.begin() + X1, Hf);
    std::fill(last_color_.begin() + X0, last_color_.begin() + X1, view_.below_color);
    std::fill(last_drew_.begin() + X0, last_drew_.begin() + X1, view_.first_slice_fills ? 1 : 0);

    const bool soft = view_.edge == HeightfieldEdge::SOFT_UNDER;
    const float feather = std::max(1.0f, view_.feather_px);
    const float inv_feather = 1.0f / feather;

    // The row a height projects to in slice `s`, kept within a few screens so the row casts
    // below stay defined.
    const auto row_of = [this, Hf](size_t s, float height) {
        const HeightfieldSlice& slice = slices_[s];
        return std::clamp(view_.horizon_row +
                              (view_.cam_h - height * slice.sink) * (view_.focal_y * slice.inv_z),
                          -Hf, 2.0f * Hf);
    };
    const bool split = scene.splits_heights();
    float* heights = heights_.data();
    float* next = next_heights_.data();
    float* rows = rows_.data();
    float* next_rows = next_rows_.data();
    if (split) {
        scene.sample_heights(0, slices_[0], cols, heights);
        for (int32_t x = X0; x < X1; x++) {
            rows[x] = row_of(0, heights[x]);
        }
    }
    for (size_t s = 0; s < slices_.size(); s++) {
        const HeightfieldSlice& slice = slices_[s];
        if (split) {
            const bool ahead = s + 1 < slices_.size();
            if (ahead) {
                scene.sample_heights(s + 1, slices_[s + 1], cols, next);
                for (int32_t x = X0; x < X1; x++) {
                    next_rows[x] = row_of(s + 1, next[x]);
                }
            }
            // A column this slice leaves alone keeps its top through it, so whether the next
            // slice draws there is already known.
            for (int32_t x = X0; x < X1; x++) {
                const bool want = s == 0 || rows[x] < top_[x] || (ahead && next_rows[x] < top_[x]);
                wanted_[x] = want ? 1 : 0;
                tally.shaded += want ? 1u : 0u;
            }
            scene.shade_slice(s, slice, cols, heights, wanted_.data(), colors_.data());
        } else {
            scene.sample_slice(s, slice, cols, heights, colors_.data());
            for (int32_t x = X0; x < X1; x++) {
                rows[x] = row_of(s, heights[x]);
            }
            tally.shaded += static_cast<uint32_t>(X1 - X0);
        }
        tally.samples += static_cast<uint32_t>(X1 - X0);
        const auto depth_mark = static_cast<uint16_t>(std::min<size_t>(s, kNoDepth - 1));
        for (int32_t x = X0; x < X1; x++) {
            const float row = rows[x];
            const Rgb c = colors_[x];
            if (s == 0) {
                front_top_[x] = row;
                front_color_[x] = c;
            }
            if (row < silhouette_[x]) {
                silhouette_[x] = row;
                silhouette_color_[x] = c;
            }
            const float yb = top_[x];
            if (!(row < yb)) {
                last_drew_[x] = 0;
                continue;
            }
            if (s == 0 && !view_.first_slice_fills) {
                top_[x] = std::min(yb, saver_ceil(row));
                last_drew_[x] = 1;
                last_color_[x] = c;
                continue;
            }

            const int32_t r_from = std::max(0, static_cast<int32_t>(saver_ceil(row)));
            const int32_t r_to = std::min(H, static_cast<int32_t>(saver_ceil(yb)));
            const bool grad = view_.span_gradient && last_drew_[x] != 0;
            const Rgb last = last_color_[x];
            const float inv_span = 1.0f / std::max(yb - row, 1.0f);
            Rgb* col = &color_[static_cast<size_t>(x) * H];
            uint8_t* cov = &cover_[static_cast<size_t>(x) * H];
            uint16_t* dep = track_depth ? &depth_[static_cast<size_t>(x) * H] : nullptr;
            if (r_from < r_to) {
                written_lo_[x] = std::min(written_lo_[x], r_from);
                written_hi_[x] = std::max(written_hi_[x], r_to);
            }
            // The gradient's share of `last` in 16.16 and the feather's coverage x 255, both
            // stepped down the span: (r - row) / span and (r + 0.5 - row) / feather at row r.
            const float lead = static_cast<float>(r_from) - row;
            int32_t g16 = grad ? static_cast<int32_t>(lead * inv_span * 65536.0f) : 0;
            const int32_t g16_step = grad ? static_cast<int32_t>(inv_span * 65536.0f) : 0;
            const int32_t dr = last.r - c.r;
            const int32_t dg = last.g - c.g;
            const int32_t db = last.b - c.b;
            float a255 = (lead + 0.5f) * inv_feather * 255.0f;
            const float a255_step = inv_feather * 255.0f;
            for (int32_t r = r_from; r < r_to; r++, g16 += g16_step, a255 += a255_step) {
                Rgb pix = c;
                if (grad) {
                    const int32_t g = std::min(g16, 65536);
                    pix = {static_cast<uint8_t>(c.r + ((dr * g + 0x8000) >> 16)),
                           static_cast<uint8_t>(c.g + ((dg * g + 0x8000) >> 16)),
                           static_cast<uint8_t>(c.b + ((db * g + 0x8000) >> 16))};
                }
                if (!soft) {
                    col[r] = pix;
                    cov[r] = 255;
                    if (dep != nullptr && dep[r] == kNoDepth) {
                        dep[r] = depth_mark;
                    }
                    continue;
                }
                const uint32_t have = cov[r];
                if (have >= 255) {
                    continue;
                }
                const uint32_t a8 = a255 >= 254.5f ? 255u : static_cast<uint32_t>(a255 + 0.5f);
                if (have == 0 && a8 == 255) {
                    // Fully covering an empty pixel: the colour itself.
                    cov[r] = 255;
                    col[r] = pix;
                    if (dep != nullptr) {
                        dep[r] = depth_mark;
                    }
                    continue;
                }
                const uint32_t wcov = (255u - have) * a8; // 0 to 65025
                if (wcov == 0) {
                    continue;
                }
                const uint32_t now = std::min(255u, have + (wcov + 127u) / 255u);
                cov[r] = static_cast<uint8_t>(now);
                Rgb& dst = col[r];
                dst.r =
                    static_cast<uint8_t>(std::min(255u, dst.r + (pix.r * wcov + 32512u) / 65025u));
                dst.g =
                    static_cast<uint8_t>(std::min(255u, dst.g + (pix.g * wcov + 32512u) / 65025u));
                dst.b =
                    static_cast<uint8_t>(std::min(255u, dst.b + (pix.b * wcov + 32512u) / 65025u));
                if (dep != nullptr && have < 128 && now >= 128) {
                    dep[r] = depth_mark;
                }
            }
            tally.span_pixels += static_cast<uint32_t>(std::max(0, r_to - r_from));
            top_[x] = soft ? std::min(yb, row + feather) : std::min(yb, saver_ceil(row));
            last_drew_[x] = 1;
            last_color_[x] = c;
        }
        std::swap(heights, next);
        std::swap(rows, next_rows);
    }
    return tally;
}

void HeightfieldRenderer::feather_silhouette() {
    const int32_t W = view_.w;
    const int32_t H = view_.h;
    // Fractional coverage on the pixel holding each column's silhouette.
    for (int32_t x = 0; x < W; x++) {
        const float sil = silhouette_[x];
        if (sil >= static_cast<float>(H) || sil < 0.0f) {
            continue;
        }
        const auto r0 = static_cast<int32_t>(saver_floor(sil));
        const float frac = static_cast<float>(r0 + 1) - sil;
        const uint32_t cov = unit_to_u8(frac);
        const size_t i = static_cast<size_t>(x) * H + r0;
        if (cov > cover_[i]) {
            cover_[i] = static_cast<uint8_t>(cov);
            color_[i] = blend_cov({}, silhouette_color_[x], cov);
            written_lo_[x] = std::min(written_lo_[x], r0);
            written_hi_[x] = std::max(written_hi_[x], r0 + 1);
        }
    }
    // [1 2 1] / 4 across columns over the three rows around each silhouette, read from the
    // unsmoothed buffers before any is written back.
    const auto row_of = [this](int32_t x) {
        return static_cast<int32_t>(saver_floor(std::max(silhouette_[x], 0.0f)));
    };
    for (int32_t x = 0; x < W; x++) {
        const int32_t r0 = row_of(x);
        const int32_t xl = std::max(0, x - 1);
        const int32_t xr = std::min(W - 1, x + 1);
        for (int32_t k = 0; k < 3; k++) {
            const int32_t r = r0 - 1 + k;
            const size_t e = static_cast<size_t>(x) * 3 + k;
            if (silhouette_[x] >= static_cast<float>(H) || r < 0 || r >= H) {
                edge_cover_[e] = 0;
                edge_color_[e] = {};
                continue;
            }
            const size_t il = static_cast<size_t>(xl) * H + r;
            const size_t ic = static_cast<size_t>(x) * H + r;
            const size_t ir = static_cast<size_t>(xr) * H + r;
            edge_cover_[e] =
                static_cast<uint8_t>((cover_[il] + 2u * cover_[ic] + cover_[ir] + 2u) / 4u);
            edge_color_[e] = {
                static_cast<uint8_t>((color_[il].r + 2u * color_[ic].r + color_[ir].r + 2u) / 4u),
                static_cast<uint8_t>((color_[il].g + 2u * color_[ic].g + color_[ir].g + 2u) / 4u),
                static_cast<uint8_t>((color_[il].b + 2u * color_[ic].b + color_[ir].b + 2u) / 4u)};
        }
    }
    for (int32_t x = 0; x < W; x++) {
        if (silhouette_[x] >= static_cast<float>(H)) {
            continue;
        }
        const int32_t r0 = row_of(x);
        for (int32_t k = 0; k < 3; k++) {
            const int32_t r = r0 - 1 + k;
            if (r < 0 || r >= H) {
                continue;
            }
            const size_t i = static_cast<size_t>(x) * H + r;
            const size_t e = static_cast<size_t>(x) * 3 + k;
            cover_[i] = edge_cover_[e];
            color_[i] = edge_color_[e];
            written_lo_[x] = std::min(written_lo_[x], r);
            written_hi_[x] = std::max(written_hi_[x], r + 1);
        }
    }
}

Rgb HeightfieldRenderer::color_at(int32_t x, int32_t y) const {
    return color_[static_cast<size_t>(x) * view_.h + y];
}

uint8_t HeightfieldRenderer::coverage_at(int32_t x, int32_t y) const {
    return cover_[static_cast<size_t>(x) * view_.h + y];
}

uint16_t HeightfieldRenderer::depth_slice_at(int32_t x, int32_t y) const {
    if (depth_.empty()) {
        return kNoDepth;
    }
    return depth_[static_cast<size_t>(x) * view_.h + y];
}

float HeightfieldRenderer::top_at(int32_t x) const {
    return silhouette_[x];
}

float HeightfieldRenderer::front_top_at(int32_t x) const {
    return front_top_[x];
}

Rgb HeightfieldRenderer::front_color_at(int32_t x) const {
    return front_color_[x];
}

void HeightfieldRenderer::resolve(const Rgb* background, Rgb flat, int32_t y_from, int32_t y_to,
                                  std::vector<Rgb>& frame) const {
    const int32_t W = view_.w;
    const int32_t H = view_.h;
    y_from = std::max(0, y_from);
    y_to = std::min(H, y_to);
    // Outside the rows render() wrote, a pixel is uncovered black and resolves to the
    // background, already in place when the background is `frame` itself.
    const bool in_place = background == frame.data();
    const auto put_background = [&](size_t o) {
        if (!in_place) {
            frame[o] = background != nullptr ? background[o] : flat;
        }
    };
    // Column-major in, row-major out: a strip of columns at a time keeps both sides in cache.
    constexpr int32_t kStrip = 16;
    for (int32_t x0 = 0; x0 < W; x0 += kStrip) {
        const int32_t x1 = std::min(W, x0 + kStrip);
        for (int32_t y = y_from; y < y_to; y++) {
            for (int32_t x = x0; x < x1; x++) {
                const size_t o = static_cast<size_t>(y) * W + x;
                if (y < written_lo_[x] || y >= written_hi_[x]) {
                    put_background(o);
                    continue;
                }
                const size_t i = static_cast<size_t>(x) * H + y;
                const uint32_t a = cover_[i];
                const Rgb c = color_[i];
                if (a >= 255) {
                    frame[o] = c;
                    continue;
                }
                const Rgb bg = background != nullptr ? background[o] : flat;
                // Premultiplied over: the colour plus what of the background its coverage
                // leaves.
                const Rgb under = a == 0 ? bg : blend_cov({}, bg, 255u - a);
                frame[o] = {static_cast<uint8_t>(std::min(255, c.r + under.r)),
                            static_cast<uint8_t>(std::min(255, c.g + under.g)),
                            static_cast<uint8_t>(std::min(255, c.b + under.b))};
            }
        }
    }
}

size_t HeightfieldRenderer::heap_bytes() const {
    return buffer_bytes(slices_, color_, cover_, depth_, top_, silhouette_, silhouette_color_,
                        front_top_, front_color_, last_color_, last_drew_, heights_, next_heights_,
                        wanted_, rows_, next_rows_, colors_, edge_color_, edge_cover_, written_lo_,
                        written_hi_);
}

void HeightfieldRenderer::clear() {
    release_buffers(slices_, color_, cover_, depth_, top_, silhouette_, silhouette_color_,
                    front_top_, front_color_, last_color_, last_drew_, heights_, next_heights_,
                    wanted_, rows_, next_rows_, colors_, edge_color_, edge_cover_, written_lo_,
                    written_hi_);
    samples_ = 0;
    shaded_ = 0;
    span_pixels_ = 0;
}

// ---------- upscale ----------

namespace {

/// Columns a 2x upscale works through at a time, its scratch on the stack.
constexpr int32_t kUpscaleChunk = 64;

/// A 2x upscale's output pixel from column sums (x4) of its own column and the neighbour on
/// its side: 3/4 own, 1/4 side, rounded.
Rgb lean_rgb(const uint16_t* own, const uint16_t* side) {
    return {static_cast<uint8_t>((3u * own[0] + side[0] + 8u) >> 4),
            static_cast<uint8_t>((3u * own[1] + side[1] + 8u) >> 4),
            static_cast<uint8_t>((3u * own[2] + side[2] + 8u) >> 4)};
}

static_assert(sizeof(Rgb) == 3, "a 2x upscale reads a frame row as packed bytes");

/// upscale_frame()'s rows and columns in output format `F`; the box is already clipped.
template <PixelFormat F>
void upscale_rows(const std::vector<Rgb>& frame, int32_t w, int32_t scale, int32_t y_from,
                  int32_t y_to, int32_t x_from, int32_t x_to, int32_t ox0, int32_t cols,
                  int32_t oy0, int32_t oy1, const PixelWriter& writer) {
    constexpr size_t kBytes = pixel_bytes(F);
    const auto put = [](uint8_t* row, int32_t x, int32_t y, Rgb c) {
        PixelWriter::put_dithered_in_row<F>(row, x, y, c);
    };
    for (int32_t oy = oy0; oy < oy1; oy++) {
        const int32_t sy = oy / scale;
        uint8_t* row = writer.row(oy);
        const Rgb* a = &frame[static_cast<size_t>(sy) * w];
        if (scale != 2) {
            if (F == PixelFormat::XRGB8888 && oy > oy0 && (oy - 1) / scale == sy) {
                // Undithered, a replicated row is the row above it.
                std::memcpy(row + ox0 * kBytes, writer.row(oy - 1) + ox0 * kBytes,
                            static_cast<size_t>(cols - ox0) * kBytes);
                continue;
            }
            int32_t ox = ox0;
            for (int32_t sx = ox0 / scale; ox < cols; sx++) {
                const Rgb c = a[sx];
                for (const int32_t end = std::min(cols, (sx + 1) * scale); ox < end; ox++) {
                    put(row, ox, oy, c);
                }
            }
            continue;
        }
        // Bilinear at weights 3/4 and 1/4: each output pixel leans to the neighbour on its
        // own side, rows clamped to the band being written. Done a chunk of columns at a time
        // in two passes over plain arrays, which compilers vectorize: a column sum per byte
        // (3/4 own row, 1/4 neighbour, x4), then each output pair leaning 1/4 toward the
        // column on its side, rounded back to 0-255. Columns past the frame's edges repeat
        // the edge column.
        const int32_t sy2 = std::clamp((oy & 1) == 0 ? sy - 1 : sy + 1, y_from, y_to - 1);
        const auto* pa = reinterpret_cast<const uint8_t*>(a);
        const auto* pb = reinterpret_cast<const uint8_t*>(&frame[static_cast<size_t>(sy2) * w]);
        for (int32_t c0 = x_from; c0 < x_to; c0 += kUpscaleChunk) {
            const int32_t c1 = std::min(x_to, c0 + kUpscaleChunk);
            // vsum[3 * (i + 1) + ch] holds column c0 + i, for i from -1 to c1 - c0.
            uint16_t vsum[(kUpscaleChunk + 2) * 3];
            const int32_t lo = std::max(0, c0 - 1);
            const int32_t hi = std::min(w - 1, c1);
            uint16_t* vbase = vsum + 3 * (lo - (c0 - 1));
            const int32_t n = 3 * (hi - lo + 1);
            const uint8_t* ra = pa + static_cast<size_t>(lo) * 3;
            const uint8_t* rb = pb + static_cast<size_t>(lo) * 3;
            for (int32_t j = 0; j < n; j++) {
                vbase[j] = static_cast<uint16_t>(3 * ra[j] + rb[j]);
            }
            if (lo > c0 - 1) {
                std::memcpy(vsum, vsum + 3, 3 * sizeof(uint16_t));
            }
            const int32_t last = c1 - c0 + 1;
            if (hi < c1) {
                std::memcpy(vsum + 3 * last, vsum + 3 * (last - 1), 3 * sizeof(uint16_t));
            }
            // Output pairs that land wholly inside the canvas; an odd canvas's last column
            // takes only its left pixel.
            const int32_t pairs = std::clamp((cols - 2 * c0) / 2, 0, c1 - c0);
            if constexpr (F == PixelFormat::XRGB8888) {
                auto* out = reinterpret_cast<uint32_t*>(row) + static_cast<size_t>(c0) * 2;
                for (int32_t i = 0; i < pairs; i++) {
                    const uint16_t* v = vsum + 3 * (i + 1);
                    const uint32_t r3 = 3u * v[0] + 8u;
                    const uint32_t g3 = 3u * v[1] + 8u;
                    const uint32_t b3 = 3u * v[2] + 8u;
                    out[2 * i] = 0xFF000000u | ((r3 + v[-3]) >> 4) << 16 |
                                 ((g3 + v[-2]) >> 4) << 8 | (b3 + v[-1]) >> 4;
                    out[2 * i + 1] = 0xFF000000u | ((r3 + v[3]) >> 4) << 16 |
                                     ((g3 + v[4]) >> 4) << 8 | (b3 + v[5]) >> 4;
                }
            } else {
                for (int32_t i = 0; i < pairs; i++) {
                    const uint16_t* v = vsum + 3 * (i + 1);
                    const int32_t ox = 2 * (c0 + i);
                    put(row, ox, oy, lean_rgb(v, v - 3));
                    put(row, ox + 1, oy, lean_rgb(v, v + 3));
                }
            }
            if (pairs < c1 - c0 && 2 * (c0 + pairs) < cols) {
                const uint16_t* v = vsum + 3 * (pairs + 1);
                put(row, 2 * (c0 + pairs), oy, lean_rgb(v, v - 3));
            }
        }
    }
}

} // namespace

DirtyRect upscale_frame(const std::vector<Rgb>& frame, int32_t w, int32_t h, int32_t scale,
                        int32_t y_from, int32_t y_to, FrameTarget& out, int32_t x_from,
                        int32_t x_to) {
    scale = std::max(1, scale);
    y_from = std::max(0, y_from);
    y_to = std::min(h, y_to);
    x_from = std::max(0, x_from);
    x_to = std::min(w, x_to);
    const auto ow = static_cast<int32_t>(out.w);
    const auto oh = static_cast<int32_t>(out.h);
    const int32_t cols = std::min(x_to * scale, ow);
    const int32_t ox0 = std::min(x_from * scale, ow);
    const int32_t oy0 = std::min(y_from * scale, oh);
    const int32_t oy1 = std::min(y_to * scale, oh);
    if (cols <= ox0 || oy1 <= oy0) {
        return {};
    }
    const PixelWriter writer(out);
    if (out.format == PixelFormat::RGB565) {
        upscale_rows<PixelFormat::RGB565>(frame, w, scale, y_from, y_to, x_from, x_to, ox0, cols,
                                          oy0, oy1, writer);
    } else {
        upscale_rows<PixelFormat::XRGB8888>(frame, w, scale, y_from, y_to, x_from, x_to, ox0, cols,
                                            oy0, oy1, writer);
    }
    return {ox0, oy0, cols - 1, oy1 - 1};
}

} // namespace helix::ui

#endif // HELIX_ENABLE_SCREENSAVER
