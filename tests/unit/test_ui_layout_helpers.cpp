// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 356C LLC

#include "ui_breakpoint.h"
#include "ui_panel_controls.h"
#include "ui_search_debounce.h"
#include "ui_split_button.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/log_capture.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "grid_layout.h"
#include "helix-xml/src/xml/parsers/lv_xml_responsive_grid_parser.h"
#include "lvgl/lvgl.h"
#include "lvgl/src/core/lv_obj_draw_private.h" // ext draw size: the snapshot's margin
#include "panel_widget_registry.h"
#include "tap_lockout.h"

#include <cstdlib>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::SearchDebounce;
using helix::ui::TapLockout;

// Where <responsive_grid> (lib/helix-xml) places its children on this
//        app's display config. The column rule itself is tested in helix-xml's
//        own suite, which by its rules asserts no placed geometry.

// TEST_MIRROR_OK: the widget under test is lib/helix-xml's, included below; this file pins its
// placement on the app's display config

namespace {

struct Geom {
    int32_t x, y, w, h;
};

struct Fit {
    int32_t cols, col_w;
    bool operator==(const Fit& o) const {
        return cols == o.cols && col_w == o.col_w;
    }
};

Fit seat_fit_of(lv_obj_t* grid) {
    const lv_xml_grid_fit_t f = lv_xml_responsive_grid_get_fit(grid);
    return {f.cols, f.col_w};
}

Geom geom_in(lv_obj_t* grid, lv_obj_t* child) {
    return {lv_obj_get_x(child) - lv_obj_get_style_pad_left(grid, LV_PART_MAIN),
            lv_obj_get_y(child) - lv_obj_get_style_pad_top(grid, LV_PART_MAIN),
            lv_obj_get_width(child), lv_obj_get_height(child)};
}

lv_obj_t* make_grid(lv_obj_t* parent, std::vector<const char*> attrs) {
    attrs.push_back(nullptr);
    attrs.push_back(nullptr);
    auto* grid = static_cast<lv_obj_t*>(lv_xml_create(parent, "responsive_grid", attrs.data()));
    REQUIRE(grid != nullptr);
    return grid;
}

lv_obj_t* add_item(lv_obj_t* grid, int32_t h) {
    lv_obj_t* item = lv_obj_create(grid);
    lv_obj_set_size(item, 40, h); // the grid overrides the width
    return item;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "responsive_grid places children in fitted columns",
                 "[responsive_grid]") {
    lv_obj_t* grid = make_grid(test_screen(), {"width", "500", "min_col_width", "150",
                                               "style_pad_column", "10", "style_pad_row", "6"});
    std::vector<lv_obj_t*> items;
    for (int32_t h : {30, 50, 40, 20, 25}) {
        items.push_back(add_item(grid, h));
    }
    lv_obj_update_layout(test_screen());

    // Three columns of 160: row 1 is as tall as its tallest item (50).
    CHECK(geom_in(grid, items[0]).x == 0);
    CHECK(geom_in(grid, items[1]).x == 170);
    CHECK(geom_in(grid, items[2]).x == 340);
    for (lv_obj_t* item : items) {
        CHECK(lv_obj_get_width(item) == 160);
    }
    CHECK(geom_in(grid, items[0]).y == 0);
    CHECK(geom_in(grid, items[2]).y == 0);
    // The short last row keeps the column width and starts at the left.
    CHECK(geom_in(grid, items[3]).x == 0);
    CHECK(geom_in(grid, items[3]).y == 56);
    CHECK(geom_in(grid, items[4]).x == 170);
    // Content height: 50 + 6 + 25.
    CHECK(lv_obj_get_content_height(grid) == 81);
    CHECK(seat_fit_of(grid) == Fit{3, 160});

    SECTION("a hidden child leaves no hole") {
        lv_obj_set_hidden(items[1], true);
        lv_obj_update_layout(test_screen());
        CHECK(geom_in(grid, items[2]).x == 170);
        CHECK(geom_in(grid, items[3]).x == 340);
        CHECK(geom_in(grid, items[4]).x == 0);
        CHECK(geom_in(grid, items[4]).y == 46); // row 1 is now 40 tall
    }
    SECTION("narrowing the grid reflows it") {
        lv_obj_set_width(grid, 320);
        lv_obj_update_layout(test_screen());
        CHECK(seat_fit_of(grid) == Fit{2, 155});
        CHECK(geom_in(grid, items[2]).x == 0);
        CHECK(geom_in(grid, items[2]).y == 56);
        CHECK(lv_obj_get_width(items[4]) == 155);
    }
    SECTION("a child the grid stops placing gets its own width back") {
        lv_obj_set_ignore_layout(items[0], true);
        lv_obj_update_layout(test_screen());
        CHECK(lv_obj_get_width(items[0]) == 40);
        CHECK(geom_in(grid, items[1]).x == 0);
    }
    SECTION("a deleted child closes up") {
        lv_obj_delete(items[0]);
        lv_obj_update_layout(test_screen());
        CHECK(geom_in(grid, items[1]).x == 0);
        CHECK(geom_in(grid, items[3]).x == 340);
        CHECK(geom_in(grid, items[3]).y == 0);
        CHECK(geom_in(grid, items[4]).x == 0);
        CHECK(geom_in(grid, items[4]).y == 56);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "responsive_grid fit_items shares the row among few items",
                 "[responsive_grid]") {
    lv_obj_t* grid = make_grid(test_screen(), {"width", "500", "min_col_width", "100", "fit_items",
                                               "true", "style_pad_column", "10"});
    lv_obj_t* a = add_item(grid, 30);
    lv_obj_t* b = add_item(grid, 30);
    lv_obj_update_layout(test_screen());
    CHECK(lv_obj_get_width(a) == 245);
    CHECK(geom_in(grid, b).x == 255);

    SECTION("max_cols caps a long list") {
        lv_obj_t* capped = make_grid(test_screen(), {"width", "500", "min_col_width", "100",
                                                     "max_cols", "2", "style_pad_column", "10"});
        for (int i = 0; i < 5; ++i) {
            add_item(capped, 30);
        }
        lv_obj_update_layout(test_screen());
        CHECK(seat_fit_of(capped) == Fit{2, 245});
    }
}

// grow_span_to_fit finds the nearest span a widget can actually draw.
//
// The resize clamp and the load path both ask this, so a break here reaches
// both.

namespace {

/// One cell = 2 tracks of 50px with a 4px gutter, so span 2 is 104px.
constexpr CellMetrics kMetrics{50.0f, 50.0f, 4};

/// Accepts any box at least `min_w` x `min_h`. Monotonic, as fits_at must be.
auto min_box(int min_w, int min_h) {
    return [min_w, min_h](int w, int h) { return w >= min_w && h >= min_h; };
}

} // namespace

TEST_CASE("growth stops at the registry maximum", "[span_fit][1559]") {
    // Nothing this widget can be given is wide enough; it must stop at max
    // rather than loop or run past the grid.
    auto [c, r] = grow_span_to_fit(min_box(100000, 1), 2, 2, 8, 8, 2, 2, kMetrics);
    CHECK(c == 8);
    CHECK(r == 8);
}

// seat_grown_span: where a grown widget may sit without taking a neighbour's
// tracks. Run with: ./build/bin/helix-tests "[seat_grown]"

namespace {

bool overlaps(const TrackRect& a, const TrackRect& b) {
    return a.col < b.col + b.colspan && b.col < a.col + a.colspan && a.row < b.row + b.rowspan &&
           b.row < a.row + a.rowspan;
}

/// Accepts a candidate that stays clear of every rectangle in @p taken.
auto clear_of(std::vector<TrackRect> taken) {
    return [taken](const TrackRect& c) {
        for (const auto& t : taken) {
            if (overlaps(c, t)) {
                return false;
            }
        }
        return true;
    };
}

} // namespace

TEST_CASE("seat_grown_span: the shifted origin lands on the snap step", "[span_fit][seat_grown]") {
    // A whole-cell widget grown 2 -> 4 against the right edge shifts by 2, never 1.
    const TrackRect saved{2, 0, 2, 2};
    const auto r = seat_grown_span(saved, 4, 2, 4, 4, 2, 2, clear_of({}));
    CHECK(r.col == 0);
    CHECK(r.colspan == 4);
}

// Every authored registry span fits the narrowest grid and keeps to whole cells.

TEST_CASE("registry spans: no authored span exceeds the narrowest grid",
          "[widget_def][span_bands]") {
    // A widget wider or taller at its declared MINIMUM than the grid is
    // TooLargeForGrid and gets disabled at boot with a toast. 272x480 is the
    // narrowest column axis of any shipping panel.
    auto d = GridLayout::get_dimensions(UiBreakpoint::Micro, 264, 394);
    REQUIRE(d.cols == 8);
    REQUIRE(d.rows == 12);

    for (const auto& def : get_all_widget_defs()) {
        INFO("widget " << def.id << " min " << def.effective_min_colspan() << "x"
                       << def.effective_min_rowspan() << " on a " << d.cols << "x" << d.rows
                       << " grid");
        CHECK(def.effective_min_colspan() <= d.cols);
        CHECK(def.effective_min_rowspan() <= d.rows);
    }
}

TEST_CASE("registry spans: a whole-cell widget spans a whole number of cells",
          "[widget_def][span_bands]") {
    // Edit mode snaps a widget with no half-cell flag to a TRACKS_PER_CELL step
    // on that axis (GridEditMode::snap_step_for), and the lattice only draws a
    // drop target on those boundaries. An authored odd span would therefore be a
    // size the user can never restore after one drag.
    constexpr int cell = GridLayout::TRACKS_PER_CELL;
    for (const auto& def : get_all_widget_defs()) {
        INFO("widget " << def.id);
        if (!def.supports_half_col) {
            CHECK(def.colspan % cell == 0);
            CHECK(def.effective_min_colspan() % cell == 0);
            CHECK(def.effective_max_colspan() % cell == 0);
        }
        if (!def.supports_half_row) {
            CHECK(def.rowspan % cell == 0);
            CHECK(def.effective_min_rowspan() % cell == 0);
            CHECK(def.effective_max_rowspan() % cell == 0);
        }
    }
}

/// Registers the real ui_split_button widget, so it is built from XML.
class SplitButtonXmlFixture : public XMLTestFixture {
  public:
    SplitButtonXmlFixture() : XMLTestFixture() {
        ui_split_button_init();
    }
};

// ui_split_button_create() defers a label-width computation that reads the widget, and
// a panel teardown can delete the widget first (#980). A freed lv_obj sits in LVGL's own
// pool where no sanitizer sees it, so the checks read the log: the widget-safe guard
// says it skipped, and the body never reports a width.
TEST_CASE_METHOD(SplitButtonXmlFixture,
                 "split_button: deferred label-width callback is safe after widget delete (#980)",
                 "[split_button][crash][980]") {
    const char* attrs[] = {"text", "Preheat", "options", "PLA\nPETG\nABS", nullptr};
    auto* sb = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ui_split_button", attrs));
    REQUIRE(sb != nullptr);

    // The deferral must still be pending - it is the whole subject of the test.
    // If something drained the queue during create there is nothing left to skip
    // and both checks below would pass vacuously.
    REQUIRE(helix::ui::UpdateQueue::instance().pending_count() > 0);

    // Delete the widget while the label-width deferral is still pending,
    // simulating the panel teardown seen in the crash crumbs.
    lv_obj_delete(sb);

    // Fire both deferral mechanisms: the raw LVGL async queue (unfixed path,
    // pumped via the test-safe handler that fires one-shot lv_async_call timers)
    // and the UpdateQueue (fixed, widget-safe path).
    std::string captured;
    {
        helix::TextLogCapture capture;
        lv_timer_handler_safe();
        helix::ui::UpdateQueue::instance().drain();
        captured = capture.get_captured();
    }

    INFO("captured log:\n" << captured);

    // The guard saw an invalid widget and dropped the callback.
    CHECK(captured.find("Widget-safe guard: widget destroyed") != std::string::npos);

    // ...and the callback body never ran against the freed widget.
    CHECK(captured.find("[ui_split_button] Label width set to") == std::string::npos);
}

TEST_CASE_METHOD(SplitButtonXmlFixture,
                 "split_button: an open dropdown's overlay goes with the widget after a disarm",
                 "[split_button][lifetime]") {
    // The open dropdown puts a click-catching overlay on the screen, outside the
    // widget's own tree, so only the widget's DELETE hook can remove it. A
    // closing modal nulls user_data on every object in its dialog first; the
    // hook must not depend on that slot to find what it owns.
    lv_obj_t* screen = lv_screen_active();
    const uint32_t before = lv_obj_get_child_count(screen);
    const char* attrs[] = {"text", "Preheat", "options", "PLA\nPETG\nABS", nullptr};
    auto* sb = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ui_split_button", attrs));
    REQUIRE(sb != nullptr);
    helix::ui::UpdateQueue::instance().drain();

    const uint32_t closed_children = lv_obj_get_child_count(screen);
    lv_obj_t* arrow_btn = lv_obj_get_child(sb, 2);
    REQUIRE(arrow_btn != nullptr);
    lv_obj_send_event(arrow_btn, LV_EVENT_CLICKED, nullptr);
    REQUIRE(lv_obj_get_child_count(screen) > closed_children);

    std::vector<lv_obj_t*> tree{sb};
    for (size_t i = 0; i < tree.size(); ++i) {
        lv_obj_set_user_data(tree[i], nullptr);
        for (uint32_t c = 0; c < lv_obj_get_child_count(tree[i]); ++c) {
            tree.push_back(lv_obj_get_child(tree[i], c));
        }
    }
    lv_obj_delete(sb);
    CHECK(lv_obj_get_child_count(screen) == before);
}

// A slider's fill starts at its track's end. Side padding on a slider is the
// knob's room past the track's ends: the fill and the knob's travel start
// inside it, so the track must start there too, or a strip of bare track shows
// before the fill. Read from the drawn pixels along the slider's centre line.

namespace {

struct CentreLine {
    int track_start = -1; ///< First fully opaque pixel, in slider coordinates
    lv_color_t first;     ///< Its colour
    lv_color_t last;      ///< The last fully opaque pixel's colour
};

/// The slider drawn on its own, read along its centre row.
CentreLine read_centre_line(lv_obj_t* slider) {
    lv_obj_update_layout(lv_obj_get_screen(slider));
    lv_draw_buf_t* snap = lv_snapshot_take(slider, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(snap != nullptr);
    const int32_t ext = lv_obj_get_ext_draw_size(slider);
    const uint32_t y = static_cast<uint32_t>(ext + lv_obj_get_height(slider) / 2);
    REQUIRE(y < snap->header.h);
    const uint8_t* row = snap->data + y * snap->header.stride;
    CentreLine out;
    for (uint32_t x = 0; x < snap->header.w; ++x) {
        const uint8_t* px = row + x * 4; // B, G, R, A
        if (px[3] != 0xFF) {
            continue;
        }
        const lv_color_t c = lv_color_make(px[2], px[1], px[0]);
        if (out.track_start < 0) {
            out.track_start = static_cast<int>(x) - ext;
            out.first = c;
        }
        out.last = c;
    }
    lv_draw_buf_destroy(snap);
    return out;
}

bool near(lv_color_t a, lv_color_t b) {
    return std::abs(a.red - b.red) <= 8 && std::abs(a.green - b.green) <= 8 &&
           std::abs(a.blue - b.blue) <= 8;
}

lv_color_t fill_colour(lv_obj_t* slider) {
    return lv_obj_get_style_bg_color(slider, LV_PART_INDICATOR);
}

lv_color_t track_colour(lv_obj_t* slider) {
    return lv_obj_get_style_bg_color(slider, LV_PART_MAIN);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Controls part fan slider's fill starts at its track's end",
                 "[slider][controls][fan]") {
    ControlsPanel panel(state(), nullptr);
    panel.init_subjects();
    auto* panel_obj =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "controls_panel", nullptr));
    REQUIRE(panel_obj != nullptr);
    panel.setup(panel_obj, test_screen());
    lv_obj_t* slider = lv_obj_find_by_name(panel_obj, "part_fan_slider");
    REQUIRE(slider != nullptr);
    lv_slider_set_value(slider, 50, LV_ANIM_OFF);

    const CentreLine line = read_centre_line(slider);
    REQUIRE(line.track_start >= 0);
    CHECK(near(line.first, fill_colour(slider)));
    CHECK(near(line.last, track_colour(slider)));

    lv_obj_delete(panel_obj);
    helix::ui::UpdateQueue::instance().drain();
    panel.deinit_subjects();
    helix::ui::UpdateQueue::instance().drain();
}

// TapLockout: a target that appeared under the finger refuses the taps
// of the gesture that raised it

TEST_CASE("TapLockout: the press, timed from the first frame, decides", "[edit-callout]") {
    constexpr uint32_t kCreated = 1000;
    TapLockout lockout;
    lockout.reset(kCreated);

    SECTION("a double tap: the press lands inside the lockout and lifts after it") {
        lockout.on_drawn(kCreated + 10);
        lockout.on_press(kCreated + 240);
        CHECK_FALSE(lockout.release_acts(true, kCreated + 310));
    }
    SECTION("a press the lockout after the first frame acts") {
        lockout.on_drawn(kCreated + 10);
        lockout.on_press(kCreated + 10 + TapLockout::kDefaultMs);
        CHECK(lockout.release_acts(true, kCreated + 400));
    }
    SECTION("a slow board: the lockout runs from the frame, not the creation") {
        lockout.on_drawn(kCreated + 500);
        lockout.on_press(kCreated + 600);
        CHECK_FALSE(lockout.release_acts(true, kCreated + 650));
        // Later frames do not move it.
        lockout.on_drawn(kCreated + 900);
        lockout.on_press(kCreated + 500 + TapLockout::kDefaultMs);
        CHECK(lockout.release_acts(true, kCreated + 900));
    }
    SECTION("a press read before the first frame is inside the lockout") {
        lockout.on_press(kCreated + 400);
        lockout.on_drawn(kCreated + 450);
        CHECK_FALSE(lockout.release_acts(true, kCreated + 1000));
    }
    SECTION("a release that lifted off the target does not act") {
        lockout.on_drawn(kCreated);
        lockout.on_press(kCreated + 1000);
        CHECK_FALSE(lockout.release_acts(false, kCreated + 1050));
    }
    SECTION("a lost press clears the latch, so a click is timed at the click") {
        lockout.on_drawn(kCreated);
        lockout.on_press(kCreated + 100);
        lockout.on_press_lost();
        CHECK(lockout.release_acts(true, kCreated + TapLockout::kDefaultMs));
    }
    SECTION("a click with no press behind it is timed at the click") {
        lockout.on_drawn(kCreated);
        CHECK_FALSE(lockout.release_acts(true, kCreated + TapLockout::kDefaultMs - 1));
        CHECK(lockout.release_acts(true, kCreated + TapLockout::kDefaultMs));
    }
    SECTION("a release consumes its press") {
        lockout.on_drawn(kCreated);
        lockout.on_press(kCreated + 100);
        CHECK_FALSE(lockout.release_acts(true, kCreated + 400));
        CHECK(lockout.release_acts(true, kCreated + 400));
    }
    SECTION("reset starts a new target's lockout") {
        lockout.on_drawn(kCreated);
        lockout.on_press(kCreated + 100);
        lockout.reset(kCreated + 2000);
        CHECK_FALSE(lockout.release_acts(true, kCreated + 2100));
    }
}

namespace {
constexpr uint32_t kDelayMs = helix::ui::kDefaultSearchDebounceMs;

class DebounceFixture : public LVGLUITestFixture {
  public:
    std::vector<std::string> fired;
    std::unique_ptr<SearchDebounce> debounce =
        std::make_unique<SearchDebounce>([this](const std::string& q) { fired.push_back(q); });
};
} // namespace

TEST_CASE("SearchDebounce coalesces a keystroke burst into one fire", "[ui][debounce]") {
    DebounceFixture f;

    for (const char* q : {"p", "po", "pol", "poly", "polym", "polyma", "polymak"}) {
        f.debounce->schedule(q);
        // Fast typists never see a synchronous render mid-burst.
        CHECK(f.fired.empty());
    }
    CHECK(f.debounce->pending());

    // Each keystroke restarts the countdown.
    f.process_lvgl(kDelayMs - 50);
    f.debounce->schedule("polymaker");
    f.process_lvgl(kDelayMs - 60);
    CHECK(f.fired.empty());

    f.process_lvgl(100);
    REQUIRE(f.fired.size() == 1);
    CHECK(f.fired[0] == "polymaker");
    CHECK_FALSE(f.debounce->pending());
}

TEST_CASE("SearchDebounce destructor with pending timer never fires", "[ui][debounce]") {
    DebounceFixture f;
    f.debounce->schedule("poly");
    REQUIRE(f.debounce->pending());
    f.debounce.reset();
    f.process_lvgl(kDelayMs * 2);
    CHECK(f.fired.empty());
}
