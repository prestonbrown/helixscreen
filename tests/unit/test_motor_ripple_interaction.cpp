// SPDX-License-Identifier: GPL-3.0-or-later
// Interaction tests for the Vertical Artifact Check overlay: what the Start, Try Again, motor
// and Cancel buttons do, and that a refused start never moves the printer.

#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_panel_motor_ripple.h"
#include "ui_stepper_resonance_cal_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/part_on_bed.h"
#include "app_globals.h"
#include "bed_occupancy_state.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "motor_ripple_store.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::ui::MotorRipplePanel;

namespace {

struct RippleInteractionFixture : LVGLUITestFixture {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    PrinterState& state = get_printer_state();
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::GENERIC_COREXY};
    std::unique_ptr<MoonrakerAPI> api;
    IMoonrakerAPI* previous_api = nullptr;
    BedOccupancyState* previous_bed = nullptr;

    RippleInteractionFixture() {
        for (auto& p : panels) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels.data());
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPI>(client, state);
        previous_api = get_moonraker_api();
        previous_bed = get_bed_occupancy_state();
        set_bed_occupancy_state(nullptr);
        set_moonraker_api(api.get());
        lv_subject_set_int(state.print_state().get_machine_motion_blocked_subject(), 0);
    }

    ~RippleInteractionFixture() override {
        lv_subject_set_int(state.print_state().get_machine_motion_blocked_subject(), 0);
        set_bed_occupancy_state(previous_bed);
        set_moonraker_api(previous_api);
        ModalStack::instance().clear();
        StaticPanelRegistry::instance().destroy_all();
        pump();
    }

    void open() {
        REQUIRE(helix::ui::get_motor_ripple_panel().show(lv_screen_active()));
        pump();
        client.clear_gcode_script_history();
    }

    void pump() {
        for (int i = 0; i < 3; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(30);
        }
    }

    lv_obj_t* named(const char* name) {
        lv_obj_t* o = lv_obj_find_by_name(lv_screen_active(), name);
        REQUIRE(o != nullptr);
        return o;
    }

    std::string subject_text(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_string(s);
    }

    bool shown(const char* name) {
        return !lv_obj_is_hidden(named(name));
    }

    void click(const char* name) {
        lv_obj_send_event(named(name), LV_EVENT_CLICKED, nullptr);
        pump();
    }

    int subject_int(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }
};

} // namespace

TEST_CASE_METHOD(RippleInteractionFixture,
                 "Motor ripple: opening shows the Start view and sends nothing",
                 "[motor_ripple][ui_interaction]") {
    open();
    CHECK(subject_int("ripple_view") == static_cast<int>(MotorRipplePanel::View::Start));
    CHECK(shown("ripple_start"));
    CHECK_FALSE(shown("ripple_error"));
    CHECK(client.gcode_script_history().empty());
}

TEST_CASE_METHOD(RippleInteractionFixture,
                 "Motor ripple: Start while a print holds the machine fails and moves nothing",
                 "[motor_ripple][ui_interaction]") {
    open();
    lv_subject_set_int(state.print_state().get_machine_motion_blocked_subject(), 1);
    // Refused on the click itself, not after the printer's facts fail to arrive.
    lv_obj_send_event(named("btn_ripple_start"), LV_EVENT_CLICKED, nullptr);

    CHECK(subject_int("ripple_view") == static_cast<int>(MotorRipplePanel::View::Error));
    CHECK(shown("ripple_error"));
    CHECK_FALSE(shown("ripple_start"));
    CHECK(client.gcode_script_history().empty());

    // Try Again returns to Start, where a free machine starts the run.
    lv_subject_set_int(state.print_state().get_machine_motion_blocked_subject(), 0);
    click("btn_ripple_error_again");
    CHECK(subject_int("ripple_view") == static_cast<int>(MotorRipplePanel::View::Start));
    CHECK(shown("ripple_start"));
}

TEST_CASE_METHOD(RippleInteractionFixture,
                 "Motor ripple: Start with no printer connection fails instead of running",
                 "[motor_ripple][ui_interaction]") {
    open();
    set_moonraker_api(nullptr);
    click("btn_ripple_start");

    CHECK(subject_int("ripple_view") == static_cast<int>(MotorRipplePanel::View::Error));
    CHECK(shown("ripple_error"));
}

TEST_CASE_METHOD(RippleInteractionFixture,
                 "Motor ripple: Start on a clear bed enters the run, and Cancel leaves the overlay",
                 "[motor_ripple][ui_interaction]") {
    open();
    // The run is Running until the printer's facts arrive; look before they do.
    lv_obj_send_event(named("btn_ripple_start"), LV_EVENT_CLICKED, nullptr);
    CHECK(subject_int("ripple_view") == static_cast<int>(MotorRipplePanel::View::Running));
    CHECK_FALSE(shown("ripple_start"));
    REQUIRE(shown("btn_ripple_cancel"));

    click("btn_ripple_cancel");
    CHECK_FALSE(NavigationManager::instance().has_open_overlays());
}

TEST_CASE_METHOD(RippleInteractionFixture,
                 "Motor ripple: a run the host cannot measure fails with no move sent",
                 "[motor_ripple][ui_interaction]") {
    open();
    click("btn_ripple_start");

    // The mock printer has no accelerometer socket to read.
    CHECK(subject_int("ripple_view") == static_cast<int>(MotorRipplePanel::View::Error));
    CHECK(shown("ripple_error"));
    CHECK(client.gcode_script_history().empty());
}

TEST_CASE_METHOD(RippleInteractionFixture,
                 "Motor ripple: a part on the bed asks first, and declining starts no run",
                 "[motor_ripple][ui_interaction]") {
    PrinterState& bed_state = state;
    helix::test::PartOnBed bed(bed_state);
    set_bed_occupancy_state(&bed.state());
    bed.put(true, 30.0);

    open();
    click("btn_ripple_start");
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    CHECK(subject_int("ripple_view") == static_cast<int>(MotorRipplePanel::View::Start));

    helix::test::answer_top_modal("btn_secondary");
    CHECK(subject_int("ripple_view") == static_cast<int>(MotorRipplePanel::View::Start));
    CHECK(client.gcode_script_history().empty());

    click("btn_ripple_start");
    lv_obj_send_event(lv_obj_find_by_name(ModalStack::instance().top_dialog(), "btn_primary"),
                      LV_EVENT_CLICKED, nullptr);
    CHECK(subject_int("ripple_view") == static_cast<int>(MotorRipplePanel::View::Running));
    set_bed_occupancy_state(nullptr);
}

TEST_CASE_METHOD(RippleInteractionFixture, "Motor ripple: the motor buttons pick the chart's motor",
                 "[motor_ripple][ui_interaction]") {
    open();
    // The chart and its motor buttons show once the run is on.
    lv_obj_send_event(named("btn_ripple_start"), LV_EVENT_CLICKED, nullptr);
    REQUIRE(shown("btn_ripple_motor_y"));
    click("btn_ripple_motor_y");
    CHECK(subject_int("ripple_motor") == 1);
    click("btn_ripple_motor_x");
    CHECK(subject_int("ripple_motor") == 0);
}

TEST_CASE_METHOD(RippleInteractionFixture,
                 "Motor ripple: the intro shows the saved check's speeds to avoid",
                 "[motor_ripple][ui_interaction]") {
    auto& cache = calibration::ripple::RippleResultCache::instance();

    SECTION("no saved check") {
        cache.clear();
        open();
        CHECK(subject_int("ripple_now") == 0);
        CHECK(shown("ripple_now_never"));
        CHECK_FALSE(shown("ripple_now_speeds"));
    }

    SECTION("a saved check with bands") {
        calibration::ripple::SweepResult saved;
        saved.unix_time = 1764000000;
        saved.bands = {
            {calibration::ripple::MotorId::StepperX, 77.0f, 96.95f, 2, 86.3f, 3011.0f, 215.75f}};
        cache.save(*api, saved);
        open();
        CHECK(subject_int("ripple_now") == 1);
        CHECK(subject_text("ripple_now_speeds") == "77-97 mm/s");
        CHECK(shown("ripple_now_speeds"));
        CHECK_FALSE(shown("ripple_now_never"));
    }

    SECTION("a saved check where no speed stood out") {
        cache.save(*api, calibration::ripple::SweepResult{});
        open();
        CHECK(subject_int("ripple_now") == 2);
        CHECK(shown("ripple_now_clear"));
        CHECK_FALSE(shown("ripple_now_speeds"));
    }
    cache.clear();
}

namespace {

/// A U1 on firmware 2.2.0: phase stepping, with its compensation report.
struct PhaseSteppingRipple : RippleInteractionFixture {
    PrinterDiscovery previous_hw = state.get_discovery();
    PhaseSteppingRipple() {
        PrinterDiscovery hw;
        hw.parse_objects(
            nlohmann::json::array({"gcode_move", "toolhead", "extruder", "phase_stepping stepper_x",
                                   "phase_stepping stepper_y", "phase_stepping_calibrate",
                                   "stepper_resonance_calibrate"}));
        state.set_hardware(hw);
    }
    ~PhaseSteppingRipple() override {
        state.capabilities_state().set_motor_compensation(false, false);
        state.set_hardware(previous_hw);
    }
};

} // namespace

TEST_CASE_METHOD(PhaseSteppingRipple,
                 "Motor ripple: a calibrated printer's live report turns on the comparison",
                 "[motor_ripple][ui_interaction][stepper_resonance_cal]") {
    state.capabilities_state().set_motor_compensation(true, true);
    open();
    CHECK(subject_int("ripple_compare") == 1);
}

TEST_CASE_METHOD(PhaseSteppingRipple, "Motor compensation switch saves the printer's own setting",
                 "[motor_ripple][ui_interaction][stepper_resonance_cal]") {
    helix::ui::init_stepper_resonance_cal_row_handler();
    lv_event_cb_t toggled = lv_xml_get_event_cb(nullptr, "on_motor_compensation_toggled");
    REQUIRE(toggled != nullptr);
    lv_obj_t* sw = lv_switch_create(lv_screen_active());
    lv_obj_add_event_cb(sw, toggled, LV_EVENT_VALUE_CHANGED, nullptr);
    client.clear_gcode_script_history();

    lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_remove_state(sw, LV_STATE_CHECKED);
    lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
    pump();

    CHECK(client.gcode_script_history() ==
          std::vector<std::string>{"PHASE_STEPPING_AUTO_ENABLE ENABLE=1",
                                   "PHASE_STEPPING_AUTO_ENABLE ENABLE=0"});
    lv_obj_delete(sw);
}
