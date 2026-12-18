// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

typedef struct _lv_display_t lv_display_t;

namespace helix::ui {

/// Where a saver frame's time goes: the saver's own phases, then LVGL drawing the result.
enum class SaverPhase : uint8_t {
    Evaluate, ///< the simulation: waves, droplets, bubbles
    Scene,    ///< the 3D scene rendered at internal resolution
    Resolve,  ///< the scene composited over its background
    Upscale,  ///< the internal frame scaled to the canvas
    Overlay,  ///< what is drawn over the scene: rim, bubbles, spray, clock
    Frame,    ///< the whole saver frame, all of the above and the rest
    Refresh,  ///< LVGL's refresh of the display, from REFR_START to REFR_READY
    Render,   ///< LVGL drawing the invalidated areas, flushes included
    Flush,    ///< the display driver's flushes: SDL's texture upload and present
    Upload,   ///< within the flush, SDL_UpdateTexture (SDL software driver only)
    Copy,     ///< SDL_RenderClear and SDL_RenderCopy
    Present,  ///< SDL_RenderPresent, which may wait for the GPU or vsync
    kCount,
};

/// Per-phase time over a run of frames. Pure: times are passed in, in nanoseconds.
class SaverPhaseTotals {
  public:
    /// Frames per logged line.
    static constexpr uint32_t kFramesPerLine = 120;

    void add(SaverPhase phase, uint64_t ns) {
        ns_[static_cast<size_t>(phase)] += ns;
        counts_[static_cast<size_t>(phase)]++;
    }
    void end_frame() {
        frames_++;
    }
    bool due() const {
        return frames_ >= kFramesPerLine;
    }
    uint32_t frames() const {
        return frames_;
    }
    /// Mean milliseconds per frame spent in `phase`; 0 before the first frame.
    double mean_ms(SaverPhase phase) const;
    /// How many times `phase` ran over the run: LVGL can refresh, render or flush more or
    /// less often than the saver draws.
    uint32_t count(SaverPhase phase) const {
        return counts_[static_cast<size_t>(phase)];
    }
    /// One line for the run: frames per second over `wall_ns`, the share of one core the
    /// calling thread used over it, each phase's mean per frame, and how often LVGL
    /// refreshed, rendered and flushed.
    std::string format(uint64_t wall_ns, uint64_t thread_cpu_ns) const;
    void reset() {
        ns_.fill(0);
        counts_.fill(0);
        frames_ = 0;
    }

  private:
    std::array<uint64_t, static_cast<size_t>(SaverPhase::kCount)> ns_{};
    std::array<uint32_t, static_cast<size_t>(SaverPhase::kCount)> counts_{};
    uint32_t frames_ = 0;
};

/// True when HELIX_SAVER_PHASES=1 (or, on Android, the system property
/// debug.helix.saver_phases=1); read once.
bool saver_phase_timing_enabled();

/// Adds `ns` to the running saver's totals. Main thread only.
void saver_phase_add(SaverPhase phase, uint64_t ns);

/// Starts timing a run on `display`: hooks LVGL's refresh, render and flush events.
void saver_phase_timing_start(lv_display_t* display);
/// Counts a finished saver frame and logs a line at WARN once every kFramesPerLine frames.
void saver_phase_frame_done();
/// Unhooks the display and drops the partial run.
void saver_phase_timing_stop();

/// Adds the time from construction to destruction to a phase, when timing is on.
class SaverPhaseScope {
  public:
    explicit SaverPhaseScope(SaverPhase phase);
    ~SaverPhaseScope();
    SaverPhaseScope(const SaverPhaseScope&) = delete;
    SaverPhaseScope& operator=(const SaverPhaseScope&) = delete;

  private:
    SaverPhase phase_;
    uint64_t start_ns_ = 0;
};

} // namespace helix::ui
