// SPDX-License-Identifier: GPL-3.0-or-later
//
// The contextual E-Stop must be reachable from the moment the machine starts
// moving - which is BEFORE Moonraker reports a print.
//
// A host-side pre-start block (the K2's forced bed mesh) homes and probes while
// print_stats.state still reads standby, or the PREVIOUS job's terminal state.
// Hand-ORing the raw job state with "print_start_phase != 0" and watching two
// subjects would be job_holds_machine(print_lifecycle) spelled out, so
// EmergencyStopOverlay asks the lifecycle once, through one observer.
//
// This file asserts estop_visible == 1 during a pre-print block, which nothing
// else does.

#include "ui_emergency_stop.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "print_start_phase.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <lvgl.h>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;

namespace {

struct EstopVisibilityFixture : public LVGLUITestFixture {
    EstopVisibilityFixture() {
        auto& estop = EmergencyStopOverlay::instance();
        estop.init(state(), api());
        estop.create();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    void report_job_state(const char* wire) {
        state().update_from_status(json{{"print_stats", {{"state", wire}}}});
        drain();
    }

    void set_phase(helix::PrintStartPhase phase) {
        state().print_state().set_print_start_state(phase, "", 0);
        drain();
    }

    int visible() {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "estop_visible");
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }
};

} // namespace

TEST_CASE_METHOD(EstopVisibilityFixture, "estop is hidden when nothing owns the machine",
                 "[recovery][estop][preparing]") {
    report_job_state("standby");
    CHECK(visible() == 0);
}

TEST_CASE_METHOD(EstopVisibilityFixture, "estop is visible while printing and while paused",
                 "[recovery][estop][preparing]") {
    report_job_state("printing");
    CHECK(visible() == 1);

    report_job_state("paused");
    CHECK(visible() == 1);
}

TEST_CASE_METHOD(EstopVisibilityFixture,
                 "estop is visible during a HOST-side pre-print block, where the wire says standby",
                 "[recovery][estop][preparing]") {
    // The case the second observer existed for. The toolhead is homing and
    // probing; print_stats has not mentioned a job yet.
    report_job_state("standby");
    set_phase(helix::PrintStartPhase::BED_MESH);
    CHECK(visible() == 1);
}

TEST_CASE_METHOD(EstopVisibilityFixture,
                 "estop is visible during a pre-print block that follows a finished job",
                 "[recovery][estop][preparing]") {
    // print_stats holds the PREVIOUS job's terminal state for the whole window,
    // so a predicate keyed on "not terminal" would hide the button here.
    report_job_state("complete");
    set_phase(helix::PrintStartPhase::HOMING);
    CHECK(visible() == 1);
}

TEST_CASE_METHOD(EstopVisibilityFixture, "estop hides again once the block is abandoned",
                 "[recovery][estop][preparing]") {
    // A latched-visible E-Stop is less harmful than a latched-hidden one, but it
    // still means the button never goes away on an idle printer.
    report_job_state("standby");
    set_phase(helix::PrintStartPhase::BED_MESH);
    REQUIRE(visible() == 1);

    set_phase(helix::PrintStartPhase::IDLE);
    CHECK(visible() == 0);
}

TEST_CASE_METHOD(EstopVisibilityFixture,
                 "estop stays visible across the hand-off from block into print",
                 "[recovery][estop][preparing]") {
    // The button must not blink off at the moment the printer accepts the job.
    report_job_state("standby");
    set_phase(helix::PrintStartPhase::BED_MESH);
    REQUIRE(visible() == 1);

    report_job_state("printing");
    CHECK(visible() == 1);

    set_phase(helix::PrintStartPhase::IDLE);
    CHECK(visible() == 1);

    report_job_state("complete");
    CHECK(visible() == 0);
}

TEST_CASE_METHOD(EstopVisibilityFixture,
                 "estop is visible while the app runs a machine-moving script with no job",
                 "[recovery][estop][preparing][pa_tuner][machine_busy]") {
    // A tuner's PRINT_START runs as a console script: the machine homes and
    // heats while print_stats still reads standby.
    report_job_state("standby");
    REQUIRE(visible() == 0);
    {
        helix::MachineBusyToken busy;
        busy.acquire();
        CHECK(visible() == 1);

        // The script ending into a print keeps the button up across the hand-off.
        report_job_state("printing");
        busy.reset();
        CHECK(visible() == 1);
        report_job_state("standby");
        CHECK(visible() == 0);

        busy.acquire();
        CHECK(visible() == 1);
    }
    // Destroying the token (the flow closing) releases it.
    CHECK(visible() == 0);
}
