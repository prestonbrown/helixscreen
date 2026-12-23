// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_pause_markers.h"

#include "../lvgl_test_fixture.h"
#include "config.h"
#include "gcode_pause_scan.h"
#include "pause_cause.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <algorithm>
#include <lvgl.h>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using Catch::Approx;
using helix::classify_pause;
using helix::PauseCause;
using helix::PauseSignals;
using helix::TerminalMatcher;

// Scheduled-pause markers on the progress surfaces (#1509), judged by pixels: each is a snapshot
// diff against the same widget with no markers, so no theme color matters.

namespace {

struct PauseMarkerFixture : public LVGLTestFixture {
    PauseMarkerFixture() {
        state_.init_subjects(false);
    }

    ~PauseMarkerFixture() override {
        state_.deinit_subjects();
    }

    /// Report an active print of @p filename the way Moonraker does, so the
    /// pause list's identity gate has something to match.
    void report_printing(const std::string& filename) {
        nlohmann::json status = {{"print_stats", {{"filename", filename}, {"state", "printing"}}}};
        state_.update_from_status(status);
    }

    void publish(const std::vector<helix::gcode::ScheduledPause>& pauses,
                 helix::gcode::ProgressAxis axis, const std::string& filename) {
        state_.print_state().set_pause_scan(std::make_shared<const helix::gcode::PauseScanResult>(
                                                helix::gcode::PauseScanResult{pauses, {}, axis}),
                                            filename);
    }

    static helix::gcode::ScheduledPause pause_at(float byte_fraction, float slicer_fraction) {
        helix::gcode::ScheduledPause p{};
        p.file_offset = static_cast<uint64_t>(byte_fraction * 1000);
        p.byte_fraction = byte_fraction;
        p.slicer_fraction = slicer_fraction;
        p.layer_index = 5;
        p.kind = helix::gcode::PauseKind::FilamentChange;
        return p;
    }

    PrinterState state_;
};

/// Compare a snapshot against a same-size baseline buffer; return the sorted
/// distinct x columns where any pixel differs.
std::vector<int> diff_columns(lv_draw_buf_t* snapshot, const lv_draw_buf_t* baseline) {
    std::vector<int> columns;
    REQUIRE(snapshot != nullptr);
    REQUIRE(baseline != nullptr);
    REQUIRE(snapshot->header.w == baseline->header.w);
    REQUIRE(snapshot->header.h == baseline->header.h);
    const uint32_t w = snapshot->header.w;
    const uint32_t h = snapshot->header.h;
    const uint32_t s_stride = snapshot->header.stride ? snapshot->header.stride : w * 4;
    const uint32_t b_stride = baseline->header.stride ? baseline->header.stride : w * 4;
    for (uint32_t x = 0; x < w; ++x) {
        bool differs = false;
        for (uint32_t y = 0; y < h && !differs; ++y) {
            const uint8_t* s = snapshot->data + y * s_stride + x * 4;
            const uint8_t* b = baseline->data + y * b_stride + x * 4;
            if (s[0] != b[0] || s[1] != b[1] || s[2] != b[2] || s[3] != b[3]) {
                differs = true;
            }
        }
        if (differs) {
            columns.push_back(static_cast<int>(x));
        }
    }
    return columns;
}

/// Draw hooks use absolute screen coordinates, while a snapshot buffer's
/// origin is the object's coords shrunk by its ext_draw_size on each side
/// (lv_snapshot_reshape_draw_buf). The expansion is exactly why the buffer is
/// wider than the object, so it is derived here rather than read from LVGL's
/// private headers: absolute x -> the snapshot column it lands in.
int snapshot_column_for_abs_x(const lv_draw_buf_t* snap, lv_obj_t* obj, int32_t abs_x) {
    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    const int ext = (static_cast<int>(snap->header.w) - lv_obj_get_width(obj)) / 2;
    return abs_x - coords.x1 + ext;
}

int column_mid(const std::vector<int>& columns) {
    return (*std::min_element(columns.begin(), columns.end()) +
            *std::max_element(columns.begin(), columns.end())) /
           2;
}

lv_draw_buf_t* take_snapshot(lv_obj_t* obj) {
    return lv_snapshot_take(obj, LV_COLOR_FORMAT_ARGB8888);
}

lv_obj_t* make_bar(lv_obj_t* screen, PrinterState& ps) {
    lv_obj_t* bar = lv_bar_create(screen);
    lv_obj_set_size(bar, 200, 16);
    lv_bar_set_range(bar, 0, 100);
    lv_bar_set_value(bar, 0, LV_ANIM_OFF);
    helix::ui::attach_bar_pause_markers(bar, ps);
    lv_obj_update_layout(bar);
    return bar;
}

/// The snapshot column of the tick at @p fraction of the bar's track.
int tick_column(const lv_draw_buf_t* snap, lv_obj_t* bar, float fraction) {
    lv_area_t coords;
    lv_obj_get_coords(bar, &coords);
    const int32_t pad_left = lv_obj_get_style_pad_left(bar, LV_PART_MAIN);
    const int32_t track =
        lv_area_get_width(&coords) - pad_left - lv_obj_get_style_pad_right(bar, LV_PART_MAIN);
    return snapshot_column_for_abs_x(snap, bar,
                                     coords.x1 + pad_left + static_cast<int32_t>(fraction * track));
}

} // namespace

TEST_CASE_METHOD(PauseMarkerFixture, "Pause markers: linear bar ticks follow the print's axis",
                 "[pause_markers][print_status][1509]") {
    lv_obj_t* bar = make_bar(test_screen(), state_);
    report_printing("multicolor.gcode");
    lv_draw_buf_t* baseline = take_snapshot(bar);
    REQUIRE(baseline);

    // The two fractions differ on purpose: 0.4 slicer vs 0.6 byte. Which one
    // the tick uses is the whole axis invariant.
    const std::vector<helix::gcode::ScheduledPause> pauses{pause_at(0.6f, 0.4f)};

    SECTION("tick lands at the fraction of the file's axis") {
        publish(pauses, helix::gcode::ProgressAxis::SlicerTime, "multicolor.gcode");
        lv_draw_buf_t* marked = take_snapshot(bar);
        const std::vector<int> slicer_cols = diff_columns(marked, baseline);
        lv_draw_buf_destroy(marked);
        REQUIRE_FALSE(slicer_cols.empty());

        publish(pauses, helix::gcode::ProgressAxis::BytePosition, "multicolor.gcode");
        marked = take_snapshot(bar);
        const std::vector<int> byte_cols = diff_columns(marked, baseline);
        lv_draw_buf_destroy(marked);
        REQUIRE_FALSE(byte_cols.empty());

        // 0.2 of a 200px-wide bar apart; both ticks share the same pads, so
        // the distance is the pure axis difference.
        const int distance = column_mid(byte_cols) - column_mid(slicer_cols);
        CHECK(distance == Approx(40).margin(4));

        // Absolute placement too: the slicer tick sits at 0.4 of the bar's track.
        CHECK(column_mid(slicer_cols) == Approx(tick_column(baseline, bar, 0.4f)).margin(3));
    }

    lv_draw_buf_destroy(baseline);
    lv_obj_delete(bar);
}

TEST_CASE_METHOD(PauseMarkerFixture, "Pause markers: degrade to absent, never to wrong",
                 "[pause_markers][print_status][1509]") {
    lv_obj_t* bar = make_bar(test_screen(), state_);
    report_printing("current.gcode");
    lv_draw_buf_t* baseline = take_snapshot(bar);
    REQUIRE(baseline);

    SECTION("a scan for a different print stays hidden") {
        // A scan completing after a print switch publishes under the OLD
        // file's name; the identity gate must keep it off the new print.
        publish({pause_at(0.5f, 0.5f)}, helix::gcode::ProgressAxis::BytePosition, "previous.gcode");
        lv_draw_buf_t* marked = take_snapshot(bar);
        CHECK(diff_columns(marked, baseline).empty());
        lv_draw_buf_destroy(marked);
    }

    SECTION("a new print clears the list and the markers") {
        publish({pause_at(0.5f, 0.5f)}, helix::gcode::ProgressAxis::BytePosition, "current.gcode");
        lv_draw_buf_t* marked = take_snapshot(bar);
        REQUIRE_FALSE(diff_columns(marked, baseline).empty());
        lv_draw_buf_destroy(marked);

        state_.print_state().reset_for_new_print();

        lv_draw_buf_t* cleared = take_snapshot(bar);
        CHECK(diff_columns(cleared, baseline).empty());
        lv_draw_buf_destroy(cleared);
        CHECK(state_.print_state().get_scheduled_pauses().empty());
    }

    lv_draw_buf_destroy(baseline);
    lv_obj_delete(bar);
}

TEST_CASE_METHOD(PauseMarkerFixture,
                 "Pause markers: a runtime layer pause ticks where the file reports that layer",
                 "[pause_markers][print_status][layer_pause]") {
    lv_obj_t* bar = make_bar(test_screen(), state_);
    state_.update_from_status({{"print_stats",
                                {{"filename", "layers.gcode"},
                                 {"state", "printing"},
                                 {"info", {{"current_layer", 3}, {"total_layer", 10}}}}}});
    lv_draw_buf_t* baseline = take_snapshot(bar);
    REQUIRE(baseline);

    // Layer 6's report sits at 0.25 on the byte axis and 0.75 on slicer time.
    auto scan = std::make_shared<const helix::gcode::PauseScanResult>(helix::gcode::PauseScanResult{
        {}, {{3, 0.1f, 0.3f}, {6, 0.25f, 0.75f}}, helix::gcode::ProgressAxis::BytePosition});
    state_.print_state().set_pause_scan(scan, "layers.gcode");

    lv_draw_buf_t* unmarked = take_snapshot(bar);
    CHECK(diff_columns(unmarked, baseline).empty()); // nothing scheduled yet
    lv_draw_buf_destroy(unmarked);

    // The runtime tick needs no beta features.
    auto* config = helix::Config::get_instance();
    REQUIRE(config != nullptr);
    struct BetaRestore {
        helix::Config* config;
        bool prev;
        ~BetaRestore() {
            config->set<bool>("/beta_features", prev);
        }
    } restore{config, config->get<bool>("/beta_features", false)};
    config->set<bool>("/beta_features", false);

    SECTION("scheduled layer with a mark draws one tick on the file's axis") {
        const int v0 = lv_subject_get_int(state_.print_state().get_pause_markers_version_subject());
        state_.print_state().note_layer_pause_at_layer(6);
        CHECK(lv_subject_get_int(state_.print_state().get_pause_markers_version_subject()) > v0);
        REQUIRE(state_.print_state().layer_pause_marker_fraction().has_value());
        CHECK(*state_.print_state().layer_pause_marker_fraction() == Approx(0.25f));

        lv_draw_buf_t* marked = take_snapshot(bar);
        const std::vector<int> cols = diff_columns(marked, baseline);
        lv_draw_buf_destroy(marked);
        REQUIRE_FALSE(cols.empty());
        CHECK(column_mid(cols) == Approx(tick_column(baseline, bar, 0.25f)).margin(3));
    }

    SECTION("a layer the file never reports draws nothing") {
        state_.print_state().note_layer_pause_at_layer(8);
        CHECK(lv_subject_get_int(state_.print_state().get_layer_pause_layer_subject()) == 8);
        CHECK_FALSE(state_.print_state().layer_pause_marker_fraction().has_value());
        lv_draw_buf_t* marked = take_snapshot(bar);
        CHECK(diff_columns(marked, baseline).empty());
        lv_draw_buf_destroy(marked);
    }

    SECTION("a scan for another file draws nothing") {
        state_.print_state().set_pause_scan(scan, "other.gcode");
        state_.print_state().note_layer_pause_at_layer(6);
        CHECK_FALSE(state_.print_state().layer_pause_marker_fraction().has_value());
    }

    lv_draw_buf_destroy(baseline);
    lv_obj_delete(bar);
}

TEST_CASE("classify_pause: only a matching terminal signal is Terminal", "[pause][classify]") {
    struct Row {
        const char* name;
        std::string message;
        int id;
        int code;
        bool sd_active;
        bool runout;
        std::vector<TerminalMatcher> matchers;
        PauseCause expected;
    };
    const std::vector<TerminalMatcher> dirty = {{"dirty", -1, true}};
    const std::vector<TerminalMatcher> code1 = {{"", -1, false, 1}};
    const std::vector<TerminalMatcher> id_code = {{"", 532, false, 1}};
    const auto terminal = PauseCause::Terminal;
    const auto recoverable = PauseCause::Recoverable;
    const Row rows[] = {
        {"no matchers", "Dirty bed detected", -1, -1, false, false, {}, recoverable},
        {"message, any case", "DIRTY BED", -1, -1, false, false, dirty, terminal},
        {"SD still active", "Dirty bed", -1, -1, true, false, dirty, recoverable},
        {"exception id", "", 999, -1, true, false, {{"", 999, false}}, terminal},
        {"code alone", "", -1, 1, true, false, code1, terminal},
        {"code mismatch", "", 7, 2, true, false, code1, recoverable},
        {"id and code", "", 532, 1, true, false, id_code, terminal},
        {"id without code", "", 532, 2, true, false, id_code, recoverable},
        {"code without id", "", 523, 1, true, false, id_code, recoverable},
        {"runout", "", 523, -1, true, true, dirty, recoverable},
        {"match beats runout", "Dirty bed detected", -1, -1, false, true, dirty, terminal},
        {"no signal", "", -1, -1, true, false, {}, PauseCause::Unknown},
        {"empty matcher", "some reason", -1, -1, true, false, {TerminalMatcher{}}, recoverable},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PauseSignals s;
        s.message = row.message;
        s.exception_id = row.id;
        s.exception_code = row.code;
        s.sdcard_active = row.sd_active;
        s.runout_tripped = row.runout;
        CHECK(classify_pause(s, row.matchers) == row.expected);
    }
}
