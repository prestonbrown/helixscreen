// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_phase_timing.h"

#include "lvgl.h"
#include "screensaver_cpu_clock.h"

#include <spdlog/spdlog.h>

#include <cstdlib>
#include <cstring>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

// The SDL software display driver times its own SDL calls.
#if LV_USE_SDL && !LV_SDL_USE_EGL && !LV_USE_DRAW_SDL
#define HELIX_DISPLAY_SDL_SW_TIMES 1
#else
#define HELIX_DISPLAY_SDL_SW_TIMES 0
#endif

#if HELIX_DISPLAY_SDL_SW_TIMES
// Defined by the SDL software display driver (patches/lvgl_sdl_sw.patch).
extern "C" uint32_t lv_sdl_sw_update_times(lv_display_t* display, uint64_t* upload_ns,
                                           uint64_t* copy_ns, uint64_t* present_ns);
#endif

namespace helix::ui {

namespace {

constexpr const char* kPhaseNames[] = {"evaluate", "scene",  "resolve", "upscale",
                                       "overlay",  "frame",  "refresh", "render",
                                       "flush",    "upload", "copy",    "present"};
static_assert(sizeof(kPhaseNames) / sizeof(kPhaseNames[0]) ==
              static_cast<size_t>(SaverPhase::kCount));

bool read_enabled() {
    const char* env = std::getenv("HELIX_SAVER_PHASES");
    if (env != nullptr) {
        return std::strcmp(env, "1") == 0;
    }
#ifdef __ANDROID__
    char value[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.helix.saver_phases", value) > 0) {
        return std::strcmp(value, "1") == 0;
    }
#endif
    return false;
}

struct Run {
    SaverPhaseTotals totals;
    lv_display_t* display = nullptr;
    uint64_t wall_start_ns = 0;
    uint64_t cpu_start_ns = 0;
    uint64_t refresh_start_ns = 0;
    uint64_t render_start_ns = 0;
    uint64_t flush_start_ns = 0;
    uint32_t sdl_serial = 0;
};

/// Adds the SDL calls of the update the last flush made, once per update.
void add_sdl_update_times([[maybe_unused]] Run& r, [[maybe_unused]] lv_display_t* display) {
#if HELIX_DISPLAY_SDL_SW_TIMES
    uint64_t upload = 0;
    uint64_t copy = 0;
    uint64_t present = 0;
    const uint32_t serial = lv_sdl_sw_update_times(display, &upload, &copy, &present);
    if (serial != 0 && serial != r.sdl_serial) {
        r.sdl_serial = serial;
        r.totals.add(SaverPhase::Upload, upload);
        r.totals.add(SaverPhase::Copy, copy);
        r.totals.add(SaverPhase::Present, present);
    }
#endif
}

Run& current_run() {
    static Run r;
    return r;
}

void begin_window(Run& r) {
    r.totals.reset();
    r.wall_start_ns = read_steady_clock_ns();
    r.cpu_start_ns = read_thread_cpu_ns();
}

void on_display_event(lv_event_t* e) {
    Run& r = current_run();
    const uint64_t now = read_steady_clock_ns();
    switch (lv_event_get_code(e)) {
    case LV_EVENT_REFR_START:
        r.refresh_start_ns = now;
        break;
    case LV_EVENT_REFR_READY:
        if (r.refresh_start_ns != 0) {
            r.totals.add(SaverPhase::Refresh, now - r.refresh_start_ns);
            r.refresh_start_ns = 0;
        }
        break;
    case LV_EVENT_RENDER_START:
        r.render_start_ns = now;
        break;
    case LV_EVENT_RENDER_READY:
        if (r.render_start_ns != 0) {
            r.totals.add(SaverPhase::Render, now - r.render_start_ns);
            r.render_start_ns = 0;
        }
        break;
    case LV_EVENT_FLUSH_START:
        r.flush_start_ns = now;
        break;
    case LV_EVENT_FLUSH_FINISH:
        if (r.flush_start_ns != 0) {
            r.totals.add(SaverPhase::Flush, now - r.flush_start_ns);
            r.flush_start_ns = 0;
        }
        add_sdl_update_times(r, static_cast<lv_display_t*>(lv_event_get_current_target(e)));
        break;
    default:
        break;
    }
}

} // namespace

double SaverPhaseTotals::mean_ms(SaverPhase phase) const {
    if (frames_ == 0) {
        return 0.0;
    }
    return static_cast<double>(ns_[static_cast<size_t>(phase)]) / 1e6 / frames_;
}

std::string SaverPhaseTotals::format(uint64_t wall_ns, uint64_t thread_cpu_ns) const {
    const double wall_s = static_cast<double>(wall_ns) / 1e9;
    std::string line = fmt::format("[SaverPhases] {} frames, {:.1f} fps, main thread {:.0f}% CPU;",
                                   frames_, wall_s > 0.0 ? frames_ / wall_s : 0.0,
                                   wall_ns > 0 ? 100.0 * thread_cpu_ns / wall_ns : 0.0);
    line += " ms per frame:";
    for (size_t i = 0; i < static_cast<size_t>(SaverPhase::kCount); i++) {
        line += fmt::format(" {} {:.2f}", kPhaseNames[i], mean_ms(static_cast<SaverPhase>(i)));
    }
    line += fmt::format("; per second: refreshes {:.1f} renders {:.1f} flushes {:.1f}",
                        wall_s > 0.0 ? count(SaverPhase::Refresh) / wall_s : 0.0,
                        wall_s > 0.0 ? count(SaverPhase::Render) / wall_s : 0.0,
                        wall_s > 0.0 ? count(SaverPhase::Flush) / wall_s : 0.0);
    return line;
}

bool saver_phase_timing_enabled() {
    static const bool enabled = read_enabled();
    return enabled;
}

void saver_phase_add(SaverPhase phase, uint64_t ns) {
    current_run().totals.add(phase, ns);
}

void saver_phase_timing_start(lv_display_t* display) {
    if (!saver_phase_timing_enabled() || display == nullptr) {
        return;
    }
    saver_phase_timing_stop();
    Run& r = current_run();
    r.display = display;
    for (const lv_event_code_t code :
         {LV_EVENT_REFR_START, LV_EVENT_REFR_READY, LV_EVENT_RENDER_START, LV_EVENT_RENDER_READY,
          LV_EVENT_FLUSH_START, LV_EVENT_FLUSH_FINISH}) {
        lv_display_add_event_cb(display, on_display_event, code, &r);
    }
    begin_window(r);
}

void saver_phase_frame_done() {
    if (!saver_phase_timing_enabled()) {
        return;
    }
    Run& r = current_run();
    r.totals.end_frame();
    if (!r.totals.due()) {
        return;
    }
    const uint64_t wall = read_steady_clock_ns() - r.wall_start_ns;
    const uint64_t cpu = read_thread_cpu_ns() - r.cpu_start_ns;
    spdlog::warn("{}", r.totals.format(wall, cpu));
    begin_window(r);
}

void saver_phase_timing_stop() {
    Run& r = current_run();
    if (r.display != nullptr) {
        lv_display_remove_event_cb_with_user_data(r.display, on_display_event, &r);
        r.display = nullptr;
    }
    r.totals.reset();
    r.refresh_start_ns = 0;
    r.render_start_ns = 0;
    r.flush_start_ns = 0;
}

SaverPhaseScope::SaverPhaseScope(SaverPhase phase) : phase_(phase) {
    if (saver_phase_timing_enabled()) {
        start_ns_ = read_steady_clock_ns();
    }
}

SaverPhaseScope::~SaverPhaseScope() {
    if (start_ns_ != 0) {
        saver_phase_add(phase_, read_steady_clock_ns() - start_ns_);
    }
}

} // namespace helix::ui

#endif // HELIX_ENABLE_SCREENSAVER
