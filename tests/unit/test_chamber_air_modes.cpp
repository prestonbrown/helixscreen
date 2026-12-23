// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_heater_icon_binder.h"
#include "ui_temp_display.h"
#include "ui_temperature_utils.h"

#include "../test_fixtures.h"
#include "chamber_air_modes.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterDiscovery;
using nlohmann::json;
namespace air = helix::chamber_air;
using air::AirMode;

namespace {

PrinterDiscovery printer_with(std::initializer_list<const char*> extra) {
    json objects = json::array({"gcode_move", "toolhead", "extruder"});
    for (const char* o : extra) {
        objects.push_back(o);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// A Creator 5 Pro on Z-Mod with the named air circulation macros.
PrinterDiscovery zmod_c5(std::initializer_list<const char*> macros) {
    json objects = json::array({"gcode_move", "toolhead", "extruder", "zmod", "zmod_color"});
    for (int i = 1; i <= 4; ++i) {
        objects.push_back("gcode_button extruder_pos" + std::to_string(i));
        objects.push_back("gcode_button extruder_grab" + std::to_string(i));
    }
    for (const char* m : macros) {
        objects.push_back(std::string("gcode_macro ") + m);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

PrinterDiscovery full_zmod_c5() {
    return zmod_c5(
        {"AIR_CIRCULATION_INTERNAL", "AIR_CIRCULATION_EXTERNAL", "AIR_CIRCULATION_STOP"});
}

} // namespace

TEST_CASE("chamber air: the macros a printer defines are the modes it offers", "[chamber_air]") {
    const char* const in = "AIR_CIRCULATION_INTERNAL";
    const char* const out = "AIR_CIRCULATION_EXTERNAL";
    const char* const stop = "AIR_CIRCULATION_STOP";
    struct Row {
        const char* name;
        PrinterDiscovery hw;
        std::vector<AirMode> modes;
        const char* recirculate; // gcode per mode; empty: not offered
        const char* exhaust;
        const char* off;
    };
    const Row rows[] = {
        {"Z-Mod Creator 5",
         full_zmod_c5(),
         {AirMode::Recirculate, AirMode::Exhaust, AirMode::Off},
         in,
         out,
         stop},
        {"one macro missing", zmod_c5({stop}), {AirMode::Off}, "", "", stop},
        {"no macros on a C5", zmod_c5({}), {}, "", "", ""},
        // The macros are the capability on any printer.
        {"another printer",
         printer_with({"gcode_macro AIR_CIRCULATION_INTERNAL", "gcode_macro AIR_CIRCULATION_STOP"}),
         {AirMode::Recirculate, AirMode::Off},
         in,
         "",
         stop},
        {"a bare printer", printer_with({}), {}, "", "", ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(air::supported(row.hw) == !row.modes.empty());
        CHECK(air::provider_name(row.hw).empty() == row.modes.empty());
        CHECK(air::modes(row.hw) == row.modes);
        CHECK(air::offers(row.hw, AirMode::Exhaust) == (*row.exhaust != '\0'));
        CHECK(air::mode_gcode(row.hw, AirMode::Recirculate) == row.recirculate);
        CHECK(air::mode_gcode(row.hw, AirMode::Exhaust) == row.exhaust);
        CHECK(air::mode_gcode(row.hw, AirMode::Off) == row.off);
    }
}

TEST_CASE("chamber air: mode ids round-trip and reject anything else", "[chamber_air]") {
    for (AirMode m : {AirMode::Recirculate, AirMode::Exhaust, AirMode::Off}) {
        CHECK(air::parse_mode_id(air::mode_id(m)) == m);
    }
    CHECK(air::parse_mode_id("exhaust") == AirMode::Exhaust);
    CHECK_FALSE(air::parse_mode_id("").has_value());
    CHECK_FALSE(air::parse_mode_id("Exhaust").has_value());
}

// A detachable accessory with mode readback, targets and owned fans.

namespace {

/// The object set a U1 reports around its purifier.
PrinterDiscovery u1() {
    return printer_with({"purifier", "fm175xx_reader", "tool"});
}

} // namespace

TEST_CASE("chamber air: the U1 top cover offers all three modes and reads them back",
          "[chamber_air]") {
    const PrinterDiscovery hw = u1();
    CHECK(air::modes(hw) ==
          std::vector<AirMode>{AirMode::Recirculate, AirMode::Exhaust, AirMode::Off});
    CHECK(air::presence_is_live(hw));
    CHECK(air::reports_mode(hw));
    CHECK(air::takes_targets(hw));
    CHECK(air::guard_floor_pct(hw) == 10);
}

TEST_CASE("chamber air: U1 mode gcode carries the targets", "[chamber_air]") {
    const PrinterDiscovery hw = u1();
    const air::ModeTargets t{38.0, 70, 50};
    CHECK(air::mode_gcode(hw, AirMode::Exhaust, t) ==
          "SET_PURIFIER_MODE MODE=1 FAN_SPEED=0.70 DESIRE_TEMP=38 ALARM_TEMP=39");
    CHECK(air::mode_gcode(hw, AirMode::Recirculate, t) ==
          "SET_PURIFIER_MODE MODE=3 FAN_SPEED=0.50");
    CHECK(air::mode_gcode(hw, AirMode::Off, t) == "SET_PURIFIER_MODE MODE=0");
    // The firmware's own defaults when nothing is stored.
    CHECK(air::mode_gcode(hw, AirMode::Exhaust) ==
          "SET_PURIFIER_MODE MODE=1 FAN_SPEED=0.60 DESIRE_TEMP=42 ALARM_TEMP=43");
}

TEST_CASE("chamber air: fan and filter gcode", "[chamber_air]") {
    const PrinterDiscovery hw = u1();
    CHECK(air::fan_speed_gcode(hw, air::FanRole::Recirculate, 50) ==
          "SET_PURIFIER FAN=inner SPEED=0.50");
    CHECK(air::fan_speed_gcode(hw, air::FanRole::Exhaust, 0) ==
          "SET_PURIFIER FAN=exhaust SPEED=0.00");
    CHECK(air::fan_speed_gcode(hw, air::FanRole::Exhaust, 140) ==
          "SET_PURIFIER FAN=exhaust SPEED=1.00");
    CHECK(air::filter_reset_gcode(hw) == "SET_PURIFIER FAN=inner WORK=0");
}

TEST_CASE("chamber air: Z-Mod keeps action-only modes", "[chamber_air]") {
    const PrinterDiscovery c5 = full_zmod_c5();
    CHECK_FALSE(air::presence_is_live(c5));
    CHECK_FALSE(air::reports_mode(c5));
    CHECK_FALSE(air::takes_targets(c5));
    CHECK(air::owned_fans(c5).empty());
    CHECK(air::guard_floor_pct(c5) == 0);
    CHECK(air::filter_reset_gcode(c5).empty());
    CHECK(air::fan_speed_gcode(c5, air::FanRole::Exhaust, 50).empty());
    CHECK(air::required_status_objects(c5).empty());
    // Targets are ignored by macros.
    CHECK(air::mode_gcode(c5, AirMode::Exhaust, air::ModeTargets{30.0, 10, 10}) ==
          "AIR_CIRCULATION_EXTERNAL");
}

TEST_CASE("chamber air: fan guard", "[chamber_air]") {
    using air::FanGuardAction;
    using air::FanRole;
    SECTION("no mode or Off applies the request as asked") {
        auto g = air::guard_fan_change(std::nullopt, FanRole::Exhaust, 0, 60, 40, 10);
        CHECK(g.action == FanGuardAction::Apply);
        CHECK(g.pct == 0);
        g = air::guard_fan_change(AirMode::Off, FanRole::Recirculate, 5, 60, 40, 10);
        CHECK(g.action == FanGuardAction::Apply);
        CHECK(g.pct == 5);
    }
    SECTION("the fan the mode keeps off refuses any speed") {
        auto g = air::guard_fan_change(AirMode::Exhaust, FanRole::Recirculate, 30, 0, 30, 10);
        CHECK(g.action == FanGuardAction::Blocked);
        // Turning it off is never refused.
        g = air::guard_fan_change(AirMode::Exhaust, FanRole::Recirculate, 0, 0, 30, 10);
        CHECK(g.action == FanGuardAction::Apply);
    }
    SECTION("the driven fan never goes below the floor") {
        auto g = air::guard_fan_change(AirMode::Exhaust, FanRole::Exhaust, 0, 10, std::nullopt, 10);
        CHECK(g.action == FanGuardAction::Apply);
        CHECK(g.pct == 10);
    }
    SECTION("lowering the driven fan below its threshold asks first") {
        auto g = air::guard_fan_change(AirMode::Recirculate, FanRole::Recirculate, 20, 60, 30, 10);
        CHECK(g.action == FanGuardAction::Confirm);
        CHECK(g.pct == 20);
        // Raising toward the threshold, or staying at or above it, does not ask.
        g = air::guard_fan_change(AirMode::Recirculate, FanRole::Recirculate, 25, 20, 30, 10);
        CHECK(g.action == FanGuardAction::Apply);
        g = air::guard_fan_change(AirMode::Recirculate, FanRole::Recirculate, 30, 60, 30, 10);
        CHECK(g.action == FanGuardAction::Apply);
    }
}

// The chamber icon (HeatingIconAnimator) and the temp label must resolve the same color for every
// (mode, current, target): in Maintaining mode the target is a cooling ceiling, not a heat goal,
// so both go through classify_heat_state_with_mode(). Both are driven off the PrinterState chamber
// subjects the production XML binds.

using helix::ChamberMode;
using helix::HeaterType;
using helix::PrinterState;
using helix::ui::HeaterIconBinder;
using helix::ui::UpdateQueue;

namespace {

// TEST_MIRROR_OK: a widget-tree FIXTURE, not a reimplementation, it builds the
// same parent/child shape production XML produces, and the test then calls the
// real HeaterIconBinder::bind() and the real default_icon_name() against it.
// Mirrors the shape HeaterIconBinder::bind() looks for: a container with a
// single child named after the heater's conventional icon glyph.
lv_obj_t* create_icon_root(lv_obj_t* parent, const char* icon_name) {
    lv_obj_t* root = lv_obj_create(parent);
    lv_obj_t* icon = lv_obj_create(root);
    lv_obj_set_name(icon, icon_name);
    return root;
}

lv_color_t icon_text_color(lv_obj_t* icon) {
    return lv_obj_get_style_text_color(icon, LV_PART_MAIN);
}

// temp_display's current-temp label is always the FIRST child created
// (ui_temp_display.cpp's create callback creates it before the optional
// separator/target labels), regardless of show_target, see
// ui_temp_display_create_cb().
lv_color_t label_text_color(lv_obj_t* temp_display_obj) {
    lv_obj_t* current_label = lv_obj_get_child(temp_display_obj, 0);
    return lv_obj_get_style_text_color(current_label, LV_PART_MAIN);
}

bool colors_eq(lv_color_t a, lv_color_t b) {
    return a.red == b.red && a.green == b.green && a.blue == b.blue;
}

} // namespace

// Uses XMLTestFixture (not LVGLTestFixture) specifically because its one-time
// global setup initializes the theme (globals.xml color tokens), without it,
// theme_manager_get_color() falls back to the same value for every token and
// a color-equality assertion would pass vacuously (both sides "agree" only
// because everything resolves to black).
TEST_CASE_METHOD(XMLTestFixture,
                 "chamber icon and label resolve the same color across every mode/current/target",
                 "[heater_binder][temp_display][chamber_mode]") {
    // Icon side: a real chamber_icon_glyph bound through HeaterIconBinder, the
    // same path every production chamber icon (controls panel, print-status
    // cards, temp-stack tile, chamber overlay, chamber home tile) goes through.
    lv_obj_t* icon_root =
        create_icon_root(test_screen(), HeaterIconBinder::default_icon_name(HeaterType::Chamber));
    lv_obj_t* icon = lv_obj_find_by_name(icon_root, "chamber_icon_glyph");
    REQUIRE(icon != nullptr);

    HeaterIconBinder binder;
    REQUIRE(binder.bind(icon_root, state(), HeaterType::Chamber));

    // Label side: a real <temp_display>, bound the same way production XML
    // binds the chamber card (temp_graph_overlay.xml), against the SAME PrinterState chamber
    // subjects the icon binder above reads.
    lv_obj_t* container = lv_obj_create(test_screen());
    const char* attrs[] = {
        "bind_current", "chamber_temp", "bind_target", "chamber_effective_target",
        "bind_mode",    "chamber_mode", "show_target", "true",
        nullptr};
    lv_obj_t* temp_display =
        static_cast<lv_obj_t*>(lv_xml_create(container, "temp_display", attrs));
    REQUIRE(temp_display != nullptr);

    lv_subject_t* current_subj = state().temperature_state().get_chamber_temp_subject();
    lv_subject_t* target_subj = state().temperature_state().get_chamber_effective_target_subject();
    lv_subject_t* mode_subj = state().temperature_state().get_chamber_mode_subject();

    struct Case {
        const char* name;
        int current_deci;
        int target_deci;
        ChamberMode mode;
    };
    // All decidegree values are multiples of 10 to sidestep integer-truncation
    // edge cases at the tolerance boundary: the label classifies in whole
    // degrees (deci_to_degrees() truncates), the icon classifies directly in
    // decidegrees, a value like 2022 would truncate to 202 on the label side
    // while staying 2022 on the icon side, an artifact of the two different
    // units, not a real disagreement.
    const Case cases[] = {
        {"Off", 250, 0, ChamberMode::Off},
        {"Heating: heating", 1500, 2000, ChamberMode::Heating},
        {"Heating: at-temp", 1990, 2000, ChamberMode::Heating},
        {"Heating: cooling", 2100, 2000, ChamberMode::Heating},
        // The regression case: cold and far below the Maintaining ceiling used
        // to render heating-red on the icon while the label stayed neutral.
        {"Maintaining: far below ceiling", 0, 2000, ChamberMode::Maintaining},
        {"Maintaining: at ceiling", 2000, 2000, ChamberMode::Maintaining},
        {"Maintaining: tolerance boundary, still neutral", 2020, 2000, ChamberMode::Maintaining},
        {"Maintaining: above ceiling", 2100, 2000, ChamberMode::Maintaining},
        // Resting classifies exactly like Maintaining (cooling ceiling), so the
        // label/icon pair must also agree there; only the status glyph differs.
        {"Resting: far below standing target", 0, 2000, ChamberMode::Resting},
        {"Resting: at standing target", 2000, 2000, ChamberMode::Resting},
        {"Resting: above standing target", 2100, 2000, ChamberMode::Resting},
    };

    for (const auto& c : cases) {
        INFO("case: " << c.name);
        lv_subject_set_int(mode_subj, static_cast<int>(c.mode));
        lv_subject_set_int(target_subj, c.target_deci);
        lv_subject_set_int(current_subj, c.current_deci);
        UpdateQueue::instance().drain();

        lv_color_t icon_color = icon_text_color(icon);
        lv_color_t label_color = label_text_color(temp_display);
        REQUIRE(colors_eq(icon_color, label_color));
    }

    binder.unbind();
}
