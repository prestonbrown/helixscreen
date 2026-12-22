// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_firmware_activity.cpp
 * @brief What a firmware says the printer is busy with: the provider table,
 *        and the banner subjects PrinterPrintState derives from it.
 */

#include "../lvgl_test_fixture.h"
#include "core/update_queue.h"
#include "firmware_activity.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "translation_loader.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterDiscovery;
using nlohmann::json;
namespace activity = helix::firmware_activity;

namespace {

PrinterDiscovery u1() {
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"toolhead", "machine_state_manager", "fm175xx_reader"}));
    return hw;
}

json main_state(int value) {
    return {{"machine_state_manager", {{"main_state", value}}}};
}

} // namespace

TEST_CASE("firmware activity: only a marked U1 reads a routine, and some hold the machine",
          "[firmware_activity]") {
    PrinterDiscovery generic;
    generic.parse_objects(json::array({"toolhead"}));
    // The object name alone is too generic to identify the firmware.
    PrinterDiscovery unmarked;
    unmarked.parse_objects(json::array({"toolhead", "machine_state_manager"}));
    CHECK(activity::required_status_objects(u1()) ==
          json{{"machine_state_manager", json::array({"main_state"})}});
    CHECK(activity::required_status_objects(generic).empty());

    enum Reads { kNothing, kIdle, kShown, kHolds };
    const struct {
        const char* name;
        PrinterDiscovery hw;
        json status;
        Reads reads;
    } rows[] = {
        {"a routine of the firmware's own", u1(), main_state(14), kHolds},
        {"one a screen steps through", u1(), main_state(2), kShown},
        {"idle", u1(), main_state(0), kIdle},
        {"a print", u1(), main_state(1), kIdle},
        {"filament loading", u1(), main_state(9), kIdle},
        {"a delta without the field", u1(), {{"machine_state_manager", json::object()}}, kNothing},
        {"another object only", u1(), {{"toolhead", json::object()}}, kNothing},
        {"generic printer", generic, main_state(14), kNothing},
        {"unmarked object", unmarked, main_state(14), kNothing},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto a = activity::from_status(row.hw, row.status);
        REQUIRE(a.has_value() == (row.reads != kNothing));
        if (a) {
            CHECK(a->busy() == (row.reads >= kShown));
            CHECK(a->holds_motion == (row.reads == kHolds));
        }
    }
    CHECK(std::string(activity::from_status(u1(), main_state(14))->label) ==
          "Calibrating motor vibration compensation");
}

TEST_CASE_METHOD(LVGLTestFixture, "firmware activity: the banner shows only outside a print",
                 "[firmware_activity]") {
    helix::PrinterState state;
    state.init_subjects(false);
    auto& ps = state.print_state();
    ps.set_firmware_activity("Calibrating input shaper", true);
    CHECK(lv_subject_get_int(ps.get_firmware_activity_shown_subject()) == 1);
    CHECK(std::string(lv_subject_get_string(ps.get_firmware_activity_text_subject())) ==
          "Calibrating input shaper");

    // A print shows its own steps.
    state.update_from_status(json{{"print_stats", {{"state", "printing"}}}});
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(lv_subject_get_int(ps.get_job_holds_machine_subject()) == 1);
    CHECK(lv_subject_get_int(ps.get_firmware_activity_shown_subject()) == 0);

    state.update_from_status(json{{"print_stats", {{"state", "standby"}}}});
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(lv_subject_get_int(ps.get_firmware_activity_shown_subject()) == 1);

    // Discovering the next printer forgets the previous one's routine.
    state.set_hardware(helix::PrinterDiscovery{});
    CHECK(lv_subject_get_int(ps.get_firmware_activity_shown_subject()) == 0);
    CHECK(lv_subject_get_int(ps.get_machine_motion_blocked_subject()) == 0);
    CHECK(std::string(lv_subject_get_string(ps.get_firmware_activity_text_subject())).empty());
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "firmware activity: a U1 status frame raises the banner and the compensation state",
    "[firmware_activity][stepper_resonance_cal]") {
    helix::PrinterState state;
    state.init_subjects(false);
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"toolhead", "machine_state_manager", "fm175xx_reader",
                                  "phase_stepping_calibrate", "stepper_resonance_calibrate"}));
    state.set_hardware(hw);
    auto& ps = state.print_state();
    REQUIRE(lv_subject_get_int(ps.get_firmware_activity_shown_subject()) == 0);
    REQUIRE_FALSE(state.capabilities_state().motor_compensation_calibrated());

    json frame = main_state(14);
    frame["stepper_resonance_calibrate"] = {{"auto_enable", true}, {"calibration_valid", true}};
    state.update_from_status(frame);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK(lv_subject_get_int(ps.get_firmware_activity_shown_subject()) == 1);
    CHECK(lv_subject_get_int(ps.get_machine_motion_blocked_subject()) == 1);
    CHECK(state.capabilities_state().motor_compensation_on());
    CHECK(state.capabilities_state().motor_compensation_calibrated());
}
