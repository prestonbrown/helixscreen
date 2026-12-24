// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "../test_helpers/screensaver_test_access.h"
#include "screensaver_base.h"
#include "screensaver_canvas.h"
#include "screensaver_clock.h"
#include "screensaver_clock_reading.h"
#include "screensaver_clock_saver.h"
#include "screensaver_frame.h"
#include "screensaver_frame_timer.h"
#include "screensaver_overlay.h"
#include "screensaver_pixel_writer.h"
#include "screensaver_sim_saver.h"

#include <iterator>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::ClockPrintPhase;
using helix::ui::DirtyRect;
using helix::ui::kSaverMaxDirtyAreas;
using helix::ui::SaverCanvas;
using helix::ui::SaverFrameTimer;
using helix::ui::SaverOverlay;

namespace {

lv_area_t coords_of(lv_obj_t* obj) {
    lv_obj_update_layout(obj);
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    return area;
}

constexpr uint32_t kProbePeriodsMs[] = {helix::ui::kSaverFastPeriod, 45, 50};

/// A saver that records what the base asks of it.
class ProbeSaver : public helix::ui::SaverBase {
  public:
    ScreensaverType type() const override {
        return ScreensaverType::STARFIELD;
    }
    using SaverBase::apply_level;

    std::optional<lv_color_format_t> format = LV_COLOR_FORMAT_XRGB8888;
    bool refuse = false;
    bool defer_levels = false;
    bool canvas_at_start = false;
    size_t level_at_start = 99;
    uint32_t first_random = 0;
    std::vector<std::string> calls;
    std::vector<uint32_t> frame_dts;
    std::vector<DirtyRect> frame_dirty;
    std::vector<size_t> level_requests;

  protected:
    std::optional<lv_color_format_t> canvas_format() const override {
        return format;
    }
    bool on_start() override {
        calls.emplace_back("start");
        canvas_at_start = canvas().obj() != nullptr;
        level_at_start = level();
        first_random = rng()();
        return !refuse;
    }
    void on_frame(uint32_t dt_ms, std::vector<DirtyRect>& dirty) override {
        calls.emplace_back("frame");
        frame_dts.push_back(dt_ms);
        dirty = frame_dirty;
    }
    void on_stop() override {
        calls.emplace_back("stop");
    }
    size_t ladder_size() const override {
        return std::size(kProbePeriodsMs);
    }
    uint32_t ladder_period_ms(size_t level) const override {
        return kProbePeriodsMs[level];
    }
    void on_level_request(size_t level) override {
        level_requests.push_back(level);
        if (!defer_levels) {
            apply_level(level);
        }
    }
};

} // namespace

// SaverOverlay

TEST_CASE_METHOD(LVGLTestFixture,
                 "a saver overlay is an opaque black touch-absorbing child of the top layer",
                 "[screensaver][screensaver_parts]") {
    SaverOverlay overlay;
    overlay.create();
    lv_obj_t* obj = overlay.obj();
    REQUIRE(obj != nullptr);
    CHECK(lv_obj_get_parent(obj) == lv_layer_top());
    CHECK(lv_obj_get_style_bg_opa(obj, LV_PART_MAIN) == LV_OPA_COVER);
    CHECK(lv_color_eq(lv_obj_get_style_bg_color(obj, LV_PART_MAIN), lv_color_black()));
    CHECK(lv_obj_is_clickable(obj));
    CHECK_FALSE(lv_obj_is_scrollable(obj));

    overlay.make_transparent();
    CHECK(lv_obj_get_style_bg_opa(obj, LV_PART_MAIN) == LV_OPA_TRANSP);

    overlay.destroy();
    CHECK(overlay.obj() == nullptr);
    // Deleted on a later timer pass, hidden until then.
    CHECK(lv_obj_is_hidden(obj));
}

// SaverCanvas

TEST_CASE_METHOD(LVGLTestFixture,
                 "a saver canvas layer session invalidates only the areas it marked",
                 "[screensaver][screensaver_parts]") {
    SaverOverlay overlay;
    overlay.create();
    SaverCanvas canvas;
    REQUIRE(canvas.create(overlay.obj(), 200, 100, LV_COLOR_FORMAT_ARGB8888));
    const lv_area_t coords = coords_of(canvas.obj());
    helix::test::InvalidatedAreas invalidated(lv_obj_get_display(canvas.obj()));

    lv_layer_t layer;
    canvas.begin_layer(&layer);
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = lv_color_white();
    dsc.bg_opa = LV_OPA_COVER;
    const lv_area_t rect = {10, 20, 29, 39};
    lv_draw_rect(&layer, &dsc, &rect);
    canvas.mark_dirty(10, 20, 29, 39);
    canvas.finish_layer(&layer);

    REQUIRE(invalidated.areas.size() == 1);
    CHECK(invalidated.areas[0].x1 == coords.x1 + 10);
    CHECK(invalidated.areas[0].y1 == coords.y1 + 20);
    CHECK(invalidated.areas[0].x2 == coords.x1 + 29);
    CHECK(invalidated.areas[0].y2 == coords.y1 + 39);
    // The session drew the rect into the buffer.
    const uint8_t* px = canvas.data() + 25 * static_cast<size_t>(canvas.stride()) + 15 * 4;
    CHECK(px[0] == 0xFF);
    CHECK(px[1] == 0xFF);
    CHECK(px[2] == 0xFF);
    canvas.release();
    overlay.destroy();
}

// SaverFrameTimer

TEST_CASE_METHOD(LVGLTestFixture,
                 "a saver frame timer reports elapsed time, keeps it across a period change and "
                 "is neutered by a cancel",
                 "[screensaver][screensaver_parts]") {
    SaverFrameTimer timer;
    std::vector<uint32_t> dts;
    timer.start(20, [&](uint32_t dt_ms) { dts.push_back(dt_ms); });
    lv_timer_t* raw = timer.timer();
    REQUIRE(raw != nullptr);
    CHECK(raw->period == 20);

    lv_tick_inc(25);
    fire_timer(raw);
    lv_tick_inc(10);
    timer.set_period(33);
    CHECK(raw->period == 33);
    lv_tick_inc(15);
    fire_timer(raw);
    CHECK(dts == std::vector<uint32_t>{25, 25});

    timer.cancel();
    CHECK(timer.timer() == nullptr);
    // lv_timer_cancel_safe() clears the callback; lv_timer_handler deletes the timer later.
    CHECK(raw->timer_cb == nullptr);
}

// SaverBase

TEST_CASE_METHOD(LVGLTestFixture, "a saver that refuses to start leaves nothing running",
                 "[screensaver][screensaver_parts]") {
    ProbeSaver saver;
    saver.refuse = true;

    saver.start();

    CHECK_FALSE(saver.is_active());
    CHECK(SaverTestAccess::timer(saver) == nullptr);
    CHECK(SaverTestAccess::overlay(saver) == nullptr);
    CHECK(SaverTestAccess::canvas(saver) == nullptr);
    CHECK(SaverTestAccess::draw_buf_size(saver) == 0);
    CHECK(saver.calls == std::vector<std::string>{"start"});
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "stopping a saver cancels its timer, hides and frees its canvas, and queues its overlay",
    "[screensaver][screensaver_parts]") {
    ProbeSaver saver;
    saver.start();
    REQUIRE(saver.is_active());
    lv_obj_t* canvas = SaverTestAccess::canvas(saver);
    lv_obj_t* overlay = SaverTestAccess::overlay(saver);
    lv_timer_t* timer = SaverTestAccess::timer(saver);

    saver.stop();

    CHECK_FALSE(saver.is_active());
    CHECK(timer->timer_cb == nullptr);
    CHECK(SaverTestAccess::timer(saver) == nullptr);
    CHECK(lv_obj_is_hidden(canvas));
    CHECK(SaverTestAccess::draw_buf_size(saver) == 0);
    CHECK(SaverTestAccess::overlay(saver) == nullptr);
    CHECK(lv_obj_is_hidden(overlay));
    CHECK(saver.calls == std::vector<std::string>{"start", "stop"});
}

// A saver whose dirty areas cover nearly the whole canvas is cheaper to invalidate whole: a
// double-buffered display syncs whatever the partial invalidation left out, strip by strip,
// on every frame. Coverage counts covered pixels: each area is rendered and flushed on its
// own, so scattered small areas cost their sum however far apart they lie.
static_assert(helix::ui::covers_whole_canvas(helix::ui::DirtyRect{0, 0, 799, 479}, 800, 480),
              "a full-canvas box covers the canvas");
static_assert(!helix::ui::covers_whole_canvas(helix::ui::DirtyRect{0, 0, 4, 4}, 800, 480),
              "a 5x5 box does not cover the canvas");

TEST_CASE_METHOD(LVGLTestFixture,
                 "a saver canvas keeps scattered dirty boxes as separate small areas",
                 "[screensaver][screensaver_parts]") {
    SaverOverlay overlay;
    overlay.create();
    SaverCanvas canvas;
    REQUIRE(canvas.create(overlay.obj(), 800, 480, LV_COLOR_FORMAT_XRGB8888));
    // Invalidations are clipped to the object's coords, which a layout pass computes.
    lv_obj_update_layout(canvas.obj());
    helix::test::InvalidatedAreas invalidated(lv_obj_get_display(canvas.obj()));

    // The two boxes span the whole canvas between them.
    std::vector<DirtyRect> dirty = {{0, 0, 4, 4}, {795, 475, 799, 479}};
    canvas.invalidate(dirty);

    REQUIRE(invalidated.areas.size() == 2);
    for (const lv_area_t& a : invalidated.areas) {
        CHECK(lv_area_get_size(&a) == 25);
    }
    canvas.release();
    overlay.destroy();
}

// Shared frame helpers

TEST_CASE("reduce_dirty promotes a near-full list to the whole frame and leaves a small one",
          "[screensaver][screensaver_parts]") {
    std::vector<DirtyRect> nearly_all{{0, 0, 99, 94}};
    helix::ui::reduce_dirty(nearly_all, kSaverMaxDirtyAreas, 100, 100);
    CHECK(nearly_all == std::vector<DirtyRect>{DirtyRect::whole(100, 100)});
    std::vector<DirtyRect> little{{0, 0, 9, 9}};
    helix::ui::reduce_dirty(little, kSaverMaxDirtyAreas, 100, 100);
    CHECK(little == std::vector<DirtyRect>{{0, 0, 9, 9}});
}

// SimSaver, ClockSaver and the clock text decisions

namespace {

struct ProbeLevel {
    uint32_t period_ms;
};
constexpr ProbeLevel kProbeSimLevels[] = {{helix::ui::kSaverFastPeriod}, {33}, {50}};

/// What the probe sims were asked to do, in order.
std::vector<std::string>& sim_calls() {
    static std::vector<std::string> calls;
    return calls;
}

/// A clock sim: draws from the frame, the rng, the level and a clock reading.
struct ProbeClockSim {
    static constexpr const auto& kLevels = kProbeSimLevels;

    void init(helix::ui::FrameTarget& /*frame*/, std::minstd_rand& /*rng*/, size_t level,
              const helix::ui::ClockReading& reading) {
        sim_calls().push_back("init " + std::to_string(level) + " at " +
                              std::to_string(reading.time.minute));
    }
    void step(uint32_t dt_ms, helix::ui::FrameTarget& /*frame*/, std::minstd_rand& /*rng*/,
              const helix::ui::ClockReading& reading, std::vector<DirtyRect>& dirty) {
        sim_calls().push_back("step " + std::to_string(dt_ms) + " at " +
                              std::to_string(reading.time.minute));
        dirty.push_back({0, 0, 9, 9});
        dirty.push_back({20, 20, 29, 29});
    }
    void request_level(size_t /*level*/) {}
    void clear() {
        sim_calls().push_back("clear");
    }
};

class ProbeClockSaver : public helix::ui::ClockSaver<ProbeClockSim> {
  public:
    ScreensaverType type() const override {
        return ScreensaverType::AQUA;
    }
    std::vector<std::vector<DirtyRect>> unders;
    int resets = 0;
    std::string first_line;

  protected:
    std::optional<lv_color_format_t> canvas_format() const override {
        return helix::ui::kLvDrawCanvasFormat;
    }
    void draw_clock_text(const std::vector<DirtyRect>& under,
                         std::vector<DirtyRect>& dirty) override {
        unders.push_back(under);
        first_line = clock_lines_now().first;
        dirty.push_back({40, 40, 41, 41});
    }
    void reset_clock_text() override {
        resets++;
    }
};

/// A scene sim that reads the print: records the mode each call saw.
struct ProbeReadingSim {
    static constexpr const auto& kLevels = kProbeSimLevels;

    void init(helix::ui::FrameTarget& /*frame*/, std::minstd_rand& /*rng*/, size_t /*level*/,
              const helix::ui::ClockReading& reading) {
        modes.push_back(reading.mode);
    }
    void step(uint32_t /*dt_ms*/, helix::ui::FrameTarget& /*frame*/, std::minstd_rand& /*rng*/,
              const helix::ui::ClockReading& reading, std::vector<DirtyRect>& /*dirty*/) {
        modes.push_back(reading.mode);
    }
    void request_level(size_t /*level*/) {}
    void clear() {
        modes.clear();
    }

    std::vector<helix::ui::ClockMode> modes;
};

class ProbeReadingSaver : public helix::ui::SimSaver<ProbeReadingSim> {
  public:
    ScreensaverType type() const override {
        return ScreensaverType::HYPERSPACE;
    }

  protected:
    std::optional<lv_color_format_t> canvas_format() const override {
        return helix::ui::kSaverBuildCanvasFormat;
    }
};

helix::ui::ClockInput input_at(int32_t seconds_of_day) {
    helix::ui::ClockInput in;
    in.seconds_of_day = seconds_of_day;
    in.date = {2026, 10, 16, 5};
    return in;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "a scene saver reads the print a frame before the card would",
                 "[screensaver][screensaver_parts]") {
    using helix::ui::ClockMode;
    ProbeReadingSaver ss;
    ScreensaverStopOnExit<ProbeReadingSaver> stop_on_exit{ss};
    helix::ui::ClockInput reported;
    ss.set_input_source([&reported] { return reported; });
    ss.start();
    REQUIRE(ss.is_active());
    advance_saver(ss, 33);
    CHECK(ss.sim().modes == std::vector<ClockMode>{ClockMode::CLOCK, ClockMode::CLOCK});
    CHECK_FALSE(ss.print_card_shown());

    // The frame the source turns PRINTING, the sim draws it, and the card agrees.
    reported.print = {ClockPrintPhase::PRINTING, -1, 12};
    advance_saver(ss, 33);
    REQUIRE(ss.sim().modes.size() == 3);
    CHECK(ss.sim().modes.back() == ClockMode::PROGRESS);
    CHECK(ss.print_card_shown());
    CHECK(ss.print_card_face().mode == ClockMode::PROGRESS);

    // A saver started mid-print opens on the print.
    ss.stop();
    ss.start();
    REQUIRE(ss.is_active());
    CHECK(ss.sim().modes == std::vector<ClockMode>{ClockMode::PROGRESS});
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a clock saver steps its clock from its source and redraws text over what changed",
                 "[screensaver][screensaver_parts]") {
    ProbeClockSaver ss;
    ScreensaverStopOnExit<ProbeClockSaver> stop_on_exit{ss};
    Screensaver& as_saver = ss;
    CHECK(as_saver.clock_input_sink() == static_cast<helix::ui::ClockInputSink*>(&ss));
    int32_t now = helix::test::hms(10, 8, 59);
    ss.set_input_source([&now] { return input_at(now); });
    sim_calls().clear();
    ss.start();
    REQUIRE(ss.is_active());
    CHECK(sim_calls() == std::vector<std::string>{"clear", "init 0 at 8"});
    CHECK(ss.resets == 1);
    REQUIRE(ss.unders.size() == 1);
    CHECK(ss.unders[0].empty());
    CHECK_FALSE(ss.first_line.empty());
    CHECK(ss.clock().reading().time.minute == 8);

    now = helix::test::hms(10, 9, 0);
    sim_calls().clear();
    advance_saver(ss, 400);
    CHECK(sim_calls() == std::vector<std::string>{"step 400 at 9"});
    REQUIRE(ss.unders.size() == 2);
    // The text sees exactly what the sim repainted, not its own boxes.
    CHECK(ss.unders[1] == std::vector<DirtyRect>{{0, 0, 9, 9}, {20, 20, 29, 29}});

    sim_calls().clear();
    ss.stop();
    CHECK(sim_calls() == std::vector<std::string>{"clear"});
    CHECK(ss.resets == 2);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a label needs drawing when its text or box changes or a repaint crosses it",
                 "[screensaver][screensaver_parts]") {
    SaverCanvas canvas;
    REQUIRE(canvas.create(lv_screen_active(), 200, 80, helix::ui::kLvDrawCanvasFormat));
    helix::ui::SaverLabel label;
    const DirtyRect box{20, 20, 119, 49};
    CHECK(label.needs_draw("12:34", box, {}));
    std::vector<DirtyRect> dirty;
    REQUIRE(label.draw(canvas, "12:34", box, {255, 255, 255}, LV_OPA_COVER, LV_TEXT_ALIGN_LEFT, {},
                       dirty));
    CHECK_FALSE(label.needs_draw("12:34", box, {}));
    CHECK_FALSE(label.needs_draw("12:34", box, {{150, 0, 160, 10}}));
    CHECK(label.needs_draw("12:34", box, {{100, 40, 130, 60}}));
    CHECK(label.needs_draw("12:35", box, {}));
    CHECK(label.needs_draw("12:34", {21, 20, 120, 49}, {}));
    // A halo reaches past the box, so a repaint beside it counts.
    label.set_halo({{0, 0, 0}, LV_OPA_50, 4});
    CHECK(label.needs_draw("12:34", box, {{122, 30, 124, 32}}));
    CHECK_FALSE(label.needs_draw("12:34", box, {{125, 30, 127, 32}}));
    dirty.clear();
    CHECK_FALSE(label.draw(canvas, "12:34", box, {255, 255, 255}, LV_OPA_COVER, LV_TEXT_ALIGN_LEFT,
                           {{150, 0, 160, 10}}, dirty));
    CHECK(dirty.empty());
    canvas.release();
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a label too wide for its box draws nothing outside the dirty area",
                 "[screensaver][screensaver_parts]") {
    SaverCanvas canvas;
    REQUIRE(canvas.create(lv_screen_active(), 320, 80, helix::ui::kLvDrawCanvasFormat));
    helix::ui::SaverLabel label;
    label.set_halo({{0, 0, 0}, LV_OPA_50, 4});
    const DirtyRect box{100, 20, 139, 49};
    // A long translated date: far wider than a 40 px box even in the smallest font.
    const std::string text = "Воскресенье, тридцатое сентября две тысячи двадцать шестого года";
    std::vector<DirtyRect> dirty;
    REQUIRE(label.draw(canvas, text, box, {255, 255, 255}, LV_OPA_COVER, LV_TEXT_ALIGN_CENTER, {},
                       dirty));
    REQUIRE(dirty.size() == 1);
    const helix::ui::PixelWriter reader(canvas.frame());
    size_t inside = 0;
    size_t outside = 0;
    for (int32_t y = 0; y < canvas.height(); y++) {
        for (int32_t x = 0; x < canvas.width(); x++) {
            const helix::ui::Rgb c = reader.get(x, y);
            if (c.r == 0 && c.g == 0 && c.b == 0) {
                continue;
            }
            const bool in =
                x >= dirty[0].x1 && x <= dirty[0].x2 && y >= dirty[0].y1 && y <= dirty[0].y2;
            (in ? inside : outside)++;
        }
    }
    CHECK(inside > 0);
    CHECK(outside == 0);
    canvas.release();
}

#endif // HELIX_ENABLE_SCREENSAVER
