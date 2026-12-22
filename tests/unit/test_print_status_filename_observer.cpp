// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_status_filename_observer.cpp
 * @brief PrintStatusPanel identity, driven through its REAL entry point (#1339).
 *
 * The other identity suites call PrintStatusPanel::set_filename() directly.
 * Production never does: the printer reports a name, print_filename_subject
 * changes, and consumers react. These cases enter where Moonraker does, through
 * update_from_status(), so the ordering between the identity and the filename
 * subject is on the path under test rather than assumed.
 *
 * PrinterPrintState decides the identity once, before print_filename_ is
 * published, so the panel never resolves a rewritten path into its own override.
 * The cases pin the ordering that keeps that true: a re-entrant set_filename()
 * must not retire an override before it is used.
 *
 * The panel is exercised WITHOUT ActivePrintMediaManager, and the thumbnail is
 * published by hand. That is the point: the invariant is "the panel agrees with
 * whatever identity the manager stamps", so the manager's own behavior must not
 * be in the loop when asserting it.
 */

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
using Access = PrintStatusPanelTestAccess;
using json = nlohmann::json;

namespace {

// Real assets, so lv_image_set_src resolves instead of logging a decoder miss,
// and distinguishable so "which print's image is on screen" is a real assertion.
constexpr const char* kThumbA = "A:assets/images/filament_spool.png";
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
                 "Filename observer: each print's thumbnail replaces the one before",
                 "[print_status][thumbnail][1339]") {
    struct Row {
        const char* name;
        const char* before; ///< a print already on screen, or nullptr
        const char* report;
        const char* effective;
        bool no_override; ///< a name that needs no resolving installs none
    };
    // A rewritten copy after a plain print is the hard one: the re-entrant
    // set_filename(printA) must not leave print A's picture up.
    const char* rewritten = ".helix_temp/modified_1748_Widget.gcode";
    const Row row = GENERATE_COPY(
        Row{"rewritten path reported first", nullptr, rewritten, "Widget.gcode", true},
        Row{"rewritten print after a plain one", "printA.gcode", rewritten, "Widget.gcode", false},
        Row{"plain after plain", "printA.gcode", "printB.gcode", "printB.gcode", true});
    CAPTURE(row.name);
    if (row.before) {
        report_filename(row.before);
        state().print_state().set_print_thumbnail(row.before, kThumbA);
        drain();
        REQUIRE(Access::displayed_src(panel()) == kThumbA);
    }

    report_filename(row.report);
    CHECK(state().print_state().get_effective_print_filename() == row.effective);
    if (row.no_override) {
        CHECK(Access::identity_override(panel()).empty());
    }

    // The manager stamps its publishes with the effective name; the panel must already
    // agree, or it drops every one of them with no retry.
    state().print_state().set_print_thumbnail(row.effective, kThumbB);
    drain();
    CHECK(Access::displayed_src(panel()) == kThumbB);
    CHECK(Access::displayed_file(panel()) == row.effective);
}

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
