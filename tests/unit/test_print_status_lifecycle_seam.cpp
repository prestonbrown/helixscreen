// tests/unit/test_print_status_lifecycle_seam.cpp
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The seam between PrintStatusPanel's private PrintLifecycleState and the published
// `print_lifecycle` subject, and the finished print's frozen numbers.

#include "ui_panel_print_status.h"

#include "../lvgl_test_fixture.h"
#include "core/update_queue.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <memory>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

namespace {

struct PanelLifecycleFixture : public LVGLTestFixture {
    PanelLifecycleFixture() {
        // Own the PrinterState: the panel registers observers against whatever
        // reference it is handed, and register_xml=false keeps these subjects
        // out of the process-wide XML registry, which outlives this frame.
        state_.init_subjects(false);
        panel_ = std::make_unique<PrintStatusPanel>(state_, nullptr);
        // on_print_start_phase_changed() returns early without subjects, so the phase
        // axis would never reach the panel.
        panel_->init_subjects();
        drain();
    }

    ~PanelLifecycleFixture() override {
        panel_.reset();
        helix::ui::UpdateQueue::instance().drain();
    }

    PrinterState& state() {
        return state_;
    }
    PrintStatusPanel& panel() {
        return *panel_;
    }

    /// Drain until quiescent, not once.
    ///
    /// A single drain() is NOT enough here: the panel's observers are
    /// observe<int>, so a handler that runs during a drain can queue further
    /// work, and that work is still pending when drain() returns. A one-shot
    /// drain left the panel one transition behind the published subject and made
    /// every agreement case below look like a production defect.
    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Drive the printer's reported job state, the way Moonraker would.
    void report_job_state(const char* moonraker_state) {
        state_.update_from_status(json{{"print_stats", {{"state", moonraker_state}}}});
        drain();
    }

    /// Raise or clear a pre-print phase.
    void set_phase(helix::PrintStartPhase phase) {
        state_.print_state().set_print_start_state(phase, "", 0);
        drain();
    }

    /// What the app-wide authority says.
    PrintState published() const {
        return static_cast<PrintState>(lv_subject_get_int(
            const_cast<PrinterState&>(state_).print_state().get_print_lifecycle_subject()));
    }

    /// What the panel believes.
    PrintState panel_state() const {
        return panel_->get_state();
    }

    PrinterState state_;
    std::unique_ptr<PrintStatusPanel> panel_;
};

} // namespace

// Agreement

TEST_CASE_METHOD(PanelLifecycleFixture,
                 "panel and published lifecycle agree from preparing through complete",
                 "[print_status][lifecycle_seam]") {
    const auto agree = [this](PrintState expected) {
        CAPTURE(static_cast<int>(expected));
        REQUIRE(published() == expected);
        REQUIRE(panel_state() == expected);
    };
    // A live pre-print phase outranks the job state: PRINT_START runs inside `printing`.
    set_phase(helix::PrintStartPhase::HOMING);
    agree(PrintState::Preparing);
    report_job_state("printing");
    agree(PrintState::Preparing);
    set_phase(helix::PrintStartPhase::IDLE);
    agree(PrintState::Printing);
    report_job_state("paused");
    agree(PrintState::Paused);
    report_job_state("printing");
    agree(PrintState::Printing);

    // Complete persists, so the badge and Reprint stay reachable.
    report_job_state("complete");
    agree(PrintState::Complete);
    report_job_state("complete");
    agree(PrintState::Complete);

    // A host-side pre-start block runs while print_stats still reads the last job's end.
    set_phase(helix::PrintStartPhase::BED_MESH);
    agree(PrintState::Preparing);
}

// The Complete freeze

TEST_CASE_METHOD(PanelLifecycleFixture, "a completed print keeps its numbers when Moonraker zeroes",
                 "[print_status][lifecycle_seam][freeze]") {
    // This is what the panel's latches buy, and why deleting them would change
    // behavior rather than simplify. Moonraker reports zeroed
    // progress/layers the moment a finished print settles to STANDBY; the
    // Complete screen must keep showing what the print actually did.
    state_.update_from_status(json{{"print_stats",
                                    {{"state", "printing"},
                                     {"print_duration", 600.0},
                                     {"info", {{"current_layer", 240}, {"total_layer", 240}}}}},
                                   {"display_status", {{"progress", 0.73}}}});
    drain();
    REQUIRE(panel_state() == PrintState::Printing);
    REQUIRE(panel_->get_progress() == 73);

    state_.update_from_status(json{{"print_stats", {{"state", "complete"}}}});
    drain();
    REQUIRE(panel_state() == PrintState::Complete);

    // Moonraker zeroes everything as the job settles.
    state_.update_from_status(json{{"print_stats",
                                    {{"state", "standby"},
                                     {"print_duration", 0.0},
                                     {"info", {{"current_layer", 0}, {"total_layer", 0}}}}},
                                   {"display_status", {{"progress", 0.0}}}});
    drain();

    // The freeze, asserted positively on the value it actually protects.
    //
    // Asserting only `panel_state() != PrintState::Printing` would be a
    // tautology: derive_print_state(STANDBY, 0) is Idle under every possible
    // implementation, so six of the seven enum values satisfy it and deleting
    // every latch in the panel would leave it green.
    //
    // The lifecycle DOES go Complete -> Idle here, by design - that is the
    // `print_ended` edge (print_lifecycle_state.cpp), which is what releases the
    // thumbnail, gcode and viewer. The Complete SCREEN outlives it via
    // print_outcome, not via this enum. What must not move is the latched
    // progress. Note the expected value is 100, not the 73 last reported:
    // should_freeze_complete forces the terminal values on the ->Complete edge,
    // which is why a finished print reads 100% / 240 of 240 / 0s rather than
    // whatever the final sample happened to catch. Moonraker reports
    // 0 by then and the panel must still say 100.
    REQUIRE(panel_state() == PrintState::Idle);
    REQUIRE(panel_->get_progress() == 100);
}

// The per-job resets: a side effect, not a state value
//
// Every other test in this file asserts which STATE the panel holds. That is
// exactly what missed this: for a print started in-app the panel is already
// Preparing when Moonraker reports printing, so on_job_state_changed() derives
// Preparing == current, returns state_changed=false and bails before the resets.
// Panel and published lifecycle still AGREE the whole way, so an agreement
// assertion passes while every side effect behind that early return is skipped.

TEST_CASE_METHOD(PanelLifecycleFixture,
                 "a print started in-app still clears the previous print's end-overlay dismissal",
                 "[print_status][lifecycle_seam][resets]") {
    lv_subject_t* dismissed = lv_xml_get_subject(nullptr, "end_overlay_dismissed");
    REQUIRE(dismissed != nullptr);

    // Print A finishes and the user dismisses its end overlay.
    report_job_state("printing");
    report_job_state("complete");
    lv_subject_set_int(dismissed, 1);
    drain();
    REQUIRE(lv_subject_get_int(dismissed) == 1);

    // Print B is started FROM THE PANEL: the phase is raised before the printer
    // reports anything, which is what makes the job-state edge invisible.
    set_phase(helix::PrintStartPhase::INITIALIZING);
    REQUIRE(panel_state() == PrintState::Preparing);

    report_job_state("printing");
    REQUIRE(panel_state() == PrintState::Preparing); // phase still outranks

    // PRINT_START ends. This is the only edge that sees print B at all.
    set_phase(helix::PrintStartPhase::IDLE);
    REQUIRE(panel_state() == PrintState::Printing);

    // Print B must be able to show its own outcome.
    REQUIRE(lv_subject_get_int(dismissed) == 0);
}
