// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_gcode_ghost_streaming_cost.cpp
 * @brief What the background ghost pass actually costs a streamed file.
 *
 * The policy in gcode_ghost_sampling.h is unit-tested on its own. This is the
 * other half: driving the real GCodeLayerRenderer ghost thread against a real
 * GCodeStreamingController over a real file on disk, and counting the reads it
 * causes. The pass must not call get_layer_segments() once per layer, which
 * costs a whole second parse whatever the sampling arithmetic says. The count
 * of seek-and-parses is hardware-independent, so it is measured directly by
 * counting read_range() calls through an injected data source.
 */

#include "../test_helpers/gcode_layer_renderer_test_access.h"
#include "gcode_data_source.h"
#include "gcode_ghost_sampling.h"
#include "gcode_layer_renderer.h"
#include "gcode_streaming_controller.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::gcode;

namespace {

/// Layers in the synthetic file. Far short of the ~5000 the 133MB K2 file
/// carries, but well past any plausible sampling budget, which is what makes
/// the difference between "bounded" and "one per layer" unambiguous.
constexpr int kSynthLayers = 2000;

/// Moves per layer — enough that a layer is a real parse rather than one line.
constexpr int kMovesPerLayer = 40;

/// Canvas the ghost renders into. 320 rows is representative of the preview on
/// a 480x800 panel, and is what sets the sampling budget.
constexpr int kCanvasW = 400;
constexpr int kCanvasH = 320;

/// A G-code file with a known layer count, shaped like a sliced print: a Z
/// move opening each layer, then extrusions that trace a square.
std::string make_layered_gcode(int layers, int moves_per_layer) {
    std::ostringstream out;
    out << "; synthetic ghost-cost fixture\nG28\nG90\nM82\n";
    double e = 0.0;
    for (int layer = 0; layer < layers; ++layer) {
        out << "G1 Z" << (0.2 * (layer + 1)) << " F1200\n";
        for (int move = 0; move < moves_per_layer; ++move) {
            const double x = 20.0 + (move % 10) * 6.0;
            const double y = 20.0 + ((move / 10) % 4) * 6.0;
            e += 0.05;
            out << "G1 X" << x << " Y" << y << " E" << e << " F1800\n";
        }
    }
    out << "; end\n";
    return out.str();
}

class TempFile {
  public:
    explicit TempFile(const std::string& content) {
        char tmpl[] = "/tmp/helix_ghost_cost_XXXXXX";
        int fd = mkstemp(tmpl);
        REQUIRE(fd != -1);
        close(fd);
        path_ = tmpl;
        std::ofstream out(path_, std::ios::binary);
        out << content;
    }
    ~TempFile() {
        std::remove(path_.c_str());
    }
    const std::string& path() const {
        return path_;
    }

  private:
    std::string path_;
};

/// Wraps FileDataSource and counts what the layer cache asks it for. The index
/// build reads through indexable_file_path() rather than this, so after a reset
/// the counters describe layer loads only.
class CountingDataSource : public GCodeDataSource {
  public:
    explicit CountingDataSource(const std::string& path) : inner_(path) {}

    std::vector<char> read_range(uint64_t offset, uint32_t length) override {
        reads_.fetch_add(1);
        bytes_.fetch_add(length);
        return inner_.read_range(offset, length);
    }
    uint64_t file_size() const override {
        return inner_.file_size();
    }
    bool supports_range_requests() const override {
        return inner_.supports_range_requests();
    }
    std::string source_name() const override {
        return inner_.source_name();
    }
    bool is_valid() const override {
        return inner_.is_valid();
    }
    std::string indexable_file_path() const override {
        return inner_.indexable_file_path();
    }

    void reset() {
        reads_.store(0);
        bytes_.store(0);
    }
    size_t reads() const {
        return reads_.load();
    }
    uint64_t bytes() const {
        return bytes_.load();
    }

  private:
    FileDataSource inner_;
    std::atomic<size_t> reads_{0};
    std::atomic<uint64_t> bytes_{0};
};

/// Opens the fixture for streaming and reports the live counter alongside.
struct StreamingFixture {
    TempFile file;
    CountingDataSource* counter = nullptr;
    GCodeStreamingController controller;

    StreamingFixture() : file(make_layered_gcode(kSynthLayers, kMovesPerLayer)) {
        auto source = std::make_unique<CountingDataSource>(file.path());
        counter = source.get();
        REQUIRE(controller.open_source(std::move(source)));
        REQUIRE(controller.is_open());
    }
};

/// A tall, narrow model: a few mm of footprint over hundreds of layers. Auto-fit
/// makes such a model height-constrained, so its projection fills the canvas
/// vertically and every canvas row is a row the ghost must put ink in. A squat
/// model hides a stride that undershoots, because it occupies fewer rows than
/// the sample count regardless.
std::string make_tall_narrow_gcode(int layers) {
    std::ostringstream out;
    out << "; synthetic tall-narrow ghost fixture\nG28\nG90\nM82\n";
    double e = 0.0;
    for (int layer = 0; layer < layers; ++layer) {
        out << "G1 Z" << (0.2 * (layer + 1)) << " F1200\n";
        for (int move = 0; move < 12; ++move) {
            const double x = 100.0 + (move % 4) * 3.0;
            const double y = 100.0 + ((move / 4) % 3) * 3.0;
            e += 0.05;
            out << "G1 X" << x << " Y" << y << " E" << e << " F1800\n";
        }
    }
    out << "; end\n";
    return out.str();
}

/// Which ghost-buffer rows carry ink. In the FRONT view a layer's Z is its row,
/// so a stride too coarse for the model shows as a gap between first and last.
struct InkRows {
    int first = -1;
    int last = -1;
    int inked = 0;
    int largest_gap = 0;
};

InkRows scan_ghost_rows(GCodeLayerRenderer& renderer) {
    const uint8_t* px = GCodeLayerRendererTestAccess::ghost_pixels(renderer);
    REQUIRE(px != nullptr);
    const int gw = GCodeLayerRendererTestAccess::ghost_width(renderer);
    const int gh = GCodeLayerRendererTestAccess::ghost_height(renderer);
    const size_t stride = GCodeLayerRendererTestAccess::ghost_stride(renderer);

    auto row_has_ink = [&](int y) {
        const uint8_t* row = px + static_cast<size_t>(y) * stride;
        for (int x = 0; x < gw; ++x) {
            if (row[x * 4 + 3] != 0) {
                return true;
            }
        }
        return false;
    };

    InkRows r;
    for (int y = 0; y < gh; ++y) {
        if (row_has_ink(y)) {
            if (r.first < 0) {
                r.first = y;
            }
            r.last = y;
            ++r.inked;
        }
    }
    int run = 0;
    for (int y = r.first; r.first >= 0 && y <= r.last; ++y) {
        run = row_has_ink(y) ? 0 : run + 1;
        r.largest_gap = std::max(r.largest_gap, run);
    }
    return r;
}

/// A wide, flat plate: a large footprint and little height, the multiboard
/// shape whose big files the CC1 chokes on. Hundreds of layers, but the model's
/// Z extent spans only a few dozen canvas rows.
std::string make_flat_wide_gcode(int layers, double layer_height) {
    std::ostringstream out;
    out << "; synthetic flat-wide ghost fixture\nG28\nG90\nM82\n";
    double e = 0.0;
    for (int layer = 0; layer < layers; ++layer) {
        out << "G1 Z" << (layer_height * (layer + 1)) << " F1200\n";
        for (int move = 0; move < 16; ++move) {
            const double x = 20.0 + (move % 4) * 60.0;
            const double y = 20.0 + ((move / 4) % 4) * 60.0;
            e += 0.05;
            out << "G1 X" << x << " Y" << y << " E" << e << " F1800\n";
        }
    }
    out << "; end\n";
    return out.str();
}

} // namespace

TEST_CASE("ghost pass over a streamed file does not read one layer per layer",
          "[gcode][ghost][streaming][cost]") {
    StreamingFixture fx;

    const int layer_count = static_cast<int>(fx.controller.get_layer_count());
    // The fixture is only meaningful if the index found roughly the layers it
    // was built with, and enough of them to exceed any sampling budget.
    REQUIRE(layer_count > ghost_sample_budget(kCanvasH) * 2);

    GCodeLayerRenderer renderer;
    renderer.set_canvas_size(kCanvasW, kCanvasH);
    renderer.set_streaming_controller(&fx.controller);

    // Everything before this point — the index build in particular — is not what
    // is being measured.
    fx.controller.wait_for_prefetch_idle();
    fx.counter->reset();

    GCodeLayerRendererTestAccess::run_ghost_pass(renderer);
    fx.controller.wait_for_prefetch_idle();

    CHECK(GCodeLayerRendererTestAccess::ghost_completed(renderer));

    const size_t reads = fx.counter->reads();
    const auto plan = plan_ghost_sampling(layer_count, /*streaming=*/true, kCanvasH);
    INFO("layers=" << layer_count << " reads=" << reads << " planned=" << plan.count
                   << " budget=" << ghost_sample_budget(kCanvasH));

    // Anything near the layer count is one seek-and-parse per layer.
    CHECK(reads < static_cast<size_t>(layer_count));

    // A layer may take more than one read_range() to cover, so this is not a
    // strict equality with the plan — but it must stay within a small multiple
    // of it, and nowhere near one-per-layer.
    CHECK(reads <= static_cast<size_t>(plan.count) * 4);
}

TEST_CASE("a streamed ghost leaves no empty row inside the model",
          "[gcode][ghost][streaming][cost]") {
    // The pixels, not the layer count. Bounding the pass changes how many
    // layers are drawn, and in the default FRONT view a layer's Z is its screen
    // row - so too coarse a stride shows as stripes. Banding is exactly "a row
    // inside the model with no ink", which is measurable without a reference
    // image.
    //
    // 1000 layers of 0.2mm is 200mm of Z, which auto-fit renders across most of
    // the canvas rather than half of it - the model has to occupy more rows than
    // a bad stride yields samples, or the test passes for the wrong reason. A
    // stride that rounds up gives 250 samples here against ~290 occupied rows.
    const int layers = 1000;
    TempFile file(make_tall_narrow_gcode(layers));

    GCodeStreamingController controller;
    REQUIRE(controller.open_file(file.path()));
    REQUIRE(controller.is_open());
    REQUIRE(controller.get_layer_count() > static_cast<size_t>(ghost_sample_budget(kCanvasH)));

    GCodeLayerRenderer renderer;
    renderer.set_canvas_size(kCanvasW, kCanvasH);
    renderer.set_streaming_controller(&controller);

    GCodeLayerRendererTestAccess::run_ghost_pass(renderer);
    REQUIRE(GCodeLayerRendererTestAccess::ghost_completed(renderer));

    const InkRows ink = scan_ghost_rows(renderer);
    const int first = ink.first, last = ink.last, inked = ink.inked;
    REQUIRE(first >= 0);
    // The model must occupy enough of the canvas for a gap to be meaningful.
    // It does not fill it: auto-fit sizes against the bed, so even 200mm of Z
    // lands on about half the rows. That bounds what this test can prove -
    // the arithmetic guarantee that samples never fall below the row budget is
    // pinned by plan_ghost_sampling's own tests, which check the boundary
    // (budget+1 layers must yield budget+1 samples) directly. What this adds is
    // end-to-end: the real pass, over the real streaming path, renders a
    // contiguous silhouette rather than a comb.
    REQUIRE(last - first > 50);

    const int largest_gap = ink.largest_gap;
    INFO("layers=" << controller.get_layer_count() << " rows " << first << ".." << last
                   << " inked=" << inked << " largest_gap=" << largest_gap);
    CHECK(largest_gap == 0);
}

namespace {

struct FlatPlateRun {
    size_t reads = 0;
    InkRows ink;
};

/// One ghost pass over a 400-layer, 20mm plate on a board that scanned its index
/// at @p index_rate MB/cpu-s.
FlatPlateRun run_flat_plate_ghost(double index_rate) {
    const int layers = 400;
    TempFile file(make_flat_wide_gcode(layers, 0.05));
    auto source = std::make_unique<CountingDataSource>(file.path());
    CountingDataSource* counter = source.get();
    GCodeStreamingController controller;
    REQUIRE(controller.open_source(std::move(source)));
    REQUIRE(controller.get_layer_count() >= static_cast<size_t>(layers - 1));
    controller.set_index_throughput_for_test(index_rate);

    GCodeLayerRenderer renderer;
    renderer.set_canvas_size(kCanvasW, kCanvasH);
    renderer.set_streaming_controller(&controller);
    controller.wait_for_prefetch_idle();
    counter->reset();

    GCodeLayerRendererTestAccess::run_ghost_pass(renderer);
    REQUIRE(GCodeLayerRendererTestAccess::ghost_completed(renderer));
    return {counter->reads(), scan_ghost_rows(renderer)};
}

} // namespace

TEST_CASE("a streamed flat plate's ghost reads layers for the rows it spans, not the canvas",
          "[gcode][ghost][streaming][cost]") {
    // 400 layers of 0.05mm is a 20mm plate across ~180mm of bed: auto-fit makes
    // it width-constrained, so its Z spans a small slice of the canvas, and the
    // canvas rule alone would visit every one of its 400 layers.
    REQUIRE(plan_ghost_sampling(400, /*streaming=*/true, kCanvasH).count == 400);

    const FlatPlateRun fast = run_flat_plate_ghost(kWeakIndexRateMbPerCpuS * 10);
    // A CPU-poor board takes about half the samples.
    const FlatPlateRun slow = run_flat_plate_ghost(kWeakIndexRateMbPerCpuS / 4);
    INFO("fast reads=" << fast.reads << " slow reads=" << slow.reads);
    CHECK(fast.reads <= 400u / 3);
    CHECK(fast.reads >= static_cast<size_t>(kGhostMinModelSamples));
    CHECK(slow.reads < fast.reads);
    CHECK(slow.reads * 3 <= fast.reads * 2);

    // Fewer layers, and still no banding across the plate's front face.
    for (const FlatPlateRun* run : {&fast, &slow}) {
        REQUIRE(run->ink.first >= 0);
        INFO("rows " << run->ink.first << ".." << run->ink.last
                     << " largest_gap=" << run->ink.largest_gap);
        CHECK(run->ink.largest_gap == 0);
    }
}
