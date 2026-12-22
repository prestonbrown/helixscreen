// SPDX-License-Identifier: GPL-3.0-or-later
//
// The contextual E-Stop is up from the moment the machine starts moving, which a host-side
// pre-print block does before Moonraker reports a print.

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

TEST_CASE_METHOD(EstopVisibilityFixture, "estop is visible while a job or pre-print block has it",
                 "[recovery][estop][preparing]") {
    using Phase = helix::PrintStartPhase;
    report_job_state("standby");
    CHECK(visible() == 0);

    // A host-side block homes and probes while print_stats has not mentioned a job.
    set_phase(Phase::BED_MESH);
    CHECK(visible() == 1);
    set_phase(Phase::IDLE); // abandoned
    CHECK(visible() == 0);

    // print_stats holds the previous job's terminal state for the whole block.
    report_job_state("complete");
    set_phase(Phase::HOMING);
    CHECK(visible() == 1);
    set_phase(Phase::IDLE);

    // No blink across the hand-off from block into print.
    report_job_state("standby");
    set_phase(Phase::BED_MESH);
    CHECK(visible() == 1);
    report_job_state("printing");
    CHECK(visible() == 1);
    set_phase(Phase::IDLE);
    CHECK(visible() == 1);
    report_job_state("paused");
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
