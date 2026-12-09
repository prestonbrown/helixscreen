// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_printer_state_data_isolation.cpp
 * @brief PrinterState's plain (non-subject) data must not cross a test boundary.
 *
 * get_printer_state() is a Meyers singleton: it lives for the whole test binary.
 * Its thirteen domain components pair init_subjects() with deinit_subjects(), and
 * those manage the SUBJECTS only — the plain members alongside them (the
 * excluded/defined object sets, the hardware validation result, the selected
 * printer type) have no lifetime hook at all. Nothing ever cleared them, so a
 * test that wrote one poisoned every later test in the same binary, silently:
 * the next test read a plausible value it never set.
 *
 * HelixTestFixture::reset_all() now calls PrinterStateTestAccess::clear_data() in
 * both its constructor and its destructor, so every fixture in the suite gets a
 * clean singleton without its author having to know these members exist.
 *
 * These tests fail if that call is removed.
 */

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "hardware_validator.h"
#include "idle_timeout_busy.h"
#include "print_stop_reason.h"
#include "printer_calibration_state.h"
#include "printer_discovery.h"
#include "printer_event_journal.h"
#include "printer_excluded_objects_state.h"
#include "printer_hardware_validation_state.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "printer_versions_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

namespace {

/// Write plain members across three domains, the way an ordinary test does.
void dirty_printer_state() {
    PrinterState& ps = get_printer_state();

    // PrinterExcludedObjectsState — the reported case. All four members are
    // plain containers behind a version subject.
    ps.excluded_objects_state().set_defined_objects({"Part_A", "Part_B"});
    ps.excluded_objects_state().set_excluded_objects({"Part_A"});
    ps.excluded_objects_state().set_current_object("Part_B");

    // PrinterHardwareValidationState — a struct member, not a subject.
    HardwareValidationResult result;
    result.critical_missing.push_back(
        HardwareIssue::critical("heater_bed", HardwareType::HEATER, "missing"));
    ps.hardware_validation_state().set_hardware_validation_result(result);

    // PrinterState's own printer_type_.
    ps.set_printer_type_sync("Voron 2.4");

    // PrinterPrintState's last console error, stamped now so it reads as the
    // cause of whatever print stops next.
    ps.print_state().set_last_gcode_error("Slot loading failure", wall_now_s());
}

/// Assert none of it survived.
void require_clean_printer_state() {
    PrinterState& ps = get_printer_state();

    CHECK(ps.excluded_objects_state().get_defined_objects().empty());
    CHECK(ps.excluded_objects_state().get_excluded_objects().empty());
    CHECK(ps.excluded_objects_state().get_current_object().empty());
    CHECK_FALSE(ps.excluded_objects_state().has_objects());
    CHECK_FALSE(ps.hardware_validation_state().get_hardware_validation_result().has_issues());
    CHECK(ps.profile_state().printer_type().empty());
    CHECK(recent_gcode_error(ps.print_state(), wall_now_s()).empty());
}

} // namespace

// A TEST_CASE boundary is exactly a fixture destructor followed by the next
// fixture's constructor, so two scoped fixtures reproduce it without depending on
// Catch2 running the cases in declaration order (--order rand would break that).
TEST_CASE("PrinterState plain data does not survive a fixture boundary",
          "[core][isolation][printer_state]") {
    {
        LVGLTestFixture writer;
        get_printer_state().init_subjects(false);
        dirty_printer_state();

        // The setup must actually have taken, or the assertions below are vacuous
        // against a PrinterState that simply rejected every write.
        REQUIRE(get_printer_state().excluded_objects_state().has_objects());
        REQUIRE(get_printer_state().excluded_objects_state().get_excluded_objects().count(
                    "Part_A") == 1);
        REQUIRE(get_printer_state()
                    .hardware_validation_state()
                    .get_hardware_validation_result()
                    .has_issues());
        REQUIRE(get_printer_state().profile_state().printer_type() == "Voron 2.4");
        REQUIRE(recent_gcode_error(get_printer_state().print_state(), wall_now_s()) ==
                "Slot loading failure");
    }

    {
        LVGLTestFixture reader;
        get_printer_state().init_subjects(false);
        require_clean_printer_state();
    }
}

// clear_data() must be safe when the subject tree was never built — it runs from
// HelixTestFixture's ctor/dtor, which non-LVGL tests inherit too.
TEST_CASE("clear_data is safe with subjects torn down", "[core][isolation][printer_state]") {
    LVGLTestFixture fx;
    get_printer_state().init_subjects(false);
    dirty_printer_state();
    get_printer_state().deinit_subjects();

    REQUIRE_NOTHROW(PrinterStateTestAccess::clear_data(get_printer_state()));
    require_clean_printer_state();
}

// A printer switch deinits PrinterState and rebuilds the UI on the same object,
// so what each domain kept about the last printer must be gone before the next
// one's first frame lands. A busy latch that survives reads as a blocking
// operation for the rest of the session; a paused flag, version, plugin facts
// and a kinematics that survive are the last printer's, shown as this one's.
TEST_CASE("a printer switch forgets what each domain kept about the last printer",
          "[core][printer_state][printer_switch]") {
    LVGLTestFixture fx;
    PrinterState& ps = get_printer_state();
    ps.init_subjects(false);

    // Seeded the way the last printer's frames leave them.
    ps.update_from_status(json{{"pause_resume", {{"is_paused", true}}}});
    ps.calibration_state().idle_timeout_busy().set_printing(
        true, helix::BusyClock::now() - 2 * helix::IdleTimeoutBusy::kSettle);
    ps.versions_state().set_klipper_version_internal("v0.12.0");
    ps.plugin_status_state().set_version("1.2.0");
    ps.plugin_status_state().set_disabled(true);
    helix::PrinterDiscovery hardware;
    hardware.set_kinematics("corexy");
    ps.set_hardware(std::move(hardware));
    helix::ui::UpdateQueue::instance().drain_until_empty();

    // Each seed took, or the checks below say nothing.
    REQUIRE(ps.is_blocking_operation_active());
    REQUIRE(ps.is_paused());
    REQUIRE(ps.versions_state().get_klipper_version_raw() == "v0.12.0");
    REQUIRE(ps.plugin_status_state().version() == "1.2.0");
    REQUIRE(ps.get_discovery().kinematics() == "corexy");

    ps.deinit_subjects();
    ps.init_subjects(false);

    CHECK_FALSE(ps.is_blocking_operation_active());
    CHECK_FALSE(ps.is_paused());
    CHECK(ps.versions_state().get_klipper_version_raw().empty());
    CHECK(ps.plugin_status_state().version().empty());
    CHECK_FALSE(ps.plugin_status_state().disabled());
    CHECK(ps.get_discovery().kinematics().empty());
}
