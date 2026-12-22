// tests/unit/test_job_holds_machine.cpp
// SPDX-License-Identifier: GPL-3.0-or-later
//
// `job_holds_machine`: does a job own the toolhead right now? Unlike print_active it reads 1
// through a host-side pre-print block, and XML disables motion controls on it.

#include "../lvgl_test_fixture.h"
#include "core/update_queue.h"
#include "print_lifecycle_state.h"
#include "print_start_phase.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

namespace {

struct JobHoldsMachineFixture : public LVGLTestFixture {
    JobHoldsMachineFixture() {
        state_.init_subjects(false);
    }

    /// set_print_start_state() defers, so drive the queue to quiescence rather
    /// than once - a handler running during a drain can queue more work.
    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    void report_job_state(const char* moonraker_state) {
        state_.update_from_status(json{{"print_stats", {{"state", moonraker_state}}}});
        drain();
    }

    void set_phase(PrintStartPhase phase) {
        state_.print_state().set_print_start_state(phase, "", 0);
        drain();
    }

    int holds() {
        return lv_subject_get_int(state_.print_state().get_job_holds_machine_subject());
    }

    int print_active() {
        return lv_subject_get_int(state_.print_state().get_print_active_subject());
    }

    PrinterState state_;
};

} // namespace

TEST_CASE_METHOD(JobHoldsMachineFixture, "job_holds_machine subject follows the job's lifecycle",
                 "[core][printer_state][job_holds_machine]") {
    REQUIRE(holds() == 0);

    // A host-side pre-print block (the K2's forced bed mesh) homes and probes before the printer
    // is handed the job, so print_active still reads 0.
    report_job_state("standby");
    set_phase(PrintStartPhase::BED_MESH);
    CHECK(print_active() == 0);
    CHECK(holds() == 1);

    // The printer accepts the job while the phase is still live, then the phase ends.
    report_job_state("printing");
    CHECK(holds() == 1);
    set_phase(PrintStartPhase::IDLE);
    CHECK(holds() == 1);
    report_job_state("paused");
    CHECK(holds() == 1);
    CHECK(print_active() == 1);

    for (const char* terminal : {"complete", "cancelled", "error"}) {
        INFO(terminal);
        report_job_state("printing");
        CHECK(holds() == 1);
        report_job_state(terminal);
        CHECK(holds() == 0);
        CHECK(print_active() == 0);
    }

    // print_stats keeps the previous job's terminal state through the next host-side window.
    set_phase(PrintStartPhase::HOMING);
    CHECK(print_active() == 0);
    CHECK(holds() == 1);

    // An abandoned block releases the controls.
    set_phase(PrintStartPhase::IDLE);
    CHECK(holds() == 0);
}

#include "../test_fixtures.h"

#include <fstream>
#include <sstream>
#include <string>

// moves_machine installs the disabled binding on the element itself. Which controls carry it is
// checked by scripts/check_toolhead_census.py.

TEST_CASE_METHOD(XMLTestFixture, "moves_machine installs the toolhead guard by construction",
                 "[ui][xml][job_holds_machine]") {
    const char* attrs[] = {"moves_machine", "true", nullptr};
    lv_obj_t* control = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "lv_obj", attrs));
    REQUIRE(control != nullptr);

    REQUIRE_FALSE(lv_obj_has_state(control, LV_STATE_DISABLED));

    // A host-side pre-print block: print_active stays 0 and only the
    // lifecycle subject moves.
    state().update_from_status(nlohmann::json{{"print_stats", {{"state", "standby"}}}});
    state().print_state().set_print_start_state(helix::PrintStartPhase::BED_MESH, "", 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    REQUIRE(lv_subject_get_int(state().print_state().get_print_active_subject()) == 0);
    REQUIRE(lv_obj_has_state(control, LV_STATE_DISABLED));

    // And it releases - a latched-disabled control is the failure mode.
    state().print_state().set_print_start_state(helix::PrintStartPhase::IDLE, "", 0);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE_FALSE(lv_obj_has_state(control, LV_STATE_DISABLED));

    // Spools on the bed block the same controls with no job at all
    // (prestonbrown/helixscreen#1730).
    state().print_state().set_spool_latch(true);
    REQUIRE(lv_subject_get_int(state().print_state().get_job_holds_machine_subject()) == 0);
    REQUIRE(lv_obj_has_state(control, LV_STATE_DISABLED));
    state().print_state().set_spool_latch(false);
    REQUIRE_FALSE(lv_obj_has_state(control, LV_STATE_DISABLED));

    // So does a firmware routine that moves the machine by itself; one a
    // screen steps through holds nothing.
    state().print_state().set_firmware_activity("Calibrating input shaper", true);
    REQUIRE(lv_obj_has_state(control, LV_STATE_DISABLED));
    state().print_state().set_firmware_activity("Adjusting bed screws", false);
    REQUIRE_FALSE(lv_obj_has_state(control, LV_STATE_DISABLED));
    state().print_state().set_firmware_activity(nullptr, false);
    REQUIRE_FALSE(lv_obj_has_state(control, LV_STATE_DISABLED));
}
