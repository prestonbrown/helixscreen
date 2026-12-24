// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_panel_screws_tilt.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "calibration_history_store.h"
#include "calibration_types.h"
#include "core/update_queue.h"
#include "display_awake_hold.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "screw_tilt_surface.h"
#include "screws_tilt_dialect.h"
#include "screws_tilt_parser.h"
#include "screws_tilt_share_text.h"
#include "theme_manager.h"

#include <cstring>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::build_screws_tilt_share_text;
using helix::fit_screw_tilt_surface;
using helix::ScrewTiltSurface;

namespace {

/// Parse a block of Klipper console lines the way ScrewsTiltCollector does.
std::vector<ScrewTiltResult> parse_lines(const std::vector<std::string>& lines) {
    std::vector<ScrewTiltResult> results;
    for (const auto& line : lines) {
        ScrewTiltResult result;
        if (helix::parse_screws_tilt_line(line, result)) {
            results.push_back(result);
        }
    }
    return results;
}

ScrewTiltResult make_screw(const std::string& name, const std::string& adjustment,
                           bool is_reference = false) {
    ScrewTiltResult r;
    r.screw_name = name;
    r.adjustment = adjustment;
    r.is_reference = is_reference;
    return r;
}

/// An AD5X bed well out of level: 0 / 84 / 229 / 174 minutes from the base.
const std::vector<std::string> kTiltedBed = {
    "// Left Near (base) : x=12.5, y=12.5, z=-3.89750",
    "// Right Near : x=202.0, y=12.5, z=-4.59750 : adjust CW 01:24",
    "// Right Far : x=202.0, y=202.0, z=-5.81000 : adjust CW 03:49",
    "// Left Far : x=12.5, y=202.0, z=-5.34750 : adjust CW 02:54",
};

const std::vector<std::string> kNearLevelBed = {
    "// Left Near (base) : x=12.5, y=12.5, z=-3.00000",
    "// Right Near : x=202.0, y=12.5, z=-3.00100 : adjust CW 00:01",
    "// Right Far : x=202.0, y=202.0, z=-3.00100 : adjust CW 00:01",
    "// Left Far : x=12.5, y=202.0, z=-3.00100 : adjust CW 00:01",
};

} // namespace

TEST_CASE("Screw tolerance follows the configured thread pitch",
          "[calibration][screws_tilt][1225]") {
    struct Row {
        const char* thread;
        float pitch_mm;
        int tolerance_minutes; // the 0.05 mm window
    };
    const Row rows[] = {
        {"CW-M3", 0.5f, 6},
        {"CW-M4", 0.7f, 4},
        {"CW-M5", 0.8f, 4},
        {"CW-M6", 1.0f, 3},
        // Unknown or missing falls back to M3.
        {"nonsense", 0.5f, 6},
    };
    for (const Row& row : rows) {
        INFO("'" << row.thread << "'");
        CHECK(screw_thread_pitch_mm(row.thread) == Catch::Approx(row.pitch_mm));
        CHECK(screw_level_tolerance_minutes(row.pitch_mm) == row.tolerance_minutes);
    }
    // Never an exact-match test, and no pitch means the default.
    CHECK(screw_minutes_for_mm(0.0f, kScrewPitchM6Mm) == 1);
    CHECK(screw_minutes_for_mm(kScrewLevelToleranceMm, 0.0f) ==
          screw_level_tolerance_minutes(kScrewPitchDefaultMm));
}

TEST_CASE("evaluate_screw_level fails loudly instead of reading as level",
          "[calibration][screws_tilt][1225]") {
    struct Row {
        const char* name;
        std::vector<ScrewTiltResult> results;
    };
    const Row rows[] = {
        {"malformed adjustment",
         {make_screw("front_left", "", true), make_screw("rear_right", "adjust me")}},
        {"missing adjustment", {make_screw("front_left", "", true), make_screw("rear_right", "")}},
        {"line cut off before its adjustment",
         parse_lines({"// front_left (base) : x=30.0, y=30.0, z=-0.055125",
                      "// rear_right : x=200.0, y=30.0, z=-0.111375"})},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        REQUIRE(row.results.size() == 2);
        const ScrewLevelReport report = evaluate_screw_level(row.results);
        CHECK(report.verdict == ScrewLevelVerdict::PARSE_ERROR);
        CHECK_FALSE(report.is_level());
        CHECK(report.parse_error.find("rear_right") != std::string::npos);
    }
    CHECK_FALSE(evaluate_screw_level({}).is_level());
}

TEST_CASE("ScrewTiltResult::friendly_adjustment takes the verb from the corner's height",
          "[calibration][screws_tilt]") {
    // A QIDI bed, Klipper's default CW-M3 thread. Klipper's CW raises a corner,
    // which on a spring-mounted bed is loosening the screw.
    const std::vector<ScrewTiltResult> screws = parse_lines({
        "// front left screw (base) : x=30.0, y=30.0, z=-0.02265",
        "// front right screw : x=240.0, y=30.0, z=0.00841 : adjust CCW 00:03",
        "// rear right screw : x=240.0, y=240.0, z=-0.02877 : adjust CW 00:01",
        "// rear left screw : x=30.0, y=240.0, z=-0.06507 : adjust CW 00:04",
    });
    const std::optional<float> ref_z = reference_screw_z(screws);
    REQUIRE(ref_z);
    REQUIRE(*ref_z == Catch::Approx(-0.02265f));
    ScrewTiltResult far_low = make_screw("a", "CW 02:30");
    far_low.z_height = -1.0f;
    CHECK_FALSE(reference_screw_z({far_low}).has_value());

    struct Row {
        const char* name;
        ScrewTiltResult screw;
        bool in_spec;
        std::optional<float> reference_z;
        const char* text;
    };
    const Row rows[] = {
        {"above the reference", screws[1], false, ref_z, "Tighten 1/8 turn"},
        {"below the reference", screws[3], false, ref_z, "Loosen 1/8 turn"},
        {"in spec", screws[2], true, ref_z, "Level"},
        {"the reference", screws[0], false, ref_z, "Reference"},
        {"no reference height", screws[3], false, std::nullopt, "CW 00:04"},
        {"multi-turn", far_low, false, 0.0f, "Loosen 3 turns"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(row.screw.friendly_adjustment(row.in_spec, row.reference_z) == row.text);
    }
}

/**
 * The reference screw carries no adjustment, so the user must never be told to
 * turn it. `in_spec` alone cannot answer that: evaluate_screw_level() measures
 * every screw against the MIDPOINT of the spread, not against zero, so the base
 * lands out of spec whenever the tilt runs mostly one way.
 *
 * Verbatim from the AD5X rig (ZMOD 1.7.2) at 01:45:59. In minutes the screws are
 * 0 / 84 / 229 / 174, so highest=229 lowest=0 and the base scores
 * |2*0 - 229| = 229 against a single-digit-minute tolerance. It ties the WORST
 * screw. A level bed cannot reproduce this - every screw is in spec then.
 */

// Re-centring hint: move the base screw instead of everything else.
TEST_CASE("Re-centring is suggested only when the base screw is the lone outlier",
          "[calibration][screws_tilt]") {
    // The base, then the three other screws all off by the same amount.
    const auto bed = [](const char* z, const char* adjustment) {
        std::vector<std::string> lines = {"// Left Near (base) : x=12.5, y=12.5, z=-3.00000"};
        for (const char* name : {"Right Near", "Right Far", "Left Far"}) {
            lines.push_back(std::string("// ") + name + " : x=12.5, y=12.5, z=" + z + " : adjust " +
                            adjustment);
        }
        return lines;
    };
    struct Row {
        const char* name;
        std::vector<std::string> lines;
        bool available;
        int base_minutes;
        bool tighten;
    };
    const Row rows[] = {
        // One turn of the base does the job of turning all three, the opposite way.
        {"base high", bed("-4.25000", "CW 02:30"), true, -150, true},
        {"base low", bed("-1.75000", "CCW 02:30"), true, 150, false},
        {"under one turn", bed("-3.25000", "CW 00:50"), false, 0, false},
        {"level bed", kNearLevelBed, false, 0, false},
        // Re-centring would still leave three screws to move.
        {"the others disagree", kTiltedBed, false, 0, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const std::vector<ScrewTiltResult> screws = parse_lines(row.lines);
        const ScrewRecenterHint hint =
            suggest_screw_recentering(screws, evaluate_screw_level(screws));
        REQUIRE(hint.available == row.available);
        if (row.available) {
            CHECK(hint.screw_index == 0);
            CHECK(hint.replaces == 3);
            CHECK(hint.signed_minutes == row.base_minutes);
            CHECK(hint.tighten == row.tighten);
        }
    }
}

TEST_CASE("config_screw_count counts the screwN entries of a settings section",
          "[calibration][screws_tilt]") {
    const auto settings = nlohmann::json::parse(R"({
        "screw1": [30.0, 30.0], "screw1_name": "front left",
        "screw2": [200.0, 30.0], "screw2_name": "front right",
        "screw3": [200.0, 200.0],
        "screw_thread": "CW-M4", "screw_factor": 1.0, "speed": 50.0
    })",
                                                nullptr, false);
    REQUIRE(settings.is_object());
    CHECK(helix::screws_tilt::config_screw_count(settings) == 3);
    CHECK(helix::screws_tilt::config_screw_count(nlohmann::json::object()) == 0);
    CHECK(helix::screws_tilt::config_screw_count(nlohmann::json::array({1, 2})) == 0);
}

namespace {

ScrewTiltResult screw(float x, float y, float z) {
    ScrewTiltResult r;
    r.x_pos = x;
    r.y_pos = y;
    r.z_height = z;
    return r;
}

} // namespace

TEST_CASE("Three screws give the plane through them", "[calibration][screws_tilt]") {
    const std::vector<ScrewTiltResult> screws = {
        screw(0, 0, 0.0f),
        screw(200, 0, 0.2f),
        screw(100, 200, 0.4f),
    };
    const ScrewTiltSurface s = fit_screw_tilt_surface(screws, 0.0);
    REQUIRE(s.valid);
    CHECK(s.z_at(0, 0) == Catch::Approx(0.0).margin(1e-6));
    CHECK(s.z_at(1, 0) == Catch::Approx(0.2).margin(1e-6));
    CHECK(s.z_at(0.5, 1) == Catch::Approx(0.4).margin(1e-6));
    CHECK(s.coef[3] == 0.0);
}

namespace {

constexpr const char* kCheckGlyph = "\xF3\xB0\x84\xAC";       // F012C check
constexpr const char* kRotateRightGlyph = "\xF3\xB0\x91\xA7"; // F0467 rotate-right

std::vector<ScrewTiltResult> reference_and_clockwise() {
    ScrewTiltResult ref;
    ref.screw_name = "front_left";
    ref.adjustment = "CW 00:00";
    ref.is_reference = true;
    ref.x_pos = 0.0f;
    ref.y_pos = 0.0f;
    ScrewTiltResult other;
    other.screw_name = "rear_right";
    other.adjustment = "CW 00:45";
    other.x_pos = 200.0f;
    other.y_pos = 200.0f;
    return {ref, other};
}

/// Bed diagram children that are screw indicators, in creation order.
std::vector<lv_obj_t*> indicators(lv_obj_t* root) {
    std::vector<lv_obj_t*> out;
    lv_obj_t* diagram = lv_obj_find_by_name(root, "bed_diagram_container");
    if (!diagram)
        return out;
    for (uint32_t i = 0; i < lv_obj_get_child_count(diagram); i++) {
        lv_obj_t* child = lv_obj_get_child(diagram, static_cast<int32_t>(i));
        if (lv_obj_find_by_name(child, "screw_glyph"))
            out.push_back(child);
    }
    return out;
}

const char* glyph_of(lv_obj_t* indicator) {
    return lv_label_get_text(lv_obj_find_by_name(indicator, "screw_glyph"));
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "screws tilt draws one indicator per screw",
                 "[screws_tilt][indicator]") {
    ScrewsTiltPanel panel;
    panel.init_subjects();
    lv_obj_t* root = panel.create(test_screen());
    REQUIRE(root != nullptr);
    panel.on_activate();

    panel.on_screws_tilt_results(reference_and_clockwise());

    const auto found = indicators(root);
    REQUIRE(found.size() == 2);

    // The reference screw is settled: a check on the success fill.
    CHECK(std::strcmp(glyph_of(found[0]), kCheckGlyph) == 0);
    CHECK(lv_color_to_u32(lv_obj_get_style_bg_color(found[0], LV_PART_MAIN)) ==
          lv_color_to_u32(theme_manager_get_color("success")));

    // Klipper's CW reads as the clockwise arrow, on a heavier ring as the worst screw.
    CHECK(std::strcmp(glyph_of(found[1]), kRotateRightGlyph) == 0);
    CHECK(lv_obj_get_style_border_width(found[1], LV_PART_MAIN) >
          lv_obj_get_style_border_width(found[0], LV_PART_MAIN));

    // Clearing the results takes the indicators down.
    panel.on_deactivate(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain();
}

namespace {

std::vector<ScrewTiltResult> two_screws() {
    ScrewTiltResult ref;
    ref.screw_name = "front_left";
    ref.adjustment = "CW 00:00";
    ref.is_reference = true;
    ScrewTiltResult other;
    other.screw_name = "front_right";
    other.adjustment = "CW 00:45";
    return {ref, other};
}

int plate_step_shown() {
    return lv_subject_get_int(lv_xml_get_subject(nullptr, "screws_tilt_plate_off"));
}

int screw_row_visible(size_t index) {
    const std::string name = "screw_" + std::to_string(index) + "_visible";
    return lv_subject_get_int(lv_xml_get_subject(nullptr, name.c_str()));
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "screws tilt results survive the screensaver",
                 "[screws_tilt][suspend]") {
    ScrewsTiltPanel panel;
    panel.init_subjects();
    panel.on_activate();

    SECTION("results on screen before the suspend") {
        panel.on_screws_tilt_results(two_screws());
        REQUIRE(panel.get_state() == ScrewsTiltPanel::State::RESULTS);
        REQUIRE(screw_row_visible(1) == 1);
        panel.on_deactivate(DeactivateReason::Suspended);
        CHECK(helix::display_awake_hold().is_held()); // a suspend is not leaving
    }
    SECTION("results landing behind the screensaver") {
        panel.on_deactivate(DeactivateReason::Suspended);
        panel.on_screws_tilt_results(two_screws());
    }

    panel.on_activate();
    helix::ui::UpdateQueue::instance().drain();

    CHECK(panel.get_state() == ScrewsTiltPanel::State::RESULTS);
    CHECK(screw_row_visible(0) == 1);
    CHECK(screw_row_visible(1) == 1);

    panel.on_deactivate(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(helix::display_awake_hold().is_held());
}

TEST_CASE_METHOD(LVGLTestFixture, "screws tilt results shown are recorded as a bed screws run",
                 "[screws_tilt][history]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    MoonrakerAPI api(client, state);
    auto& history = helix::calibration::CalibrationHistory::instance();
    history.clear();

    ScrewsTiltPanel panel;
    panel.set_client(&client, &api);
    panel.init_subjects();
    panel.on_activate();
    REQUIRE(history.entry("bed_screws") == nullptr);
    CHECK(plate_step_shown() == 0); // not a U1: the intro opens on the screws

    panel.on_screws_tilt_results(two_screws());

    REQUIRE(panel.get_state() == ScrewsTiltPanel::State::RESULTS);
    CHECK(history.entry("bed_screws") != nullptr);

    panel.on_deactivate(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain();
    history.clear();
}

TEST_CASE_METHOD(LVGLTestFixture, "screws tilt intro leads with the plate step on a U1",
                 "[screws_tilt][intro]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::GENERIC_COREXY);
    client.set_additional_objects({"auto_screws_tilt_adjust"});
    helix::PrinterState state;
    state.init_subjects(false);
    MoonrakerAPI api(client, state);
    ScrewsTiltPanel panel;
    panel.set_client(&client, &api);
    panel.init_subjects();
    panel.on_activate();

    CHECK(plate_step_shown() == 1);
    CHECK(std::string(
              lv_subject_get_string(lv_xml_get_subject(nullptr, "screws_tilt_step_num_0"))) == "2");

    // Its sequence homes by itself, so the panel sends no homing of its own first.
    client.clear_gcode_script_history();
    panel.handle_start_clicked();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(client.gcode_script_history().empty());
    CHECK(client.gcode_script_history().front().rfind("AUTO_SCREWS_TILT_ADJUST_ENTRY", 0) == 0);

    panel.on_deactivate(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain();
}

namespace {

ScrewTiltResult make_screw(const char* name, float z, const char* adjustment,
                           bool is_reference = false) {
    ScrewTiltResult s;
    s.screw_name = name;
    s.z_height = z;
    s.adjustment = adjustment;
    s.is_reference = is_reference;
    return s;
}

} // namespace

TEST_CASE("build_screws_tilt_share_text writes one line per screw",
          "[calibration][screws_tilt][share]") {
    struct Row {
        const char* name;
        std::vector<ScrewTiltResult> results;
        const char* body;
    };
    const Row rows[] = {
        {"a bed",
         {make_screw("front_left", 2.075f, "CW 00:20", true),
          make_screw("front_right", 2.0755f, "  CW 00:05  "),
          make_screw("rear_right", -0.125f, "CCW 01:30"), make_screw("rear_left", 0.0f, "   ")},
         "Front Left: z=2.075 base\n"
         "Front Right: z=2.076 CW 00:05\n"
         "Rear Right: z=-0.125 CCW 01:30\n"
         "Rear Left: z=0.000 --"},
        {"no screws", {}, "(no results)"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(build_screws_tilt_share_text(row.results) ==
              std::string("HelixScreen bed screw results\n") + row.body);
    }
}
