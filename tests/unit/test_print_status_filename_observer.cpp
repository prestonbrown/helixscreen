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
