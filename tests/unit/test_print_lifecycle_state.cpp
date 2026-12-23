// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_print_status.h"

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <memory>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

class PrintLifecycleStateTestAccess {
  public:
    static void set_state(PrintLifecycleState& s, PrintState state) {
        s.current_state_ = state;
    }
    static void set_progress(PrintLifecycleState& s, int p) {
        s.current_progress_ = p;
    }
    static void set_layers(PrintLifecycleState& s, int cur, int total) {
        s.current_layer_ = cur;
        s.total_layers_ = total;
    }
    static void set_elapsed(PrintLifecycleState& s, int secs) {
        s.elapsed_seconds_ = secs;
    }
    static void set_remaining(PrintLifecycleState& s, int secs) {
        s.remaining_seconds_ = secs;
    }
    static void set_gcode_loaded(PrintLifecycleState& s, bool loaded) {
        s.gcode_loaded_ = loaded;
    }
};

using TA = PrintLifecycleStateTestAccess;

namespace {
struct Ending {
    PrintJobState job;
    PrintOutcome outcome;
    int progress, layer; // what the display is left showing
};
// A print canceled or failed at 42%, layer 37 of 100.
const Ending kEndings[] = {{PrintJobState::COMPLETE, PrintOutcome::COMPLETE, 100, 100},
                           {PrintJobState::CANCELLED, PrintOutcome::CANCELLED, 42, 37},
                           {PrintJobState::ERROR, PrintOutcome::ERROR, 42, 37}};
} // namespace

// Moonraker's zeros arrive in the same batch as the end of a print, before and after STANDBY.
TEST_CASE("a finished print keeps its display until the next one", "[lifecycle][race][viewer]") {
    for (const Ending& end : kEndings) {
        CAPTURE(static_cast<int>(end.job));
        PrintLifecycleState sm;
        TA::set_state(sm, PrintState::Printing);
        TA::set_progress(sm, 42);
        TA::set_layers(sm, 37, 100);
        TA::set_elapsed(sm, 3600);
        TA::set_remaining(sm, 600);
        TA::set_gcode_loaded(sm, true);

        auto result = sm.on_job_state_changed(end.job, end.outcome);
        CHECK_FALSE(result.print_ended);
        CHECK(result.should_show_viewer);
        CHECK(sm.gcode_loaded());
        if (end.job == PrintJobState::COMPLETE) {
            CHECK(sm.remaining_seconds() == 0);
        }
        CHECK_FALSE(sm.on_job_state_changed(end.job, end.outcome).state_changed);

        for (const bool idle : {false, true}) {
            CAPTURE(idle);
            if (idle) {
                auto ended = sm.on_job_state_changed(PrintJobState::STANDBY, PrintOutcome::NONE);
                CHECK(ended.print_ended);
                CHECK_FALSE(sm.gcode_loaded());
            }
            CHECK_FALSE(sm.on_progress_changed(0));
            CHECK_FALSE(sm.on_layer_changed(0, 100, true));
            CHECK_FALSE(sm.on_duration_changed(0, PrintOutcome::NONE));
            CHECK_FALSE(sm.on_time_left_changed(0, PrintOutcome::NONE));
            CHECK(sm.progress() == end.progress);
            CHECK(sm.current_layer() == end.layer);
            CHECK(sm.elapsed_seconds() == 3600);
        }
        CHECK(sm.map_current_layer_to_viewer(2900) == end.layer * 29);
    }
}

TEST_CASE("a pre-print phase holds Preparing until it clears", "[lifecycle][preparing]") {
    const std::pair<PrintJobState, PrintState> rows[] = {
        {PrintJobState::PRINTING, PrintState::Printing},
        {PrintJobState::PAUSED, PrintState::Paused},
        {PrintJobState::STANDBY, PrintState::Idle}};
    for (const auto& [job, after] : rows) {
        CAPTURE(static_cast<int>(job));
        PrintLifecycleState sm;
        CHECK(sm.on_start_phase_changed(1, PrintJobState::PRINTING));
        CHECK(sm.state() == PrintState::Preparing);
        // The preprint observer owns the clock while preparing.
        CHECK_FALSE(sm.on_duration_changed(120, PrintOutcome::NONE));
        CHECK(sm.on_start_phase_changed(0, job));
        CHECK(sm.state() == after);
    }
}

TEST_CASE("duration is ignored once the print has an outcome", "[lifecycle][guard]") {
    PrintLifecycleState sm;
    TA::set_state(sm, PrintState::Printing);
    TA::set_elapsed(sm, 500);
    CHECK_FALSE(sm.on_duration_changed(100, PrintOutcome::COMPLETE));
    CHECK(sm.elapsed_seconds() == 500);
}

namespace {

class TestableRunoutGuidanceModal : public RunoutGuidanceModal {
  public:
    using RunoutGuidanceModal::on_cancel;
    using RunoutGuidanceModal::on_ok;
    using RunoutGuidanceModal::on_quaternary;
    using RunoutGuidanceModal::on_quinary;
    using RunoutGuidanceModal::on_senary;
    using RunoutGuidanceModal::on_tertiary;
};

} // namespace

// Each button must reach its own callback: one of them cancels the print.
TEST_CASE_METHOD(LVGLTestFixture, "RunoutGuidanceModal: each button runs only its own callback",
                 "[characterization][modals]") {
    TestableRunoutGuidanceModal modal;
    std::string called;
    modal.set_on_load_filament([&]() { called += "load "; });
    modal.set_on_unload_filament([&]() { called += "unload "; });
    modal.set_on_purge([&]() { called += "purge "; });
    modal.set_on_resume([&]() { called += "resume "; });
    modal.set_on_cancel_print([&]() { called += "cancel "; });
    modal.set_on_ok_dismiss([&]() { called += "dismiss "; });

    const std::pair<void (TestableRunoutGuidanceModal::*)(), const char*> buttons[] = {
        {&TestableRunoutGuidanceModal::on_ok, "load "},
        {&TestableRunoutGuidanceModal::on_cancel, "resume "},
        {&TestableRunoutGuidanceModal::on_tertiary, "cancel "},
        {&TestableRunoutGuidanceModal::on_quaternary, "unload "},
        {&TestableRunoutGuidanceModal::on_quinary, "purge "},
        {&TestableRunoutGuidanceModal::on_senary, "dismiss "}};
    for (const auto& [press, expected] : buttons) {
        CAPTURE(expected);
        called.clear();
        (modal.*press)();
        CHECK(called == expected);
    }
}

// print_progress_display / print_progress_text are the pair the print-status bar and its
// percentage label bind to; the two must never show different numbers.

namespace {

// Read the pair back the way XML bindings do.
int display_pct(PrinterState& ps) {
    return lv_subject_get_int(ps.print_state().get_print_progress_display_subject());
}
std::string display_text(PrinterState& ps) {
    return lv_subject_get_string(ps.print_state().get_print_progress_text_subject());
}

// Feed a Moonraker status payload through the real parser.
void push_status(PrinterState& ps, const std::string& state, double progress) {
    nlohmann::json status;
    status["print_stats"]["state"] = state;
    status["virtual_sdcard"]["progress"] = progress;
    ps.update_from_status(status);
}

struct ProgressFixture : public HelixTestFixture {
    ProgressFixture() : ps(get_printer_state()) {
        PrinterStateTestAccess::reset(ps);
        ps.init_subjects(false);
    }
    PrinterState& ps;
};

} // namespace

TEST_CASE_METHOD(ProgressFixture, "progress display follows a print and holds 100% after it",
                 "[print_status][progress]") {
    auto check = [this](int pct) {
        CHECK(display_pct(ps) == pct);
        CHECK(display_text(ps) == std::to_string(pct) + "%");
    };
    push_status(ps, "printing", 0.47);
    check(47);
    push_status(ps, "printing", 0.98);
    push_status(ps, "complete", 0.98);
    check(100);
    // Moonraker zeroes the file progress with STANDBY. The raw subject follows it, which the
    // time-estimate seeding relies on; the display pair does not.
    push_status(ps, "standby", 0.0);
    check(100);
    CHECK(lv_subject_get_int(ps.print_state().get_print_progress_subject()) == 0);
    push_status(ps, "printing", 0.05);
    check(5);
}

TEST_CASE_METHOD(ProgressFixture, "cancelled print holds its progress rather than jumping to 100",
                 "[print_status][progress]") {
    push_status(ps, "printing", 0.32);
    push_status(ps, "cancelled", 0.32);
    push_status(ps, "standby", 0.0);

    REQUIRE(display_pct(ps) == 32);
    REQUIRE(display_text(ps) == "32%");
}

// The seam between PrintStatusPanel's private PrintLifecycleState and the published
// `print_lifecycle` subject, and the finished print's frozen numbers.

using json = nlohmann::json;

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
