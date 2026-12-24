// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_status_preparing_identity.cpp
 * @brief PrintStatusPanel tracks WHICH print it is showing (#1339).
 *
 * Two independent requirements, both on the panel's own copy of the print identity:
 *
 * 1. The panel observes the preparing epoch, as ActivePrintMediaManager does.
 *    Without it, between commit and confirmation the panel's `desired` still
 *    names the PREVIOUS print, so ensure_preview_current() compares the viewer
 *    against a print that already finished, finds no mismatch, and its
 *    clear_gcode never fires in the window it is written for.
 *
 * 2. thumbnail_source_filename_ is retired when a print ends. A print started
 *    outside the app opens no preparing epoch, so without that the panel would
 *    resolve it through the previous print's name indefinitely.
 */

#include "ui_panel_print_status.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/print_status_panel_test_access.h"
#include "core/gcode_filename.h"
#include "core/update_queue.h"
#include "format_utils.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <memory>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using Access = PrintStatusPanelTestAccess;

namespace {

struct PreparingIdentityFixture : public LVGLTestFixture {
    PreparingIdentityFixture() {
        // Own the PrinterState: the panel's observers bind to whatever reference
        // they are handed, and the epoch subject is what these cases drive.
        state_.init_subjects(false);
        panel_ = std::make_unique<PrintStatusPanel>(state_, nullptr);
        // The panel's OWN subjects too. begin_preparing() churns the print
        // state, so the queued on_print_state_changed() apply lands on the
        // first drain() and writes print_controls_enabled_subject_ and
        // gcode_viewer_mode_subject_ — both brought up only here. Skipped,
        // those lv_subject_t members hold construction garbage, and
        // lv_subject_set_int() reads `type` from it: usually a dropped write
        // and a warning, but when the garbage reads as LV_SUBJECT_INT it walks
        // the garbage `subs` list and SIGSEGVs. That crash shows only in an
        // isolated run: in the full suite earlier tests leave different bytes in
        // the recycled allocation. Valgrind reports it as uninitialized reads.
        panel_->init_subjects();
        Access::set_thumbnail_widget(*panel_, lv_image_create(test_screen()));
    }

    ~PreparingIdentityFixture() override {
        panel_.reset();
        state_.deinit_subjects();
    }

    PrintStatusPanel& panel() {
        return *panel_;
    }
    PrinterState& state() {
        return state_;
    }

    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Drive the filename through update_from_status(), where the identity is
    /// decided. Access::set_filename() reaches past that and would leave the
    /// panel reconciling against an identity nothing ever set.
    void report_filename(const std::string& filename) {
        nlohmann::json status = {{"print_stats", {{"filename", filename}}}};
        state_.update_from_status(status);
        drain();
    }

    PrinterState state_;
    std::unique_ptr<PrintStatusPanel> panel_;
};

} // namespace

TEST_CASE_METHOD(PreparingIdentityFixture,
                 "The panel's job identity is set at commit and retired by another job",
                 "[print_status][preparing_identity][1339]") {
    auto& print = state().print_state();
    const auto commit = [&](const char* file) {
        print.begin_preparing(PrintJobRef{file, "", ""});
        drain();
    };
    const auto retire = [&](PreparingExit exit) {
        print.retire_preparing(exit);
        drain();
    };
    report_filename("printA.gcode");
    REQUIRE(Access::identity_override(panel()).empty());

    // Superseded: the printer did not take the job, so it must not resolve the next print.
    commit("never_ran.gcode");
    REQUIRE(Access::identity_override(panel()) == "never_ran.gcode");
    retire(PreparingExit::Superseded);
    REQUIRE(Access::identity_override(panel()).empty());

    // Adopted while Moonraker still reports print A, and kept across a reprint report.
    commit("printB.gcode");
    REQUIRE(Access::identity_override(panel()) == "printB.gcode");
    retire(PreparingExit::Confirmed);
    report_filename("printB.gcode");
    report_filename("printB.gcode");
    REQUIRE(Access::identity_override(panel()) == "printB.gcode");

    // A print started outside the app retires it.
    report_filename("printC.gcode");
    REQUIRE(Access::identity_override(panel()).empty());
    REQUIRE(Access::current_print_filename(panel()) == "printC.gcode");

    // Our confirmed job may be reported under a rewritten temp name.
    commit("mine.gcode");
    retire(PreparingExit::Confirmed);
    report_filename(".helix_temp/modified_1748_mine.gcode");
    REQUIRE(Access::identity_override(panel()) == "mine.gcode");
}

TEST_CASE_METHOD(PreparingIdentityFixture,
                 "Reprint starts the original, not the rewritten temp copy",
                 "[print_status][preparing_identity][reprint]") {
    // print_stats names the rewrite, which is deleted when the print ends.
    const std::string temp = helix::gcode::make_rewritten_gcode_path("parts/benchy.gcode");
    const std::string old_staged = ".helix_temp/modified_1766807545_benchy.gcode";
    struct Row {
        const char* name;
        bool prepared; ///< this session committed parts/benchy.gcode
        std::string report;
        const char* reprint;
    };
    const Row row = GENERATE_COPY(
        Row{"prepared here", true, temp, "parts/benchy.gcode"},
        Row{"after a restart", false, temp, "parts/benchy.gcode"},
        Row{"HelixPrint plugin", false, ".helix_print/full/parts/benchy.gcode",
            "parts/benchy.gcode"},
        // Bare filenames: a same-named root file may exist, and it is the wrong part.
        Row{"older staged name refuses", false, old_staged, ""},
        Row{"older plugin link refuses", false, ".helix_print/benchy.gcode", ""},
        Row{"another client's later print", true,
            helix::gcode::make_rewritten_gcode_path("other/benchy.gcode"), "other/benchy.gcode"},
        Row{"prepared here knows its original", true, old_staged, "parts/benchy.gcode"});
    CAPTURE(row.name);
    if (row.prepared) {
        state().print_state().begin_preparing(PrintJobRef{"parts/benchy.gcode", "", ""});
        state().print_state().retire_preparing(PreparingExit::Confirmed);
        drain();
    }
    report_filename(row.report);

    if (row.report == temp) {
        REQUIRE(Access::current_print_filename(panel()) == temp);
    }
    REQUIRE(Access::reprint_filename(panel()) == row.reprint);
}

TEST_CASE("reprint_target extracts a staged archive plate again, and starts a conversion as is",
          "[print_status][reprint][three_mf]") {
    using helix::gcode::reprint_target;
    const std::string staged = helix::gcode::make_extracted_plate_path("parts/Door.gcode.3mf", 5);

    auto t = reprint_target("parts/Door.gcode.3mf", staged);
    CHECK(t.file == "parts/Door.gcode.3mf");
    CHECK(t.archive_plate == 5);
    // After a restart, the report alone still places archive and plate.
    t = reprint_target("", staged);
    CHECK(t.file == "parts/Door.gcode.3mf");
    CHECK(t.archive_plate == 5);
    // The printer's own conversion printed: that G-code starts as it is.
    t = reprint_target("parts/Door.gcode.3mf", "parts/Door_plate5.gcode");
    CHECK(t.file == "parts/Door_plate5.gcode");
    CHECK(t.archive_plate == 0);
    // A printer that runs the .3mf itself reprints the .3mf.
    t = reprint_target("parts/Door.gcode.3mf", "parts/Door.gcode.3mf");
    CHECK(t.file == "parts/Door.gcode.3mf");
    CHECK(t.archive_plate == 0);
    // Plain G-code is unaffected.
    t = reprint_target("", helix::gcode::make_rewritten_gcode_path("parts/benchy.gcode"));
    CHECK(t.file == "parts/benchy.gcode");
    CHECK(t.archive_plate == 0);
}

TEST_CASE_METHOD(PreparingIdentityFixture,
                 "Preparing remaining is pre-print plus the slicer estimate, counted once",
                 "[print_status][preprint_eta]") {
    // While preparing, print_time_left already carries the pre-print remaining
    // plus the whole job; the panel must not add the pre-print to it again.
    constexpr int kSlicerSeconds = 3600;
    constexpr int kPreprintSeconds = 900;
    auto& print = state().print_state();
    print.begin_preparing(PrintJobRef{"part.gcode", "", ""});
    print.set_estimated_print_time(kSlicerSeconds);
    print.set_print_start_state(PrintStartPhase::HEATING_BED, "Heating bed", 10);
    drain();
    lv_subject_set_int(print.get_print_time_left_subject(), kPreprintSeconds + kSlicerSeconds);
    drain();
    print.set_preprint_remaining_seconds(kPreprintSeconds);
    drain();

    lv_subject_t* shown = lv_xml_get_subject(nullptr, "print_remaining");
    REQUIRE(shown != nullptr);
    REQUIRE(std::string(lv_subject_get_string(shown)) ==
            helix::format::duration_padded(kPreprintSeconds + kSlicerSeconds));
}
