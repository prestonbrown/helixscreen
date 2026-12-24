// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"
#include "ui_panel_bed_mesh.h"
#include "ui_panel_calibration_tool_offset.h"
#include "ui_panel_calibration_zoffset.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/bed_mesh_panel_test_access.h"
#include "../test_helpers/part_on_bed.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/zoffset_calibration_test_access.h"
#include "app_globals.h"
#include "bed_occupancy_state.h"
#include "bed_plate_context.h"
#include "calibration_owned_heat.h"
#include "connection_state.h"
#include "core/update_queue.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "subject_initializer.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::CalibrationOwnedHeat;
using json = nlohmann::json;

namespace {

class OwnedHeatFixture : public LVGLTestFixture {
  public:
    std::vector<std::string> offs;
    CalibrationOwnedHeat heat{"test", [this](const std::string& h) { offs.push_back(h); }};

    OwnedHeatFixture() {
        helix::PrinterStateTestAccess::reset(get_printer_state());
        get_printer_state().init_subjects(false);
        set_link(true);
    }

    static void set_link(bool up) {
        lv_subject_set_int(
            get_printer_state().network_state().get_printer_connection_state_subject(),
            static_cast<int>(up ? helix::ConnectionState::CONNECTED
                                : helix::ConnectionState::DISCONNECTED));
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    static void set_bed_target(double target) {
        get_printer_state().update_from_status(
            {{"heater_bed", {{"temperature", 24.0}, {"target", target}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    static void set_job(const char* wire) {
        get_printer_state().update_from_status({{"print_stats", {{"state", wire}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

} // namespace

TEST_CASE_METHOD(OwnedHeatFixture, "owned heat holds only what it will clear", "[heater_hold]") {
    REQUIRE_FALSE(heat.held());

    SECTION("owning takes the hold and turning off releases it") {
        heat.own("heater_bed", 60);
        CHECK(heat.held());
        CHECK(helix::CleanupHold::any_held_signal_safe());
        heat.turn_off();
        CHECK(offs == std::vector<std::string>{"heater_bed"});
        CHECK_FALSE(heat.held());
        CHECK_FALSE(heat.any());
    }

    SECTION("a heater that already had a target is cleared on the normal ending only") {
        heat.own("heater_bed", 60, /*hold=*/false);
        CHECK_FALSE(heat.held());
        heat.before_disconnect();
        CHECK(offs.empty());
    }

    SECTION("the same heater cleared twice sends once") {
        heat.own("heater_bed", 60);
        heat.turn_off();
        heat.turn_off();
        CHECK(offs.size() == 1);
    }

    SECTION("releasing one heater leaves the other owned") {
        heat.own("heater_bed", 60);
        heat.own("extruder", 200);
        heat.release("heater_bed");
        CHECK_FALSE(heat.owns("heater_bed"));
        CHECK(heat.owns("extruder"));
        CHECK(heat.held());
        heat.turn_off();
        CHECK(offs == std::vector<std::string>{"extruder"});
    }

    SECTION("adopting a heater takes the new run's hold") {
        heat.own("heater_bed", 60, /*hold=*/false);
        heat.own("heater_bed", 60);
        CHECK(heat.held());
        heat.before_disconnect();
        CHECK(offs == std::vector<std::string>{"heater_bed"});
    }

    SECTION("firmware takes over a target that is still the run's") {
        heat.own("heater_bed", 60);
        set_bed_target(60.0);
        heat.let_firmware_set("heater_bed");
        set_bed_target(75.0);
        heat.turn_off();
        CHECK(offs == std::vector<std::string>{"heater_bed"});
    }

    SECTION("firmware never takes over a target someone else set") {
        heat.own("heater_bed", 60);
        set_bed_target(80.0);
        heat.let_firmware_set("heater_bed");
        heat.turn_off();
        CHECK(offs.empty());
    }

    SECTION("forgetting drops the heat without a send") {
        heat.own("heater_bed", 60);
        heat.forget();
        CHECK(offs.empty());
        CHECK_FALSE(heat.held());
    }

    SECTION("a job that has started keeps its bed") {
        heat.own("heater_bed", 60);
        set_job("printing");
        heat.turn_off();
        CHECK(offs.empty());
        CHECK_FALSE(heat.held());
    }

    SECTION("disconnecting with the link already down sends nothing and lets go") {
        heat.own("heater_bed", 60);
        set_link(false);
        heat.before_disconnect();
        CHECK(offs.empty());
        CHECK_FALSE(heat.held());
    }
}

TEST_CASE_METHOD(OwnedHeatFixture, "an off the link was down for waits for the reconnect",
                 "[heater_hold]") {
    heat.own("heater_bed", 60);
    set_bed_target(60.0);
    set_link(false);
    heat.turn_off();
    REQUIRE(heat.owes_off("heater_bed"));
    REQUIRE(offs.empty());
    CHECK(heat.held());
    CHECK_FALSE(heat.settle_timer_armed());

    SECTION("nothing goes out while the link is still down") {
        heat.flush_owed();
        CHECK(offs.empty());
        CHECK(heat.owes_off("heater_bed"));
    }

    SECTION("it goes out after the reconnect settles") {
        set_link(true);
        REQUIRE(heat.settle_timer_armed());
        heat.flush_owed();
        CHECK(offs == std::vector<std::string>{"heater_bed"});
        CHECK_FALSE(heat.held());
        CHECK_FALSE(heat.settle_timer_armed());
    }

    SECTION("a target set while the link was down is left alone") {
        set_link(true);
        set_bed_target(90.0);
        heat.flush_owed();
        CHECK(offs.empty());
        CHECK_FALSE(heat.held());
    }

    SECTION("a new run adopts the heat and owes nothing") {
        heat.own("heater_bed", 60);
        CHECK_FALSE(heat.owes_off("heater_bed"));
        CHECK(heat.held());
    }

    SECTION("disconnecting after the reconnect sends the owed off") {
        set_link(true);
        heat.before_disconnect();
        CHECK(offs == std::vector<std::string>{"heater_bed"});
        CHECK_FALSE(heat.settle_timer_armed());
    }
}

TEST_CASE_METHOD(OwnedHeatFixture, "teardown gives both calibration panels their turn",
                 "[heater_hold]") {
    auto& mesh = helix::ui::BedMeshPanelTestAccess::heat(get_global_bed_mesh_panel());
    auto& zoffset = ZOffsetCalibrationTestAccess::heat(get_global_zoffset_cal_panel());
    mesh.own("heater_bed", 60);
    zoffset.own("heater_bed", 45);
    REQUIRE(mesh.held());
    REQUIRE(zoffset.held());

    SubjectInitializer initializer;
    initializer.before_disconnect();

    CHECK_FALSE(mesh.held());
    CHECK_FALSE(zoffset.held());
    CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
}

// A calibration asks one question before the machine moves, and that question
// also stands for "the bed is clear".

using namespace helix;

namespace {

class StartConfirmFixture : public LVGLUITestFixture {
  public:
    StartConfirmFixture() {
        get_printer_state().init_subjects(false);
        helix::ui::modal_init_subjects();
        bed_ = std::make_unique<helix::test::PartOnBed>(get_printer_state());
        helix::ui::UpdateQueue::instance().drain();
        previous_ = get_bed_occupancy_state();
        set_bed_occupancy_state(&bed_->state());
        // A part is on the bed, of a height the file did not record.
        bed_->put(true, std::nullopt);
    }
    ~StartConfirmFixture() override {
        set_bed_occupancy_state(previous_);
        bed_.reset();
        bed_.reset();
    }

    void answer(const char* button) {
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        REQUIRE(dialog != nullptr);
        lv_obj_send_event(lv_obj_find_by_name(dialog, button), LV_EVENT_CLICKED, nullptr);
        process_lvgl(50);
        helix::ui::UpdateQueue::instance().drain();
    }

    std::unique_ptr<helix::test::PartOnBed> bed_;
    BedOccupancyState* previous_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(StartConfirmFixture, "A calibration's one question marks the bed cleared",
                 "[calibration_start][bed_plate]") {
    AsyncLifetimeGuard owner;
    int starts = 0;
    int declines = 0;
    const auto ask = [&] {
        confirm_calibration_start(
            "Find the cutter?", "Clear the bed first.", "Start", owner.token(),
            [&starts] { ++starts; }, [&declines] { ++declines; });
    };

    ask();
    answer("btn_secondary");
    CHECK(starts == 0);
    CHECK(declines == 1);
    CHECK(bed_->state().current().occupied);

    ask();
    answer("btn_primary");
    CHECK(starts == 1);
    CHECK_FALSE(bed_->state().current().occupied);
    // Nothing asks "Is the bed clear?" after it.
    CHECK(ModalStack::instance().top_dialog() == nullptr);
}

TEST_CASE_METHOD(StartConfirmFixture, "Tool offsets ask one question with a print on the bed",
                 "[calibration_start][tool_offset_cal]") {
    PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array(
        {"toolchanger", "tool T0", "tool T1", "gcode_macro CALIBRATE_TOOL_OFFSETS"}));
    get_printer_state().set_hardware(hw);

    helix::ui::ToolOffsetCalibrationPanel panel;
    panel.init_subjects();
    panel.start_calibration();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    answer("btn_primary");
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK_FALSE(bed_->state().current().occupied);
    panel.cleanup();
    get_printer_state().set_hardware(PrinterDiscovery{});
}
