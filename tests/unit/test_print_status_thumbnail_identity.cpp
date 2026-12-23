// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_print_status.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/print_status_panel_test_access.h"
#include "core/update_queue.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

// PrintStatusPanel adopts a shared thumbnail only when it was produced
//        for the file the panel is showing.
//
// `print_thumbnail_path` is a shared subject with a single writer
// (ActivePrintMediaManager) but no ordering relative to the panel's own view of
// which file is printing. Applying whatever landed and stamping
// `displayed_file_` with the panel's OWN current filename, without checking that
// the path was produced for that file, would let a late result for the previous
// print convince ensure_preview_current() that the current file is already on
// screen. Panel activation, re-entry and the next print start would all become
// no-ops: the wrong image would stick permanently rather than transiently.
//
// PrinterState::set_print_thumbnail() stores the source filename before it
// publishes the path, so an observer can compare identity instead of guessing.

namespace {

// A real asset, so lv_image_set_src resolves instead of logging a decoder miss.
// Deliberately NOT benchy_thumbnail_white.png: that is the no-thumbnail
// placeholder AND the subject's initial value, so publishing it would be a
// no-op write that never fires the observer these cases are about.
constexpr const char* kThumbPath = "A:assets/images/printer_400.png";

/// Owns a PrintStatusPanel with a thumbnail widget attached, which is what the
/// XML build normally supplies. Without it the observer's image branch, the
/// branch that carries the stamp, never runs and the test would pass for the
/// wrong reason.
struct PrintStatusThumbFixture : public LVGLTestFixture {
    PrintStatusThumbFixture() {
        // Own the PrinterState rather than sharing the global one: the panel's
        // observer is registered against whatever reference it is handed, and a
        // path left behind by an earlier test would be delivered to it the
        // moment it subscribes (observe<const char*> fires on registration).
        // register_xml=false keeps these subjects out of the process-wide XML
        // registry, which outlives this stack frame.
        state_.init_subjects(false);
        panel_ = std::make_unique<PrintStatusPanel>(state_, nullptr);
        PrintStatusPanelTestAccess::set_thumbnail_widget(*panel_, lv_image_create(test_screen()));
    }

    ~PrintStatusThumbFixture() override {
        panel_.reset();
        helix::ui::UpdateQueue::instance().drain();
    }

    PrinterState& state() {
        return state_;
    }
    PrintStatusPanel& panel() {
        return *panel_;
    }

    /// Drive the filename the way Moonraker does. PrinterPrintState decides the
    /// print's identity here, before print_filename_ is published - calling
    /// PrintStatusPanel::set_filename() directly bypasses that, so the panel
    /// would be reconciling against an identity nothing ever set.
    void report_filename(const std::string& filename) {
        nlohmann::json status = {{"print_stats", {{"filename", filename}}}};
        state_.update_from_status(status);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    PrinterState state_;
    std::unique_ptr<PrintStatusPanel> panel_;
};

} // namespace

TEST_CASE_METHOD(PrintStatusThumbFixture,
                 "PrintStatusPanel: a thumbnail published for another file is ignored",
                 "[print_status][thumbnail]") {
    report_filename("current.gcode");
    helix::ui::UpdateQueue::instance().drain();

    // A late publish belonging to the PREVIOUS print.
    state().print_state().set_print_thumbnail("previous.gcode", kThumbPath);
    helix::ui::UpdateQueue::instance().drain();

    // The stamp is the self-sealing half: claiming current.gcode is on screen
    // makes ensure_preview_current() a permanent no-op.
    CHECK(PrintStatusPanelTestAccess::displayed_file(panel()) != "current.gcode");
    CHECK(PrintStatusPanelTestAccess::cached_thumbnail_path(panel()).empty());
}

TEST_CASE_METHOD(PrintStatusThumbFixture,
                 "PrintStatusPanel: a thumbnail arriving before any filename is adopted",
                 "[print_status][thumbnail]") {
    // PrintStartController pre-sets a USB thumbnail before the filename observer
    // fires. With no effective filename yet there is nothing to compare against,
    // so the value must still be taken.
    state().print_state().set_print_thumbnail("usb_model.gcode", kThumbPath);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(PrintStatusPanelTestAccess::cached_thumbnail_path(panel()) == kThumbPath);
    CHECK(PrintStatusPanelTestAccess::displayed_file(panel()) == "usb_model.gcode");
}

// A second real asset, so both publishes resolve and the two are distinguishable.
constexpr const char* kThumbPathB = "A:assets/images/filament_spool.png";

TEST_CASE_METHOD(PrintStatusThumbFixture,
                 "PrintStatusPanel: a thumbnail source that stops describing the print is retired",
                 "[print_status][thumbnail]") {
    // The identity override names the effective filename for BOTH the display
    // name and the thumbnail lookup, so an override left set across a print
    // boundary makes every later filename change compare against the OLD name.
    // The panel then never registers that a new print began - which stales the
    // thumbnail AND suppresses the stale-geometry clear in ensure_preview_current(),
    // because gcode_mismatch is computed off that same comparison. One override,
    // two symptoms.
    //
    // The panel's own print-ended retirement cannot be relied on to prevent it:
    // that path is gated on print_ended, which is going_idle only
    // (print_lifecycle_state.cpp:80), and any non-zero start phase forces
    // Preparing (:34), so the Complete->Idle edge is swallowed for any print
    // started from the app. The override must therefore be retired when it stops
    // describing the incoming filename.
    state().print_state().set_print_identity_override("printA.gcode");
    report_filename("printA.gcode");
    state().print_state().set_print_thumbnail("printA.gcode", kThumbPath);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(PrintStatusPanelTestAccess::cached_thumbnail_path(panel()) == kThumbPath);

    // Next print starts externally, so nothing re-points the override at it.
    report_filename("printB.gcode");
    state().print_state().set_print_thumbnail("printB.gcode", kThumbPathB);
    helix::ui::UpdateQueue::instance().drain();

    // The override no longer describes the incoming file, so it must be dropped
    // rather than pinning the panel to the previous print.
    CHECK(PrintStatusPanelTestAccess::identity_override(panel()).empty());
    CHECK(PrintStatusPanelTestAccess::cached_thumbnail_path(panel()) == kThumbPathB);
    CHECK(PrintStatusPanelTestAccess::displayed_file(panel()) == "printB.gcode");
}

// Rewritten temp paths
//
// A print HelixScreen prepared runs from a rewritten copy, and print_stats
// reports THAT path. ActivePrintMediaManager auto-resolves it back to the
// original (active_print_media_manager.cpp, `resolved != filename` branch) and
// publishes the thumbnail under the original name. The panel has no such
// auto-resolve: with no override set it takes print_stats' path verbatim.
//
// Normally the override hides that gap, because a print started from the app
// routes through PrintStartController -> set_print_identity_override(). The gap is
// exposed when this process never started the job: an app restart or a
// reconnect while the rewritten copy is already printing. Both sides then name
// the same print differently, so every publish fails the observer's identity
// check AND ensure_preview_current()'s adopt branch - which do not retry - and
// the widget keeps whatever it was showing for the whole job, while the display
// name (written by the manager) is correct. (prestonbrown/helixscreen#1339)

TEST_CASE_METHOD(PrintStatusThumbFixture,
                 "PrintStatusPanel: a rewritten temp path resolves to the manager's identity",
                 "[print_status][thumbnail][1339]") {
    // Restart mid-print: print_stats names the rewritten copy and nothing has
    // set the identity override, because this process never committed the job.
    report_filename(".helix_temp/modified_1748_Widget.gcode");
    helix::ui::UpdateQueue::instance().drain();

    // The manager publishes under the resolved original, as it always does.
    state().print_state().set_print_thumbnail("Widget.gcode", kThumbPath);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(PrintStatusPanelTestAccess::cached_thumbnail_path(panel()) == kThumbPath);
    CHECK(PrintStatusPanelTestAccess::displayed_file(panel()) == "Widget.gcode");
}

TEST_CASE_METHOD(PrintStatusThumbFixture,
                 "PrintStatusPanel: a rewritten temp path adopts a thumbnail published first",
                 "[print_status][thumbnail][1339]") {
    // Production ordering: the manager observes print_filename immediately and
    // the panel's own observer is deferred, so the publish lands while the panel
    // still names the PREVIOUS print and the path observer correctly drops it.
    // What recovers it is ensure_preview_current()'s adopt branch, once the
    // filename catches up. Drive it that way - reaching the panel through the
    // observer alone would leave the previous print's image on screen and let
    // the src assertion pass for the wrong reason.
    report_filename("printA.gcode");
    state().print_state().set_print_thumbnail("printA.gcode", kThumbPathB);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(PrintStatusPanelTestAccess::displayed_src(panel()) == kThumbPathB);

    state().print_state().set_print_thumbnail("Widget.gcode", kThumbPath);
    helix::ui::UpdateQueue::instance().drain();

    report_filename(".helix_temp/modified_1748_Widget.gcode");
    helix::ui::UpdateQueue::instance().drain();

    CHECK(PrintStatusPanelTestAccess::displayed_src(panel()) == kThumbPath);
    CHECK(PrintStatusPanelTestAccess::displayed_file(panel()) == "Widget.gcode");
}

// The no-thumbnail placeholder
//
// The shared path subject never publishes the empty string. A file whose
// thumbnail has not been fetched (or does not exist) is published as
// PrinterPrintState::no_thumbnail_placeholder(), and ActivePrintMediaManager
// publishes it FOR the incoming file as its clear when a new print starts
// (active_print_media_manager.cpp, process_filename). So identity matches while
// the image on screen is a generic stand-in.
//
// That makes the placeholder the one value the panel must show without claiming
// the preview is current: displayed_file_ is the marker decide_preview_action()
// reads, and stamping it retires the reload. The manager already draws this
// distinction in has_thumbnail_for(), whose comment spells out the consequence
// of getting it wrong, "every print would stop at the placeholder".
// (prestonbrown/helixscreen#1339)

TEST_CASE_METHOD(PrintStatusThumbFixture,
                 "PrintStatusPanel: a published placeholder is shown but not marked current",
                 "[print_status][thumbnail][1339]") {
    const std::string placeholder = helix::PrinterPrintState::no_thumbnail_placeholder();

    report_filename("printA.gcode");
    state().print_state().set_print_thumbnail("printA.gcode", kThumbPath);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(PrintStatusPanelTestAccess::displayed_file(panel()) == "printA.gcode");

    // printB starts and the manager clears: the placeholder, published for the
    // file that is now printing, before any fetch has run.
    report_filename("printB.gcode");
    state().print_state().set_print_thumbnail("printB.gcode", placeholder);
    helix::ui::UpdateQueue::instance().drain();

    // It goes on screen, that IS what "no thumbnail yet" looks like, and the
    // alternative is leaving printA's image up.
    CHECK(PrintStatusPanelTestAccess::displayed_src(panel()) == placeholder);

    // But the marker must not say printB's thumbnail is up, or nothing ever
    // asks for it again and the print runs to completion on the stand-in.
    CHECK(PrintStatusPanelTestAccess::displayed_file(panel()) != "printB.gcode");

    // The real image still lands when the fetch completes.
    state().print_state().set_print_thumbnail("printB.gcode", kThumbPathB);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(PrintStatusPanelTestAccess::displayed_src(panel()) == kThumbPathB);
    CHECK(PrintStatusPanelTestAccess::displayed_file(panel()) == "printB.gcode");
}

TEST_CASE_METHOD(PrintStatusThumbFixture,
                 "PrintStatusPanel: adopting a placeholder leaves the preview reloadable",
                 "[print_status][thumbnail][1339]") {
    // Same rule, reached through ensure_preview_current()'s adopt branch instead
    // of the path observer. Production ordering puts it there: the manager
    // observes print_filename immediately while the panel's observer is
    // deferred, so the publish lands under the PREVIOUS name, the path observer
    // correctly drops it, and the adopt branch is what applies it once the
    // filename catches up. Both branches stamp displayed_file_, so both need the
    // exclusion.
    const std::string placeholder = helix::PrinterPrintState::no_thumbnail_placeholder();

    report_filename("printA.gcode");
    state().print_state().set_print_thumbnail("printA.gcode", kThumbPath);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(PrintStatusPanelTestAccess::displayed_file(panel()) == "printA.gcode");

    // Published while the panel still names printA: dropped by the observer.
    state().print_state().set_print_thumbnail("printB.gcode", placeholder);
    helix::ui::UpdateQueue::instance().drain();

    // Filename catches up; the adopt branch applies the published value.
    report_filename("printB.gcode");
    helix::ui::UpdateQueue::instance().drain();

    CHECK(PrintStatusPanelTestAccess::displayed_src(panel()) == placeholder);
    CHECK(PrintStatusPanelTestAccess::displayed_file(panel()) != "printB.gcode");
}

// PrintStatusPanel identity, driven through its REAL entry point (#1339).
//
// The other identity suites call PrintStatusPanel::set_filename() directly.
// Production never does: the printer reports a name, print_filename_subject
// changes, and consumers react. These cases enter where Moonraker does, through
// update_from_status(), so the ordering between the identity and the filename
// subject is on the path under test rather than assumed.
//
// PrinterPrintState decides the identity once, before print_filename_ is
// published, so the panel never resolves a rewritten path into its own override.
// The cases pin the ordering that keeps that true: a re-entrant set_filename()
// must not retire an override before it is used.
//
// The panel is exercised WITHOUT ActivePrintMediaManager, and the thumbnail is
// published by hand. That is the point: the invariant is "the panel agrees with
// whatever identity the manager stamps", so the manager's own behavior must not
// be in the loop when asserting it.

using Access = PrintStatusPanelTestAccess;
using json = nlohmann::json;

namespace {

constexpr const char* kThumbB = "A:assets/images/printer_400.png";

struct FilenameObserverFixture : public LVGLTestFixture {
    FilenameObserverFixture() {
        state_.init_subjects(false);
        panel_ = std::make_unique<PrintStatusPanel>(state_, nullptr);
        Access::set_thumbnail_widget(*panel_, lv_image_create(test_screen()));
    }

    ~FilenameObserverFixture() override {
        panel_.reset();
        state_.deinit_subjects();
    }

    PrintStatusPanel& panel() {
        return *panel_;
    }
    PrinterState& state() {
        return state_;
    }

    /// Drive the filename the way Moonraker does, then let the panel's deferred
    /// observer run. Nested queue_update calls are why drain_until_empty, not drain.
    void report_filename(const std::string& filename) {
        json status = {{"print_stats", {{"filename", filename}}}};
        state_.update_from_status(status);
        drain();
    }

    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    PrinterState state_;
    std::unique_ptr<PrintStatusPanel> panel_;
};

} // namespace

TEST_CASE_METHOD(FilenameObserverFixture,
                 "Filename observer: a QIDI power-loss resume shows the gcodes file's thumbnail",
                 "[print_status][thumbnail][2342]") {
    // QIDI's resume prints its own copy, which print_stats names by absolute path or
    // relative to printer_data for the rest of the job.
    struct Row {
        bool discovered_qidi;
        const char* report;
        const char* effective;
    };
    const Row row = GENERATE(Row{false, "/home/qidi/printer_data/.cache/Cube_PLA_4m42s.gcode.3mf",
                                 "Cube_PLA_4m42s.gcode.3mf"},
                             Row{true, ".cache/Disc PETG.gcode", "Disc PETG.gcode"});
    CAPTURE(row.report);
    if (row.discovered_qidi) {
        helix::PrinterDiscovery qidi;
        qidi.parse_objects(json::array({"gcode_macro DETECT_INTERRUPTION", "save_variables"}));
        state().set_hardware(qidi);
    }
    report_filename(row.report);
    CHECK(state().print_state().get_effective_print_filename() == row.effective);

    state().print_state().set_print_thumbnail(row.effective, kThumbB);
    drain();
    CHECK(Access::displayed_src(panel()) == kThumbB);
}
