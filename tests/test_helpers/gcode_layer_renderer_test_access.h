// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "gcode_layer_renderer.h"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>
#include <utility>

namespace helix {
namespace gcode {

/// Reaches the background ghost pass, which is private because nothing in the
/// app starts it deliberately — render() does, on the first frame after a load.
/// A test that wants to measure what the pass costs has to start it on purpose.
class GCodeLayerRendererTestAccess {
  public:
    /// Run one full ghost pass and block until the worker has finished.
    ///
    /// Waits on the thread's own running flag rather than a timeout: the point
    /// of the measurement is how much work the pass does, so cutting it short
    /// would report a number the pass did not actually stop at.
    static void run_ghost_pass(GCodeLayerRenderer& renderer) {
        renderer.start_background_ghost_render();

        while (renderer.ghost_thread_running_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (renderer.ghost_thread_.joinable()) {
            renderer.ghost_thread_.join();
        }
    }

    /// Start one ghost build and block until the worker has fully exited,
    /// WITHOUT consulting the running flag. run_ghost_pass() spins on that
    /// flag, which is fine when the flag is trusted and a hang when it is the
    /// thing under test. Returns false when no worker was spawned at all (no
    /// layers to draw, or the OS refused the thread).
    static bool start_and_join_ghost_build(GCodeLayerRenderer& renderer) {
        renderer.start_background_ghost_render();
        if (!renderer.ghost_thread_.joinable()) {
            return false;
        }
        renderer.ghost_thread_.join();
        return true;
    }

    /// Block until a ghost build that render() started has exited. Joins the
    /// worker instead of polling its flag against a budget, which a loaded
    /// machine can outlast. No-op when no worker is running.
    static void join_ghost_build(GCodeLayerRenderer& renderer) {
        if (renderer.ghost_thread_.joinable()) {
            renderer.ghost_thread_.join();
        }
    }

    /// True when the pass ran to completion rather than bailing out early.
    static bool ghost_completed(const GCodeLayerRenderer& renderer) {
        return renderer.ghost_thread_ready_.load();
    }

    /// The raw ARGB8888 ghost buffer the pass filled, for a test that wants to
    /// look at the pixels rather than trust a layer count.
    static const uint8_t* ghost_pixels(const GCodeLayerRenderer& renderer) {
        return renderer.ghost_raw_buffer_.get();
    }
    static int ghost_width(const GCodeLayerRenderer& renderer) {
        return renderer.ghost_raw_width_;
    }
    static int ghost_height(const GCodeLayerRenderer& renderer) {
        return renderer.ghost_raw_height_;
    }
    static size_t ghost_stride(const GCodeLayerRenderer& renderer) {
        return renderer.ghost_raw_stride_;
    }

    /// The draw buffer LVGL blits the ghost from, or null when none is published.
    static const lv_draw_buf_t* published_ghost(const GCodeLayerRenderer& renderer) {
        return renderer.ghost_buf_;
    }

    /// One ARGB word of the finished ghost, or 0 outside it / with none built.
    static uint32_t ghost_pixel(const GCodeLayerRenderer& renderer, int x, int y) {
        const uint8_t* px = ghost_pixels(renderer);
        if (!px || x < 0 || y < 0 || x >= ghost_width(renderer) || y >= ghost_height(renderer)) {
            return 0;
        }
        uint32_t word;
        std::memcpy(&word, px + static_cast<size_t>(y) * ghost_stride(renderer) + x * 4u, 4);
        return word;
    }

    /// The per-tool palette every draw path resolves segment colors through.
    /// Private for that reason; a test asking "which color is tool N wearing
    /// now" - after a slicer palette, after AMS overrides, after a retraction -
    /// has no other way to see the answer.
    static const SelectionState& selection(const GCodeLayerRenderer& renderer) {
        return renderer.selection_;
    }

    static const GCodeColorPalette& tool_palette(const GCodeLayerRenderer& renderer) {
        return renderer.tool_palette_;
    }

    /// The fit shape auto_fit() applies. Private because the renderer re-fits
    /// itself when it changes; a test asking "was the viewer's framing pushed
    /// to this renderer" has no other way to see the answer.
    static FitFraming framing(const GCodeLayerRenderer& renderer) {
        return renderer.framing_;
    }

    /// Drive one solid-cache batch directly. render() only reaches this path
    /// after warmup frames with a live canvas; a budget test wants the batch
    /// in isolation, with layers_per_frame_ pinned high so a wall-clock box
    /// is the only thing that can stop the batch early.
    static int render_solid_batch(GCodeLayerRenderer& renderer, int from_layer, int to_layer,
                                  int width, int height) {
        renderer.ensure_cache(width, height);
        return renderer.render_layers_to_cache(from_layer, to_layer);
    }

    /// One ARGB word of the solid cache, or 0 outside it / with no cache.
    static uint32_t cache_pixel(const GCodeLayerRenderer& renderer, int x, int y) {
        const lv_draw_buf_t* buf = renderer.cache_buf_;
        if (!buf || x < 0 || y < 0 || x >= static_cast<int>(buf->header.w) ||
            y >= static_cast<int>(buf->header.h)) {
            return 0;
        }
        uint32_t px;
        std::memcpy(&px, buf->data + static_cast<size_t>(y) * buf->header.stride + x * 4u, 4);
        return px;
    }

    /// Run the silhouette outline pass the way render() does once the solid
    /// cache is complete, so a captured cache looks like what the app shows.
    static void apply_outline(GCodeLayerRenderer& renderer) {
        renderer.apply_ssao();
    }

    /// Pin the adaptive layer count. render_layers_to_cache reads it per call;
    /// adaptation only runs from render(), which the direct-call tests skip.
    static void pin_layers_per_frame(GCodeLayerRenderer& renderer, int layers) {
        renderer.layers_per_frame_ = layers;
    }

    /// Hand the solid-cache batch box a clock of the test's own.
    static void set_batch_clock(GCodeLayerRenderer& renderer,
                                GCodeLayerRenderer::BatchClock clock) {
        renderer.batch_clock_ = clock;
    }

    /// Stop the solid-cache batch box's clock, so a batch runs every layer it
    /// is given however long the host takes to draw them.
    static void freeze_batch_clock(GCodeLayerRenderer& renderer) {
        renderer.batch_clock_ = [] { return std::chrono::steady_clock::time_point{}; };
    }

    /// The layer a batch stopped inside, or -1 when every drawn layer is whole.
    static int partial_layer(const GCodeLayerRenderer& renderer) {
        return renderer.partial_layer_.layer;
    }

    static constexpr size_t segments_per_clock_check() {
        return GCodeLayerRenderer::kSegmentsPerClockCheck;
    }

    static constexpr int solid_batch_budget_ms() {
        return GCodeLayerRenderer::kSolidBatchBudgetMs;
    }

    /// Advance the batch box's clock @p StepMs on every read, so where a batch
    /// stops depends on the reads alone.
    template <int StepMs> static void step_batch_clock(GCodeLayerRenderer& renderer) {
        renderer.batch_clock_ = [] {
            static std::chrono::steady_clock::time_point now{};
            now += std::chrono::milliseconds(StepMs);
            return now;
        };
    }

    /// Layers the ghost worker has drawn and the layers its pass will visit.
    static std::pair<int, int> ghost_layer_progress(const GCodeLayerRenderer& renderer) {
        return {renderer.ghost_layers_done_.load(), renderer.ghost_layers_total_.load()};
    }

    /// Put the worker's shared state where a running pass would have it, so the
    /// progress getter can be read mid-build without racing a real worker.
    static void stage_running_ghost(GCodeLayerRenderer& renderer, int done, int total) {
        renderer.ghost_thread_ready_.store(false);
        renderer.ghost_thread_running_.store(true);
        renderer.ghost_layers_done_.store(done);
        renderer.ghost_layers_total_.store(total);
    }

    static void clear_staged_ghost(GCodeLayerRenderer& renderer) {
        renderer.ghost_thread_running_.store(false);
    }

    /// Switch the projection. Production always draws FRONT; the pick tests use
    /// TOP_DOWN so a click can be named in plain XY millimetres.
    static void set_view_mode(GCodeLayerRenderer& renderer, ViewMode mode) {
        renderer.view_mode_.store(static_cast<int>(mode), std::memory_order_relaxed);
        renderer.bounds_valid_ = false;
    }

    /// The per-segment draw gate, private because every draw path consults it
    /// internally. A test pins its feature-type filtering here.
    static bool renders_segment(const GCodeLayerRenderer& renderer, const ToolpathSegment& seg) {
        return renderer.should_render_segment(seg);
    }
};

} // namespace gcode
} // namespace helix
