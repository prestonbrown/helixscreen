// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_clog_detection.cpp
 * @brief clog_detection's FlowGuard bar lands its pieces where clog_bar_geometry() says, from
 *        the measured track width (prestonbrown/helixscreen#1017).
 */

#include "ui_clog_bar.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/buffer_infos.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "ams_state.h"
#include "clog_detection_config_modal.h"
#include "clog_meter_geometry.h"
#include "grid_layout.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "src/ui/panel_widgets/clog_detection_widget.h"

#include <string_view>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {
constexpr int kCell = GridLayout::TRACKS_PER_CELL;

/// x of a named child, in track-local pixels, or -1 when it is hidden — which
/// is how the bar says "this piece has nothing to show".
int piece_x(lv_obj_t* track, const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(track, name);
    REQUIRE(obj != nullptr);
    if (lv_obj_is_hidden(obj)) {
        return -1;
    }
    return lv_obj_get_x(obj);
}

int piece_w(lv_obj_t* track, const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(track, name);
    REQUIRE(obj != nullptr);
    return lv_obj_is_hidden(obj) ? 0 : lv_obj_get_width(obj);
}

/// Push one sample through the subjects the first copy's bar observes.
void publish(int mode, int value, int danger, int peak, int warning = 0, int peak_lo = 0) {
    auto set = [](const char* name, int v) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        lv_subject_set_int(s, v);
    };
    set("clog_detection_mode", mode);
    set("clog_detection_value", value);
    set("clog_detection_danger_pct", danger);
    set("clog_detection_peak_pct", peak);
    set("clog_detection_peak_lo_pct", peak_lo);
    set("clog_detection_warning", warning);
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "clog_detection lays the bar out from the measured track",
                 "[widget_size][clog_detection][1017]") {
    PanelWidgetManager::instance().init_widget_subjects();
    // The bar reads the copy's own reading, and clog_bar_body.xml binds the
    // note to AmsState's clog_meter_* subjects, so those must exist before the
    // page is built.
    AmsState::instance().init_subjects(true);

    const auto* def = find_widget_def("clog_detection");
    REQUIRE(def != nullptr);

    PanelWidgetHarness<ClogDetectionWidget> h(test_screen(), "clog_detection");
    REQUIRE(h.root() != nullptr);

    // The 2x1 default at a mid-tier cell.
    h.resize(def->colspan, def->rowspan, /*width_px=*/240, /*height_px=*/112);

    lv_obj_t* track = h.child("clog_bar_track");
    REQUIRE(track != nullptr);

    // Read the track AFTER publishing, never before: the end labels only
    // render in Flowguard, so the mode decides how much width is left for the
    // track. Measuring once up front compares a Flowguard layout against an
    // encoder-width expectation and misses by the labels.
    auto measure = [&] {
        lv_obj_update_layout(track);
        const int w = lv_obj_get_content_width(track);
        REQUIRE(w > 0);
        return w;
    };

    SECTION("a linear mode fills from the left and shades the far end") {
        publish(static_cast<int>(ui::ClogMeterMode::Encoder), /*value=*/40, /*danger=*/75,
                /*peak=*/60);
        const int track_w = measure();

        const auto g = ui::clog_bar_geometry(static_cast<int>(ui::ClogMeterMode::Encoder), 40, 75,
                                             60, track_w);
        CHECK(piece_x(track, "clog_bar_fill") == g.fill_x);
        CHECK(piece_w(track, "clog_bar_fill") == g.fill_w);
        CHECK(piece_x(track, "clog_bar_marker") == g.marker_x);
        CHECK(piece_x(track, "clog_bar_peak") == g.peak_x);

        // Only the far end is dangerous in a 0..100 mode.
        CHECK(piece_x(track, "clog_bar_danger_lo") == -1);
        CHECK(piece_w(track, "clog_bar_danger_hi") == g.danger_hi_w);

        // The threshold rule marks where that shading starts, and there is no
        // low end to mark.
        CHECK(piece_x(track, "clog_bar_threshold_hi") == g.danger_hi_x);
        CHECK(piece_x(track, "clog_bar_threshold_lo") == -1);
    }

    SECTION("Flowguard grows out from the centre and shades both ends") {
        const int mode = static_cast<int>(ui::ClogMeterMode::Flowguard);
        publish(mode, /*value=*/-45, /*danger=*/80, /*peak=*/62, /*warning=*/0, /*peak_lo=*/30);
        const int track_w = measure();

        const auto g = ui::clog_bar_geometry(mode, -45, 80, 62, track_w, 30);
        // Fill ends at the centre and runs back toward the tangle end.
        CHECK(piece_x(track, "clog_bar_fill") == g.fill_x);
        CHECK(piece_x(track, "clog_bar_fill") + piece_w(track, "clog_bar_fill") == track_w / 2);

        // Both ends shaded, by the same amount.
        CHECK(piece_w(track, "clog_bar_danger_lo") == g.danger_lo_w);
        CHECK(piece_w(track, "clog_bar_danger_hi") == g.danger_hi_w);
        CHECK(piece_w(track, "clog_bar_danger_lo") == piece_w(track, "clog_bar_danger_hi"));

        // Each end carries its own worst reading.
        CHECK(piece_x(track, "clog_bar_peak") == g.peak_x);
        CHECK(piece_x(track, "clog_bar_peak") > track_w / 2);
        CHECK(piece_x(track, "clog_bar_peak_lo") == g.peak_lo_x);
        CHECK(piece_x(track, "clog_bar_peak_lo") < track_w / 2);

        // A symmetrical mode marks both thresholds, each on the inside edge of
        // its shading — the rule has to sit inside the zone it opens, or it
        // hangs off the end of the track at an extreme threshold.
        CHECK(piece_x(track, "clog_bar_threshold_lo") ==
              g.danger_lo_x + g.danger_lo_w - ui::kClogBarTickW);
        CHECK(piece_x(track, "clog_bar_threshold_hi") == g.danger_hi_x);
    }

    SECTION("nothing to report draws no fill and no peak") {
        publish(static_cast<int>(ui::ClogMeterMode::Buffer), /*value=*/0, /*danger=*/75,
                /*peak=*/0, /*warning=*/0, /*peak_lo=*/50);
        measure();

        CHECK(piece_w(track, "clog_bar_fill") == 0);
        CHECK(piece_x(track, "clog_bar_marker") == -1);  // no fill to lead
        CHECK(piece_x(track, "clog_bar_peak") == -1);    // no worst case recorded
        CHECK(piece_x(track, "clog_bar_peak_lo") == -1); // a linear mode has no low end
    }
}

// Every position is a fraction of the track, so the bar re-measures when the track
// changes: on a widen, and when the mode shows the Flowguard end labels.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "clog_detection re-measures the bar after a widen and after a mode change",
                 "[widget_size][clog_detection][1017]") {
    PanelWidgetManager::instance().init_widget_subjects();
    AmsState::instance().init_subjects(true);

    const auto* def = find_widget_def("clog_detection");
    REQUIRE(def != nullptr);

    PanelWidgetHarness<ClogDetectionWidget> h(test_screen(), "clog_detection");
    REQUIRE(h.root() != nullptr);

    const int encoder = static_cast<int>(ui::ClogMeterMode::Encoder);
    const int flowguard = static_cast<int>(ui::ClogMeterMode::Flowguard);
    publish(encoder, /*value=*/50, /*danger=*/75, /*peak=*/50);

    h.resize(def->colspan, def->rowspan, 240, 112);
    lv_obj_t* track = h.child("clog_bar_track");
    REQUIRE(track != nullptr);
    auto measure = [&] {
        lv_obj_update_layout(track);
        return static_cast<int>(lv_obj_get_content_width(track));
    };
    const int narrow_track = measure();
    const int narrow_fill = piece_w(track, "clog_bar_fill");

    h.resize(def->effective_max_colspan(), def->rowspan, 480, 112);
    const int wide_track = measure();
    REQUIRE(wide_track > narrow_track);
    CHECK(piece_w(track, "clog_bar_fill") > narrow_fill);
    CHECK(piece_w(track, "clog_bar_fill") ==
          ui::clog_bar_geometry(encoder, 50, 75, 50, wide_track).fill_w);

    // The mode observer relayouts before the labels take their width; only the
    // track's own SIZE_CHANGED catches them.
    publish(flowguard, /*value=*/50, /*danger=*/80, /*peak=*/50);
    const int labelled_track = measure();
    REQUIRE(labelled_track < wide_track);
    CHECK(piece_w(track, "clog_bar_fill") ==
          ui::clog_bar_geometry(flowguard, 50, 80, 50, labelled_track).fill_w);

    publish(encoder, /*value=*/50, /*danger=*/75, /*peak=*/50);
    CHECK(measure() == wide_track);
    CHECK(piece_w(track, "clog_bar_fill") ==
          ui::clog_bar_geometry(encoder, 50, 75, 50, wide_track).fill_w);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "clog_detection: a pressure sensor alone is not a clog detector",
                 "[widget_size][clog_detection]") {
    PanelWidgetManager::instance().init_widget_subjects();
    auto& ams = AmsState::instance();
    ams.init_subjects(true);

    // The gate hides the widget when its subject reads 0 (gate_hint_if_gated),
    // so the decision is the subject plus the def's gate name.
    const auto* def = find_widget_def("clog_detection");
    REQUIRE(def != nullptr);
    REQUIRE(def->hardware_gate_subject != nullptr);
    lv_subject_t* gate = lv_xml_get_subject(nullptr, def->hardware_gate_subject);
    REQUIRE(gate != nullptr);
    CHECK(std::string_view(def->hardware_gate_subject) == "clog_meter_mode");

    AmsStateTestAccess::sync_clog_meter(ams, test::fps_units({0.71f}));
    CHECK(lv_subject_get_int(gate) == 0);
}

TEST_CASE_METHOD(LVGLUITestFixture, "clog_detection: two copies each show their own source",
                 "[widget_size][clog_detection][multi_instance]") {
    PanelWidgetManager::instance().init_widget_subjects();
    auto& ams = AmsState::instance();
    ams.init_subjects(true);

    PanelWidgetHarness<ClogDetectionWidget> encoder(
        test_screen(), HarnessConfig{{{"source", 1}, {"danger_threshold", 60}}}, "clog_detection");
    PanelWidgetHarness<ClogDetectionWidget> flowguard(test_screen(), HarnessConfig{{{"source", 2}}},
                                                      "clog_detection:2");

    // A printer with both detectors: the unconfigured reading picks Flowguard.
    AmsSystemInfo info;
    info.encoder_info.enabled = true;
    info.flowguard_info.enabled = true;
    AmsStateTestAccess::sync_clog_meter(ams, info);

    auto subject_int = [](const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    };
    CHECK(subject_int("clog_meter_mode") == static_cast<int>(ui::ClogMeterMode::Flowguard));
    CHECK(subject_int("clog_detection_mode") == static_cast<int>(ui::ClogMeterMode::Encoder));
    CHECK(subject_int("clog_detection_2_mode") == static_cast<int>(ui::ClogMeterMode::Flowguard));
    CHECK(subject_int("clog_detection_danger_pct") == 60);
    CHECK(subject_int("clog_detection_2_danger_pct") == 80);

    // Each copy's bar draws its own mode: only Flowguard labels its ends.
    CHECK(lv_obj_is_hidden(encoder.child("clog_bar_label_left")));
    CHECK_FALSE(lv_obj_is_hidden(flowguard.child("clog_bar_label_left")));

    // Neither copy's config reaches the reading the other clog surfaces show.
    AmsSystemInfo encoder_only;
    encoder_only.encoder_info.enabled = true;
    AmsStateTestAccess::sync_clog_meter(ams, encoder_only);
    CHECK(subject_int("clog_meter_mode") == static_cast<int>(ui::ClogMeterMode::Encoder));
    CHECK(subject_int("clog_meter_danger_pct") != 60);
    CHECK(subject_int("clog_detection_2_mode") == 0);

    AmsStateTestAccess::sync_clog_meter(ams, AmsSystemInfo{});
}
