// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 356C LLC

#include "ui_panel_print_select.h"
#include "ui_print_preparation_manager.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ad5x_ifs_test_access.h"
#include "../test_helpers/ams_backend_probes.h"
#include "../test_helpers/print_start_collector_test_access.h"
#include "ams_backend.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_mock.h"
#include "ams_backend_qidi.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "ams_remap.h"
#include "core/update_queue.h"
#include "gcode_ops_detector.h"
#include "moonraker_client_mock.h"
#include "print_start_collector.h"
#include "print_start_profile.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "start_macro_injection.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterState;
using helix::PrintStartPhase;
using json = nlohmann::json;
using helix::AmsBackend;
using helix::gcode::PrintStartCallInfo;
using helix::gcode::ScanResult;

namespace {

const json kInjecting = {{"virtual_sdcard", {{"auto_creator5_start", true}}}};

} // namespace

TEST_CASE("Reforge's ff_print runs its before-macro ahead of the file",
          "[print][collector][start_macro][reforge]") {
    // Klipper4FlashForge/firmware eda86c1: ff_print.py wraps SDCARD_PRINT_FILE
    // and M23 and runs before_macro (default FF_BEFORE_PRINT_START) first;
    // ff-print-macros.cfg's FF_BEFORE_PRINT_START runs START_PRINT only while
    // its variable_prepare is on. configfile.settings carries the section with
    // its defaults, names lowercased, values as Klipper read them.
    const json ff_print = {{"before_macro", "FF_BEFORE_PRINT_START"},
                           {"after_macro", "FF_AFTER_PRINT_END"}};
    auto prepare = [](const char* value) {
        return json{{"variable_prepare", value}, {"variable_prepare_on_m23", "0"}};
    };

    SECTION("the shipped macro with prepare on") {
        CHECK(helix::firmware_runs_start_macro_before_file(
            json{{"ff_print", ff_print}, {"gcode_macro ff_before_print_start", prepare("1")}}));
    }
    SECTION("a before_macro without a prepare variable prepares") {
        CHECK(helix::firmware_runs_start_macro_before_file(
            json{{"ff_print", ff_print},
                 {"gcode_macro ff_before_print_start", {{"gcode", "START_PRINT"}}}}));
    }
    SECTION("no body for the before_macro: nothing is known to run before the file") {
        CHECK_FALSE(helix::firmware_runs_start_macro_before_file(json{{"ff_print", ff_print}}));
        CHECK_FALSE(helix::firmware_runs_start_macro_before_file(
            json{{"ff_print", {{"before_macro", "MY_PREP"}}},
                 {"gcode_macro ff_before_print_start", prepare("1")}}));
    }
    SECTION("prepare off, in any spelling Klipper reads as false") {
        for (const char* off : {"0", "False", "0.0", "None", " 0 ", "''", "\"\""}) {
            INFO(off);
            CHECK_FALSE(helix::firmware_runs_start_macro_before_file(
                json{{"ff_print", ff_print}, {"gcode_macro ff_before_print_start", prepare(off)}}));
        }
    }
    SECTION("a before_macro of the user's own is the one whose prepare counts") {
        const json own = {{"before_macro", "MY_PREP"}};
        CHECK_FALSE(helix::firmware_runs_start_macro_before_file(
            json{{"ff_print", own}, {"gcode_macro my_prep", prepare("0")}}));
        CHECK(helix::firmware_runs_start_macro_before_file(
            json{{"ff_print", own}, {"gcode_macro my_prep", prepare("1")}}));
    }
    SECTION("a gcode_macro of that name without ff_print says nothing") {
        CHECK_FALSE(helix::firmware_runs_start_macro_before_file(
            json{{"gcode_macro ff_before_print_start", prepare("1")}}));
    }
}

namespace {

class StartMacroGateFixture : public LVGLTestFixture {
  public:
    StartMacroGateFixture() {
        state_.init_subjects(false);
        lv_subject_set_int(state_.print_state().get_print_active_subject(), 1);
        client_ = std::make_unique<MoonrakerClientMock>();
        collector_ = PrintStartCollector::create(*client_, state_);
        collector_->set_profile(PrintStartProfile::load_default());
    }

    ~StartMacroGateFixture() override {
        if (collector_->is_active()) {
            collector_->stop();
        }
        collector_.reset();
        client_.reset();
    }

    /// Start a run with the printer reporting @p position before any frame.
    void start(bool injects, uint64_t position) {
        helix::PrinterDiscovery hw;
        hw.parse_start_macro_injection(injects ? kInjecting : json::object());
        state_.set_hardware(hw);
        drain();
        client_->set_object_status("virtual_sdcard", {{"file_position", position}});
        collector_->start();
        drain();
    }

    void stop() {
        collector_->stop();
        drain();
    }

    void report_position(uint64_t position) {
        client_->dispatch_status_update({{"virtual_sdcard", {{"file_position", position}}}});
        drain();
    }

    void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }

    PrintStartPhase phase() {
        return static_cast<PrintStartPhase>(
            lv_subject_get_int(state_.print_state().get_print_start_phase_subject()));
    }

    bool seen_zero() {
        return PrintStartCollectorTestAccess::start_macro_seen_zero(*collector_);
    }

  private:
    PrinterState state_;
    std::unique_ptr<MoonrakerClientMock> client_;
    std::shared_ptr<PrintStartCollector> collector_;
};

} // namespace

TEST_CASE_METHOD(StartMacroGateFixture,
                 "pre-print ends when a firmware-run start macro returns and the file streams",
                 "[print][collector][start_macro]") {
    // The collector starts before the new file loads, while the position is still where the
    // previous job finished.
    start(/*injects=*/true, /*position=*/1234567);
    CHECK_FALSE(seen_zero());

    // The macro, KAMP's purge line included, runs at position 0.
    report_position(0);
    REQUIRE(seen_zero());
    CHECK(phase() != PrintStartPhase::COMPLETE);

    report_position(1872);
    CHECK(phase() == PrintStartPhase::COMPLETE);
}

TEST_CASE_METHOD(StartMacroGateFixture,
                 "a streaming file says nothing about pre-print without the firmware's start macro",
                 "[print][collector][start_macro]") {
    start(/*injects=*/false, /*position=*/0);
    report_position(0);
    CHECK_FALSE(seen_zero());

    report_position(1872);
    CHECK(phase() != PrintStartPhase::COMPLETE);
}

TEST_CASE_METHOD(StartMacroGateFixture,
                 "a run stopped at position 0 leaves nothing for the next run to complete on",
                 "[print][collector][start_macro]") {
    start(/*injects=*/true, /*position=*/0);
    report_position(0);
    REQUIRE(seen_zero());
    stop();

    // The next run resumes a saved print, so its position is past 0 from the start.
    start(/*injects=*/true, /*position=*/4096);
    CHECK_FALSE(seen_zero());
    report_position(4096);
    CHECK(phase() != PrintStartPhase::COMPLETE);
}

// The Filament Mapping dialog's start-macro warning, from cached scan to text.
//
// The note is only honest when the start line it names came from the file
// being remapped, the route is a file rewrite, and the line carries a tool
// parameter the rewrite leaves. Each half is asked separately here:
// PrintPreparationManager::print_start_for() answers "which line", and
// PrintSelectPanel::start_macro_remap_note() answers "what does it say".

namespace {
ScanResult scan_with_start(bool found, const std::string& line) {
    ScanResult scan;
    scan.print_start.found = found;
    scan.print_start.macro_name = "PRINT_START";
    scan.print_start.raw_line = line;
    return scan;
}

constexpr const char* kLine = "PRINT_START INITIAL_TOOL=0 EXTRUDER_TEMP=150 EXTRUDER1_TEMP=0";
} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "start_macro_remap_note names the macro and the params left alone",
                 "[remap][note]") {
    using S = AmsBackend::RemapStrategy;
    const PrintStartCallInfo start = scan_with_start(true, kLine).print_start;

    const std::string note = PrintSelectPanel::start_macro_remap_note(S::GcodeRewrite, &start);
    CHECK(note.find("PRINT_START") != std::string::npos);
    CHECK(note.find("(EXTRUDER_TEMP, EXTRUDER1_TEMP)") != std::string::npos);
    CHECK(note.find("INITIAL_TOOL") == std::string::npos);

    // No line for this file, a route that never rewrites, or nothing left: no note.
    CHECK(PrintSelectPanel::start_macro_remap_note(S::GcodeRewrite, nullptr).empty());
    CHECK(PrintSelectPanel::start_macro_remap_note(S::Native, &start).empty());
    CHECK(PrintSelectPanel::start_macro_remap_note(S::PrePrintSend, &start).empty());
    const PrintStartCallInfo clean = scan_with_start(true, "PRINT_START BED_TEMP=60").print_start;
    CHECK(PrintSelectPanel::start_macro_remap_note(S::GcodeRewrite, &clean).empty());
}

// Pin each backend's RemapStrategy advertisement.
//
// RemapStrategy tells the preflight filament validator how a backend routes
// tool->material assignments through to the printer:
//   None         — no mapping (base / default); also used for ACE which uses
//                  ACE_CHANGE_TOOL TOOL=n rather than the Tn/SM_PRINT_* families
//                  that GcodeToolRemapper handles (remap unimplemented for ACE)
//   Native       — backend owns the T0..Tn slot mapping internally (HH, AFC,
//                  CFS, AD5X IFS, ToolChanger); helix does NOT rewrite gcode
//   GcodeRewrite — helix must rewrite T-commands in the gcode file because the
//                  backend has no internal tool-routing. Declared by ToolChanger
//                  on a changer with no ASSIGN_TOOL; ACE declares None until the
//                  ACE_CHANGE_TOOL family is handled
//   PrePrintSend: firmware pre-print send, no gcode rewrite (Snapmaker U1)
//
// The per-backend probes come from tests/test_helpers/ams_backend_probes.h.

namespace {
helix::ToolMapping picked(int tool, int slot) {
    helix::ToolMapping m;
    m.tool_index = tool;
    m.mapped_slot = slot;
    return m;
}
} // namespace

TEST_CASE("The start macro note follows the picks", "[ams][strategy]") {
    using helix::printer::start_macro_note_shown;
    // Identity: the rewrite changes no tool number, so nothing is left behind.
    CHECK_FALSE(start_macro_note_shown(true, {picked(0, 0), picked(1, 1)}));
    // One tool moved.
    CHECK(start_macro_note_shown(true, {picked(0, 0), picked(1, 0)}));
    // An unmapped or auto tool is not sent, so it moves nothing.
    CHECK_FALSE(start_macro_note_shown(true, {picked(0, -1), picked(1, 1)}));
    // A move with nothing the rewrite leaves: no note.
    CHECK_FALSE(start_macro_note_shown(false, {picked(0, 1)}));
}
