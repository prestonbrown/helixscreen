// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "motion_probe.h"

#include "display_backend.h"
#include "display_manager.h"
#include "input_settings_manager.h"
#include "lvgl/src/indev/lv_indev_private.h"
#include "print_health_log.h"
#include "refresh_period_hold.h"
#include "remote_pointer.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fcntl.h>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "hv/json.hpp"

namespace helix::remote {

namespace {

/// Longer than this between two frames of one movement is a freeze the user sees.
constexpr double kStallMs = 100.0;
constexpr size_t kMaxFrames = 60000;

struct TouchEvent {
    int64_t t_ns;
    int32_t x;
    int32_t y;
    int32_t pressed;
};

struct Frame {
    int64_t start_ns;
    int64_t ready_ns;
    int64_t touch_ns; ///< when the newest touch LVGL had read was written; 0 before the first
    int32_t offset;   ///< scroll offset drawn
    bool scrolling;   ///< an input device was dragging or throwing
    bool pressed;     ///< the probe's finger was down
};

struct Flick {
    int64_t lift_ns;
    size_t frame; ///< frames recorded when the lift was read
};

struct State {
    bool recording = false;
    lv_display_t* display = nullptr;
    lv_indev_t* indev = nullptr;
    int read_fd = -1;
    TouchEvent last{};
    std::vector<Frame> frames;
    std::vector<double> read_delay_ms;
    std::vector<Flick> lifts;
    PrintHealthSample begin;
    long begin_wakes = 0;
};

State s;

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

double ms(int64_t ns) {
    return static_cast<double>(ns) / 1e6;
}

long main_thread_wakes() {
#ifdef RUSAGE_THREAD
    rusage u{};
    if (getrusage(RUSAGE_THREAD, &u) == 0) {
        return u.ru_nvcsw;
    }
#endif
    return 0;
}

/// Pipe-fed pointer read. Moves collapse into one read; a press or a lift ends it, so
/// neither hides behind what follows, as in the evdev driver.
void read_cb(lv_indev_t* /*indev*/, lv_indev_data_t* data) {
    const int64_t now = now_ns();
    TouchEvent ev;
    while (read(s.read_fd, &ev, sizeof(ev)) == static_cast<ssize_t>(sizeof(ev))) {
        const bool changed = ev.pressed != s.last.pressed;
        s.last = ev;
        if (s.recording) {
            s.read_delay_ms.push_back(ms(now - ev.t_ns));
            if (changed && ev.pressed == 0) {
                s.lifts.push_back({ev.t_ns, s.frames.size()});
            }
        }
        if (changed) {
            data->continue_reading = true;
            break;
        }
    }
    data->point = {s.last.x, s.last.y};
    data->state = s.last.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

void on_render_start(lv_event_t*) {
    if (!s.recording || s.frames.size() >= kMaxFrames) {
        return;
    }
    Frame f{now_ns(), 0, s.last.t_ns, 0, false, s.last.pressed != 0};
    for (lv_indev_t* i = lv_indev_get_next(nullptr); i; i = lv_indev_get_next(i)) {
        if (lv_obj_t* obj = lv_indev_get_scroll_obj(i)) {
            f.scrolling = true;
            f.offset = lv_indev_get_scroll_dir(i) == LV_DIR_HOR ? lv_obj_get_scroll_x(obj)
                                                                : lv_obj_get_scroll_y(obj);
            break;
        }
    }
    s.frames.push_back(f);
}

void on_render_ready(lv_event_t*) {
    if (s.recording && !s.frames.empty() && s.frames.back().ready_ns == 0) {
        s.frames.back().ready_ns = now_ns();
    }
}

double round2(double v) {
    return std::round(v * 100.0) / 100.0;
}

nlohmann::json spread(std::vector<double> v) {
    if (v.empty()) {
        return {{"n", 0}};
    }
    std::sort(v.begin(), v.end());
    const auto at = [&v](double q) {
        return round2(v[static_cast<size_t>(q * static_cast<double>(v.size() - 1) + 0.5)]);
    };
    return {{"n", v.size()}, {"median", at(0.5)}, {"p95", at(0.95)}, {"max", round2(v.back())}};
}

} // namespace

MotionProbe& MotionProbe::instance() {
    static MotionProbe probe;
    return probe;
}

void MotionProbe::start() {
    lv_display_t* disp = lv_display_get_default();
    if (disp != s.display && disp != nullptr) {
        lv_display_add_event_cb(disp, on_render_start, LV_EVENT_RENDER_START, nullptr);
        lv_display_add_event_cb(disp, on_render_ready, LV_EVENT_RENDER_READY, nullptr);
        s.display = disp;
    }
    s.frames.clear();
    s.frames.reserve(4096);
    s.read_delay_ms.clear();
    s.lifts.clear();
    s.begin = read_print_health_sample(disp);
    s.begin_wakes = main_thread_wakes();
    s.recording = true;
}

nlohmann::json MotionProbe::stop() {
    s.recording = false;
    const PrintHealthSample end = read_print_health_sample(s.display);
    const double wall_ns = static_cast<double>(end.wall_ns - s.begin.wall_ns);
    const auto pct = [wall_ns](uint64_t from, uint64_t to) {
        return wall_ns > 0 ? round2(static_cast<double>(to - from) * 100.0 / wall_ns) : 0.0;
    };

    std::vector<double> render_ms;
    std::vector<double> frame_gap_ms;
    std::vector<double> step_gap_ms; // between drawn frames that moved the content
    std::vector<double> drag_gap_ms;
    std::vector<double> glide_gap_ms;
    std::vector<double> touch_age_ms;
    int still_frames = 0; // drawn while scrolling, with the content where it was
    int stalls = 0;
    int64_t last_step_ns = 0;
    for (size_t i = 0; i < s.frames.size(); ++i) {
        const Frame& f = s.frames[i];
        if (f.ready_ns != 0) {
            render_ms.push_back(ms(f.ready_ns - f.start_ns));
        }
        if (f.scrolling && f.pressed && f.ready_ns != 0 && f.touch_ns != 0) {
            touch_age_ms.push_back(ms(f.ready_ns - f.touch_ns));
        }
        if (i == 0) {
            continue;
        }
        const Frame& p = s.frames[i - 1];
        const double gap = ms(f.start_ns - p.start_ns);
        frame_gap_ms.push_back(gap);
        // A new press starts a new movement, whatever the last one left on screen.
        if (!f.scrolling || !p.scrolling || (f.pressed && !p.pressed)) {
            last_step_ns = 0;
            continue;
        }
        if (f.offset == p.offset) {
            ++still_frames;
            continue;
        }
        if (last_step_ns != 0) {
            const double step = ms(f.start_ns - last_step_ns);
            // Under a pixel a frame, content cannot move on every one.
            const bool crawling = !f.pressed && std::abs(f.offset - p.offset) <= 1;
            if (crawling) {
                last_step_ns = f.start_ns;
                continue;
            }
            step_gap_ms.push_back(step);
            (f.pressed ? drag_gap_ms : glide_gap_ms).push_back(step);
            stalls += step > kStallMs ? 1 : 0;
        }
        last_step_ns = f.start_ns;
    }

    // What each flick moved the content after the finger lifted.
    nlohmann::json throws = nlohmann::json::array();
    for (const Flick& lift : s.lifts) {
        if (lift.frame == 0 || lift.frame > s.frames.size() ||
            !s.frames[lift.frame - 1].scrolling) {
            continue;
        }
        size_t end_i = lift.frame - 1;
        while (end_i + 1 < s.frames.size() && s.frames[end_i + 1].scrolling) {
            ++end_i;
        }
        throws.push_back({{"px", s.frames[end_i].offset - s.frames[lift.frame - 1].offset},
                          {"ms", round2(ms(s.frames[end_i].start_ns - lift.lift_ns))}});
    }

    nlohmann::json pacing = nullptr;
    if (const auto* dm = DisplayManager::instance()) {
        const helix::TouchPacer& p = dm->touch_pacer();
        pacing = {{"period_ms", p.period_ms()},
                  {"resting", p.resting()},
                  {"scroll_frame_cpu_ms", round2(p.budget().median_us() / 1000.0)},
                  {"late_pct", p.budget().late_pct()}};
    }

    return {
        {"touch_pacing", pacing},
        {"seconds", round2(wall_ns / 1e9)},
        {"cpu_pct", pct(s.begin.process_cpu_ns, end.process_cpu_ns)},
        {"main_cpu_pct", pct(s.begin.main_thread_cpu_ns, end.main_thread_cpu_ns)},
        {"main_wakes_per_s",
         wall_ns > 0
             ? round2(static_cast<double>(main_thread_wakes() - s.begin_wakes) * 1e9 / wall_ns)
             : 0.0},
        {"frames", s.frames.size()},
        {"render_ms", spread(render_ms)},
        {"frame_gap_ms", spread(frame_gap_ms)},
        {"step_gap_ms", spread(step_gap_ms)},
        {"drag_step_gap_ms", spread(drag_gap_ms)},
        {"glide_step_gap_ms", spread(glide_gap_ms)},
        {"still_frames", still_frames},
        {"stalls", stalls},
        {"stall_over_ms", kStallMs},
        {"touch_read_delay_ms", spread(s.read_delay_ms)},
        {"touch_age_at_frame_ms", spread(touch_age_ms)},
        {"throws", throws},
    };
}

bool MotionProbe::ensure_pointer() {
    if (s.indev != nullptr) {
        return true;
    }
    lv_display_t* disp = lv_display_get_default();
    int fds[2] = {-1, -1};
    if (disp == nullptr || pipe(fds) != 0) {
        return false;
    }
    for (int fd : fds) {
        fcntl(fd, F_SETFL, O_NONBLOCK);
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    s.read_fd = fds[0];
    write_fd_ = fds[1];
    s.indev = lv_indev_create();
    lv_indev_set_type(s.indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s.indev, read_cb);
    lv_indev_set_display(s.indev, disp);
    InputSettingsManager::instance().apply_to_pointer(s.indev);
    if (auto* dm = DisplayManager::instance(); dm != nullptr) {
        // A new device starts at LVGL's default read period.
        helix::apply_refresh_timing(dm->refresh_timing());
        if (dm->backend() != nullptr) {
            dm->backend()->add_input_wake_source(s.indev, s.read_fd);
        }
    }
    lv_indev_add_event_cb(
        s.indev, [](lv_event_t*) { s.indev = nullptr; }, LV_EVENT_DELETE, nullptr);
    return true;
}

void MotionProbe::flick(const FlickScript& f, const std::function<bool()>& keep_going) {
    using namespace std::chrono;
    lv_display_t* disp = s.display != nullptr ? s.display : lv_display_get_default();
    const auto emit = [this, disp](int32_t x, int32_t y, bool pressed) {
        const lv_point_t p = remote_image_to_indev_point(
            lv_display_get_rotation(disp), lv_display_get_original_horizontal_resolution(disp),
            lv_display_get_original_vertical_resolution(disp), x, y);
        const TouchEvent ev{now_ns(), p.x, p.y, pressed ? 1 : 0};
        if (write(write_fd_, &ev, sizeof(ev)) != static_cast<ssize_t>(sizeof(ev))) {
            spdlog::warn("[MotionProbe] touch pipe full, event dropped");
        }
    };
    const int steps = std::max(1, f.ms * f.hz / 1000);
    emit(f.x, f.y, true);
    const auto t0 = steady_clock::now() + milliseconds(f.press_ms);
    int i = 1;
    for (; i <= steps && keep_going(); ++i) {
        std::this_thread::sleep_until(t0 + microseconds(int64_t{1000000} * i / f.hz));
        emit(f.x + f.dx * i / steps, f.y + f.dy * i / steps, true);
    }
    const int done = i - 1;
    std::this_thread::sleep_until(t0 + microseconds(int64_t{1000000} * i / f.hz) +
                                  milliseconds(f.hold_ms));
    emit(f.x + f.dx * done / steps, f.y + f.dy * done / steps, false);
}

} // namespace helix::remote
