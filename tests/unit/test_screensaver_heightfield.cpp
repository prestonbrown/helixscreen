// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../test_helpers/screensaver_sim_kit.h"
#include "screensaver_heightfield.h"
#include "screensaver_pixel_writer.h"
#include "screensaver_workers.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::DirtyRect;
using helix::ui::HeightfieldColumns;
using helix::ui::HeightfieldEdge;
using helix::ui::HeightfieldRenderer;
using helix::ui::HeightfieldScene;
using helix::ui::HeightfieldSlice;
using helix::ui::HeightfieldView;
using helix::ui::PixelFormat;
using helix::ui::PixelWriter;
using helix::ui::Rgb;
using helix::ui::upscale_frame;

using helix::test::TestFrame;

namespace {

/// A view whose rows are easy to aim at: a scene asks for a screen row and gets the height
/// that projects there.
HeightfieldView test_view(int32_t w, int32_t h, uint16_t slices) {
    HeightfieldView v;
    v.w = w;
    v.h = h;
    v.horizon_row = 0.0f;
    v.focal_x = static_cast<float>(w) / 2.0f;
    v.focal_y = 100.0f;
    v.cam_h = 0.0f;
    v.z_near = 10.0f;
    v.z_far = 10.0f + static_cast<float>(slices);
    v.dz_grow = 1.0f;
    v.slices = slices;
    v.edge = HeightfieldEdge::FEATHERED_SILHOUETTE;
    v.span_gradient = true;
    v.first_slice_fills = true;
    return v;
}

/// Answers each (slice, column) with a row on screen and a colour.
class RowScene : public HeightfieldScene {
  public:
    using RowFn = std::function<float(size_t slice, int32_t x)>;
    using ColorFn = std::function<Rgb(size_t slice, int32_t x)>;

    RowScene(const HeightfieldView& view, RowFn row, ColorFn color)
        : view_(view), row_(std::move(row)), color_(std::move(color)) {}

    void sample_slice(size_t index, const HeightfieldSlice& slice, const HeightfieldColumns& cols,
                      float* heights, Rgb* colors) override {
        calls++;
        for (int32_t x = cols.x0; x < cols.x1; x++) {
            // row = horizon + (cam_h - h) * focal_y / z
            heights[x] =
                view_.cam_h - (row_(index, x) - view_.horizon_row) * slice.z / view_.focal_y;
            colors[x] = color_(index, x);
        }
    }

    int calls = 0;

  private:
    HeightfieldView view_;
    RowFn row_;
    ColorFn color_;
};

} // namespace

// render

namespace {

/// Colors each column with what that column was given in the previous slice, the way a scene
/// that keeps per-column state between slices does. Split, it colors only the wanted columns
/// and paints the rest magenta, which a render that read them would show. Up to `lanes` lanes
/// may call it at once; touched(lane) counts the columns each lane colored.
class CarryScene : public HeightfieldScene {
  public:
    CarryScene(const HeightfieldView& view, bool split, size_t lanes = 1)
        : view_(view), split_(split), lanes_(lanes) {
        carried_.assign(static_cast<size_t>(view.w), Rgb{});
        for (auto& t : touched_) {
            t.assign(static_cast<size_t>(view.w), 0);
        }
    }

    size_t max_lanes() const override {
        return lanes_;
    }
    const std::vector<int>& touched(size_t lane) const {
        return touched_[lane];
    }
    /// Forgets the carried colors and the lanes' counts, so two renderers start a render alike.
    void restart() {
        std::fill(carried_.begin(), carried_.end(), Rgb{});
        for (auto& t : touched_) {
            std::fill(t.begin(), t.end(), 0);
        }
    }

    static float row(size_t s, int32_t x) {
        return 40.0f +
               12.0f * std::sin(0.7f * static_cast<float>(x) + 0.9f * static_cast<float>(s)) -
               0.8f * static_cast<float>(s);
    }

    bool splits_heights() const override {
        return split_;
    }
    void sample_heights(size_t index, const HeightfieldSlice& slice, const HeightfieldColumns& cols,
                        float* heights) override {
        for (int32_t x = cols.x0; x < cols.x1; x++) {
            heights[x] =
                view_.cam_h - (row(index, x) - view_.horizon_row) * slice.z / view_.focal_y;
        }
    }
    void shade_slice(size_t index, const HeightfieldSlice& /*slice*/,
                     const HeightfieldColumns& cols, const float* /*heights*/,
                     const uint8_t* wanted, Rgb* colors) override {
        for (int32_t x = cols.x0; x < cols.x1; x++) {
            if (wanted != nullptr && wanted[x] == 0) {
                colors[x] = Rgb{255, 0, 255};
                continue;
            }
            colors[x] = carried_[x];
            carried_[x] = Rgb{static_cast<uint8_t>(index * 9), static_cast<uint8_t>(x * 5), 100};
            touched_[cols.lane][x]++;
        }
    }

  private:
    HeightfieldView view_;
    bool split_;
    size_t lanes_;
    std::vector<Rgb> carried_;
    std::array<std::vector<int>, helix::ui::kMaxRenderLanes> touched_;
};

/// Pixels, coverage, tops and front colors at which two renders disagree.
size_t renders_differ(const HeightfieldRenderer& a, const HeightfieldRenderer& b,
                      const HeightfieldView& v) {
    size_t differing = 0;
    for (int32_t x = 0; x < v.w; x++) {
        differing += a.top_at(x) != b.top_at(x) ? 1 : 0;
        differing += a.front_color_at(x) == b.front_color_at(x) ? 0 : 1;
        for (int32_t y = 0; y < v.h; y++) {
            differing += a.color_at(x, y) == b.color_at(x, y) ? 0 : 1;
            differing += a.coverage_at(x, y) != b.coverage_at(x, y) ? 1 : 0;
        }
    }
    return differing;
}

} // namespace

TEST_CASE("a split render in lanes draws what one whole lane draws, each column in one lane",
          "[screensaver][heightfield]") {
    const size_t lanes = GENERATE(size_t{2}, size_t{3});
    CAPTURE(lanes);
    // Four chunks of columns, the last one short.
    const int32_t w = 3 * helix::ui::kRenderChunkColumns + 7;
    const HeightfieldView v = test_view(w, 80, 40);
    HeightfieldRenderer one;
    HeightfieldRenderer many;
    one.init(v);
    many.init(v);
    // The reference colors every column; the split scene skips what a slice can't draw over.
    CarryScene alone(v, false);
    CarryScene shared(v, true, lanes);
    helix::ui::SaverWorkers workers(lanes);
    REQUIRE(workers.lanes() == lanes);
    // Twice, so the second render also clears what each lane wrote in the first.
    for (int pass = 0; pass < 2; pass++) {
        alone.restart();
        shared.restart();
        one.render(alone);
        many.render(shared, &workers);
    }

    CHECK(many.samples() == one.samples());
    CHECK(one.shaded() == one.samples());
    CHECK(many.shaded() < many.samples() * 3 / 4);
    CHECK(many.span_pixels() == one.span_pixels());
    CHECK(renders_differ(many, one, v) == 0);
    // Every column of the last render was colored by exactly one lane.
    size_t columns_off_by_lanes = 0;
    for (int32_t x = 0; x < v.w; x++) {
        size_t lanes_here = 0;
        for (size_t lane = 0; lane < lanes; lane++) {
            lanes_here += shared.touched(lane)[x] != 0 ? 1 : 0;
        }
        columns_off_by_lanes += lanes_here == 1 ? 0 : 1;
    }
    CHECK(columns_off_by_lanes == 0);
}

TEST_CASE("a render leaves nothing of the last one where it draws less",
          "[screensaver][heightfield]") {
    HeightfieldView v = test_view(30, 60, 10);
    v.track_depth = false;
    HeightfieldRenderer r;
    r.init(v);
    RowScene tall(
        v, [](size_t, int32_t x) { return 8.0f + static_cast<float>(x % 5); },
        [](size_t, int32_t) { return Rgb{200, 200, 200}; });
    RowScene low(
        v, [](size_t, int32_t) { return 40.0f; }, [](size_t, int32_t) { return Rgb{9, 9, 9}; });
    r.render(tall);
    r.render(low);
    std::vector<Rgb> frame(static_cast<size_t>(v.w) * v.h);
    r.resolve(nullptr, Rgb{1, 2, 3}, 0, v.h, frame);
    size_t stale = 0;
    for (int32_t x = 0; x < v.w; x++) {
        for (int32_t y = 0; y < 39; y++) {
            stale += r.coverage_at(x, y) != 0 || !(r.color_at(x, y) == Rgb{}) ? 1 : 0;
            stale += frame[static_cast<size_t>(y) * v.w + x] == Rgb{1, 2, 3} ? 0 : 1;
        }
    }
    CHECK(stale == 0);
    CHECK(r.coverage_at(5, 45) == 255);
    CHECK(r.depth_data() == nullptr);
    CHECK(r.depth_slice_at(5, 45) == HeightfieldRenderer::kNoDepth);
}

// resolve and upscale

TEST_CASE("an odd-sized canvas never writes past a row", "[screensaver][heightfield]") {
    const PixelFormat format = GENERATE(PixelFormat::XRGB8888, PixelFormat::RGB565);
    const int32_t scale = GENERATE(2, 4);
    CAPTURE(static_cast<int>(format), scale);
    constexpr uint32_t OW = 321;
    constexpr uint32_t kOh = 203;
    const int32_t w = (OW + scale - 1) / scale;
    const int32_t h = (kOh + scale - 1) / scale;
    std::vector<Rgb> frame(static_cast<size_t>(w) * h, Rgb{90, 140, 200});
    TestFrame c(OW, kOh, format, 7);
    const DirtyRect box = upscale_frame(frame, w, h, scale, 0, h, c.target);
    CHECK(box == DirtyRect{0, 0, static_cast<int32_t>(OW) - 1, static_cast<int32_t>(kOh) - 1});
    size_t unwritten = 0;
    const PixelWriter wr(c.target);
    for (uint32_t y = 0; y < kOh; y++) {
        for (uint32_t x = 0; x < OW; x++) {
            unwritten += wr.get(x, y).b < 150 ? 1 : 0;
        }
    }
    CHECK(c.padding_intact());
    CHECK(unwritten == 0);
}

#endif // HELIX_ENABLE_SCREENSAVER
