// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_clog_bar.h"
#include "ui_humidity_drop.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/tile_boxes.h"
#include "../test_helpers/zero_lane_numbering.h"
#include "ams_state.h"
#include "clog_detection_config_modal.h"
#include "clog_meter_geometry.h"
#include "core/update_queue.h"
#include "dryer_summary.h"
#include "grid_layout.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/clog_detection_widget.h"
#include "src/ui/panel_widgets/dryer_model.h"
#include "src/ui/panel_widgets/dryer_widget.h"

#include <optional>
#include <string_view>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::printer::EnvironmentZone;
using helix::printer::ZoneDryingState;
using helix::test::kCell;
using helix::test::kGlance;
using helix::test::kWide;
using helix::ui::humidity_drop_value;

namespace {

struct DryerFixture : public LVGLUITestFixture {
    DryerFixture() {
        publish({});
    }
    ~DryerFixture() override {
        set_dryer_open_hook_for_test({});
        publish({});
        dryer_model::release_for_test();
        drain();
    }

    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    void publish(const DryerSummaryInput& in) {
        dryer_model::publish_for_test(summarize_dryers(in));
        drain();
    }
};

/// A box zone with a dryer; drying when @p remaining is >= 0.
EnvironmentZone box(int unit, const char* label, float rh, int remaining = -1, int duration = 240) {
    EnvironmentZone z;
    z.id = "unit-" + std::to_string(unit);
    z.label = label;
    z.unit_index = unit;
    z.dryer.supported = true;
    z.dryer.active = remaining >= 0;
    z.dryer.remaining_min = remaining;
    z.dryer.duration_min = duration;
    z.dryer.target_temp_c = 55.0f;
    z.dryer.current_temp_c = 47.0f;
    z.state = remaining >= 0 ? ZoneDryingState::Active : ZoneDryingState::Idle;
    z.env.has_humidity = rh >= 0.0f;
    z.env.humidity_pct = rh;
    z.env.temperature_c = 47.0f;
    return z;
}

DryerSummaryInput one_box_idle() {
    DryerSummaryInput in;
    in.zones = {box(0, "Box 1", 46.0f)};
    return in;
}

DryerSummaryInput one_box_drying() {
    DryerSummaryInput in;
    in.zones = {box(0, "Box 1", 31.0f, 150, 240)};
    return in;
}

DryerSummaryInput two_drying() {
    DryerSummaryInput in;
    in.zones = {box(0, "Box 1", 31.0f, 150, 240)};
    in.chamber = {true, true, 45, 120, 38, 55};
    return in;
}

int subject_int(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

std::string subject_text(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_string(subject);
}

int rung_subject() {
    return subject_int("dryer_rung");
}

bool hidden(lv_obj_t* obj) {
    return lv_obj_is_hidden(obj);
}

/// Whether an object draws: it and every ancestor up to the widget root is unhidden.
bool shown(lv_obj_t* obj) {
    for (lv_obj_t* o = obj; o != nullptr; o = lv_obj_get_parent(o)) {
        if (hidden(o))
            return false;
    }
    return true;
}

lv_obj_t* part(PanelWidgetHarness<DryerWidget>& h, const char* name) {
    lv_obj_t* obj = h.child(name);
    REQUIRE(obj != nullptr);
    return obj;
}

struct DryerTapFixture : public DryerFixture {
    DryerTapFixture() {
        set_dryer_open_hook_for_test([this](const DryerTap& tap) { taps.push_back(tap); });
    }
    std::vector<DryerTap> taps;
};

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

// The dryer widget's wiring of dryer_layout.h to real fonts and XML: parts and texts per
// rung, rows, and where a tap goes.

TEST_CASE_METHOD(DryerFixture, "dryer: medium-tier budgets land on their rung, idle and drying",
                 "[widget_size][dryer]") {
    PanelWidgetHarness<DryerWidget> h(test_screen(), "dryer");
    for (const auto& input : {one_box_idle(), one_box_drying(), two_drying()}) {
        publish(input);
        for (const auto& b : test::kMediumLadder) {
            INFO(b.w << "x" << b.h << " drying=" << summarize_dryers(input).drying_count);
            h.resize(1, 1, b.w, b.h);
            CHECK(rung_subject() == static_cast<int>(b.rung));
        }
    }
}

TEST_CASE_METHOD(DryerFixture, "dryer: humidity, progress and sources decide what each rung shows",
                 "[widget_size][dryer]") {
    DryerSummaryInput idle = one_box_idle();
    idle.zones.push_back(box(1, "Box 2", 52.0f));
    DryerSummaryInput dry_air;
    dry_air.zones = {box(0, "Box 1", -1.0f)};
    DryerSummaryInput no_progress;
    no_progress.zones = {box(0, "Box 1", 31.0f, 90, 0)};
    DryerSummaryInput five;
    five.zones = {box(0, "Box 1", 31.0f, 150), box(1, "Box 2", 30.0f, 120),
                  box(2, "Box 3", 29.0f, 90), box(3, "Box 4", 28.0f, 60),
                  box(4, "Box 5", 27.0f, 45)};
    const DryerSummaryInput two = two_drying();

    struct Text {
        const char *subject, *value; // subject without the dryer_ prefix
    };
    struct Row {
        const char* name;
        const DryerSummaryInput& in;
        int w, h;
        std::vector<Text> texts;
        std::vector<const char*> drawn, absent; // parts without the dryer_ prefix
    };
    const std::vector<Row> rows = {
        {"idle, highest humidity",
         idle,
         55,
         54,
         {{"rh_text", "52%"}},
         {"drop", "rh"},
         {"icon", "status", "ring_box"}},
        {"idle cell", idle, 114, 113, {{"rh_text", "52% RH"}}, {"status"}, {}},
        {"idle wide", idle, 234, 113, {{"rh_text", "52% RH"}}, {"status", "drop"}, {"icon"}},
        {"no humidity cell", dry_air, 114, 113, {{"rh_text", ""}}, {"status"}, {"rh"}},
        {"no humidity glance", dry_air, 55, 54, {}, {"drop"}, {"rh"}},
        {"unknown progress glance",
         no_progress,
         kGlance.w,
         kGlance.h,
         {{"time_left_text", "1:30"}},
         {"time"},
         {"ring_box"}},
        {"unknown progress cell",
         no_progress,
         kCell.w,
         kCell.h,
         {{"time_left_text", "1:30"}},
         {"time"},
         {"ring_box"}},
        {"unknown progress wide",
         no_progress,
         kWide.w,
         kWide.h,
         {{"time_left_text", "1:30"}},
         {"time"},
         {"ring_box"}},
        {"two drying, wide",
         two,
         234,
         113,
         {{"count_text", "2 drying"}, {"times_text", "2:30  45m"}},
         {"count", "times"},
         {"ring_box", "name"}},
        // Below Wide the tile shows the source that ends first.
        {"two drying, cell", two, 114, 113, {{"time_left_text", "45m"}}, {}, {"count"}},
        {"five drying", five, 234, 113, {{"count_text", "5 drying"}}, {}, {}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        publish(row.in);
        PanelWidgetHarness<DryerWidget> h(test_screen(), "dryer");
        h.resize(1, 1, row.w, row.h);
        for (const Text& text : row.texts) {
            CHECK(subject_text((std::string("dryer_") + text.subject).c_str()) == text.value);
        }
        const auto check = [&](const char* name, bool drawn) {
            const std::string full = std::string("dryer_") + name;
            INFO(full);
            CHECK(shown(part(h, full.c_str())) == drawn);
        };
        for (const char* name : row.drawn) {
            check(name, true);
        }
        for (const char* name : row.absent) {
            check(name, false);
        }
        if (&row.in == &idle) {
            CHECK(humidity_drop_value(part(h, "dryer_drop")) == 520);
            // The smallest face composes no state line.
            if (row.h > 54) {
                CHECK_FALSE(subject_text("dryer_status_text").empty());
            }
        }
        if (&row.in == &dry_air) {
            CHECK(humidity_drop_value(part(h, "dryer_drop")) == helix::ui::humidity_drop::kUnknown);
        }
        if (&row.in == &five) {
            // At most four times are listed.
            const std::string times = subject_text("dryer_times_text");
            size_t separators = 0;
            for (size_t at = times.find("  "); at != std::string::npos;
                 at = times.find("  ", at + 2))
                ++separators;
            CHECK(separators == 3);
        }
    }
}

TEST_CASE_METHOD(DryerFixture, "dryer: drying draws the ring at Glance, Cell and Wide",
                 "[widget_size][dryer]") {
    publish(one_box_drying());
    PanelWidgetHarness<DryerWidget> h(test_screen(), "dryer");

    h.resize(1, 1, 55, 54);
    CHECK(shown(part(h, "dryer_ring_box")));
    CHECK(subject_text("dryer_time_left_text") == "2:30");
    CHECK(subject_int("dryer_ring_pct") == 38);
    CHECK_FALSE(shown(part(h, "dryer_icon")));
    CHECK_FALSE(shown(part(h, "dryer_drop")));
    CHECK_FALSE(shown(part(h, "dryer_time"))); // the ring carries it

    h.resize(1, 1, 114, 54);
    CHECK_FALSE(shown(part(h, "dryer_ring_box")));
    CHECK(shown(part(h, "dryer_time")));
    CHECK(shown(part(h, "dryer_temp")));
    CHECK(subject_text("dryer_temp_text") == "47 / 55\xC2\xB0"
                                             "C");

    h.resize(1, 1, 55, 113);
    CHECK_FALSE(shown(part(h, "dryer_ring_box")));
    CHECK(shown(part(h, "dryer_icon"))); // the heater, not the humidity
    CHECK_FALSE(shown(part(h, "dryer_drop")));
    CHECK(subject_text("dryer_temp_text") == "47\xC2\xB0"
                                             "C");

    h.resize(1, 1, 114, 113);
    CHECK(shown(part(h, "dryer_ring_box")));
    CHECK(shown(part(h, "dryer_temp")));
    CHECK_FALSE(shown(part(h, "dryer_name")));

    h.resize(1, 1, 234, 113);
    CHECK(shown(part(h, "dryer_ring_box")));
    CHECK(shown(part(h, "dryer_name")));
    CHECK(subject_text("dryer_name_text") == "Box 1");
    CHECK(subject_text("dryer_rh_detail_text") == "31% RH");
    CHECK(shown(part(h, "dryer_rh_detail")));
    CHECK(shown(part(h, "dryer_end")));
    CHECK_FALSE(shown(part(h, "dryer_count")));

    // A box with no name of its own is counted, not a numbered position.
    ScopedZeroLaneNumbering zero;
    DryerSummaryInput nameless = one_box_drying();
    nameless.zones[0].label.clear();
    publish(nameless);
    CHECK(subject_text("dryer_name_text") == "Box 1");
}

TEST_CASE_METHOD(DryerFixture, "dryer: Full lists a row per source, as many as fit",
                 "[widget_size][dryer]") {
    DryerSummaryInput in;
    in.zones = {box(0, "Box 1", 31.0f, 150, 240), box(1, "Box 2", 40.0f), box(2, "Box 3", 22.0f),
                box(3, "Box 4", 18.0f), box(4, "Box 5", 29.0f)};
    in.chamber.available = true;
    in.bed.available = true;
    publish(in);
    PanelWidgetHarness<DryerWidget> h(test_screen(), "dryer");

    h.resize(1, 1, 234, 232);
    REQUIRE(rung_subject() == static_cast<int>(SizeRung::Full));
    const int rows = subject_int("dryer_row_count");
    CHECK(rows >= 3);
    CHECK(rows < 7);
    CHECK(shown(part(h, "dryer_row_0")));
    CHECK_FALSE(shown(part(h, std::string("dryer_row_" + std::to_string(rows)).c_str())));
    CHECK(subject_text("dryer_row_0_name") == "Box 1");
    CHECK(subject_text("dryer_row_0_time") == "2:30");
    CHECK(subject_int("dryer_row_0_pct") == 38);
    CHECK_FALSE(subject_text("dryer_row_1_time").empty());
    CHECK(subject_text("dryer_row_1_time") != subject_text("dryer_row_0_time"));
    CHECK(subject_int("dryer_row_1_pct") == -1);
    CHECK_FALSE(shown(part(h, "dryer_row_bar_1")));
    CHECK_FALSE(shown(part(h, "dryer_single")));

    // More height, more rows, never more than there are sources.
    h.resize(1, 1, 234, 480);
    CHECK(subject_int("dryer_row_count") > rows);
    CHECK(subject_int("dryer_row_count") <= 7);
}

TEST_CASE_METHOD(DryerFixture, "dryer: nothing is composed for a rung that does not draw it",
                 "[widget_size][dryer]") {
    publish(one_box_drying());
    PanelWidgetHarness<DryerWidget> h(test_screen(), "dryer");

    h.resize(1, 1, 55, 54);
    CHECK(subject_text("dryer_name_text").empty());
    CHECK(subject_text("dryer_end_text").empty());
    CHECK(subject_text("dryer_row_0_name").empty());

    // A tick while at Glance leaves the Wide and Full texts alone.
    DryerSummaryInput ticked;
    ticked.zones = {box(0, "Box 1", 33.0f, 149, 240)};
    publish(ticked);
    CHECK(subject_text("dryer_time_left_text") == "2:29");
    CHECK(subject_text("dryer_name_text").empty());
    CHECK(subject_text("dryer_rh_detail_text").empty());
    CHECK(subject_text("dryer_row_0_name").empty());

    h.resize(1, 1, 234, 113);
    CHECK(subject_text("dryer_name_text") == "Box 1");
    CHECK(subject_text("dryer_row_0_name").empty());
}

TEST_CASE_METHOD(DryerTapFixture,
                 "dryer: a tap opens the overlay of the tile's or the row's source",
                 "[widget_size][dryer][actions]") {
    DryerSummaryInput boxes = one_box_idle();
    boxes.zones.push_back(box(3, "Box 4", 20.0f, 60, 240));
    boxes.chamber.available = true;
    DryerSummaryInput bed_only;
    bed_only.bed.available = true;
    DryerSummaryInput chamber_and_bed = bed_only;
    chamber_and_bed.chamber.available = true;
    DryerSummaryInput everything = one_box_drying();
    everything.zones.push_back(box(2, "Box 3", 20.0f));
    everything.chamber.available = true;
    everything.bed.available = true;
    const DryerSummaryInput idle = one_box_idle();

    struct Row {
        const char* name;
        const DryerSummaryInput& in;
        int h;
        const char* part; // nullptr: the tile itself
        std::optional<DryerTapTarget> target;
        int unit_index; // -1: not an Environment tap
    };
    const Row rows[] = {
        {"tile, the box that is drying", boxes, 113, nullptr, DryerTapTarget::Environment, 3},
        {"tile, bed only", bed_only, 113, nullptr, DryerTapTarget::BedModal, -1},
        {"tile, chamber before bed", chamber_and_bed, 113, nullptr, DryerTapTarget::ChamberModal,
         -1},
        {"second row, not the tile's source", everything, 232, "dryer_row_1",
         DryerTapTarget::Environment, 2},
        {"chamber row", everything, 232, "dryer_row_2", DryerTapTarget::ChamberModal, -1},
        {"bed row", everything, 232, "dryer_row_3", DryerTapTarget::BedModal, -1},
        {"a row that is not listed", idle, 232, "dryer_row_5", std::nullopt, -1},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        taps.clear();
        publish(row.in);
        PanelWidgetHarness<DryerWidget> h(test_screen(), "dryer");
        h.resize(1, 1, row.h == 232 ? 234 : 114, row.h);
        lv_obj_send_event(row.part ? part(h, row.part) : h.root(), LV_EVENT_CLICKED, nullptr);
        REQUIRE(taps.size() == (row.target ? 1u : 0u));
        if (row.target) {
            CHECK(taps[0].target == *row.target);
            if (row.unit_index >= 0) {
                CHECK(taps[0].unit_index == row.unit_index);
            }
        }
    }
}

TEST_CASE_METHOD(DryerFixture, "dryer: a row names its box, or numbers it, and carries humidity",
                 "[widget_size][dryer]") {
    DryerSummaryInput in;
    in.zones = {box(0, "Left Box", 31.0f, 150), box(2, "", 40.0f)};
    publish(in);
    PanelWidgetHarness<DryerWidget> h(test_screen(), "dryer");

    h.resize(1, 1, 234, 232);
    REQUIRE(rung_subject() == static_cast<int>(SizeRung::Full));
    REQUIRE(subject_int("dryer_row_count") >= 2);
    CHECK(subject_text("dryer_row_0_name") == "Left Box");
    CHECK(subject_text("dryer_row_1_name") == "Box 3");
    CHECK(subject_text("dryer_row_1_detail").find("40% RH") != std::string::npos);
}

// clog_detection's FlowGuard bar lands its pieces where clog_bar_geometry() says, from
// the measured track width (prestonbrown/helixscreen#1017).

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
