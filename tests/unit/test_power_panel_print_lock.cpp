// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_power_panel_print_lock.cpp
 * @brief locked_while_printing must cover the pre-print window too.
 *
 * Run with: ./build/bin/helix-tests "[power][print_state]"
 *
 * A device flagged locked_while_printing is usually the printer's own PSU or a
 * chamber heater. PowerPanel decided the lock from print_stats.state, which
 * reads standby for the whole of a host-side pre-print block - so the toggle
 * was live while the toolhead was homing and probing, and cutting the PSU there
 * is exactly what the flag exists to prevent.
 *
 * The row's lock is a snapshot taken at build time (there is no observer on it),
 * so the assertion is on a freshly built row - which is also how a user reaches
 * it: they open the panel during the window.
 */

#include "ui_panel_power.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/power_panel_test_access.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "moonraker_types.h"
#include "print_lifecycle_state.h"
#include "print_start_phase.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::PrintJobState;
using helix::PrintStartPhase;

namespace {

class PowerPanelLockFixture : public LVGLUITestFixture {
  public:
    PowerPanelLockFixture() {
        // LVGLUITestFixture registers every production XML component, which
        // power_panel needs: it extends overlay_panel and pulls in setting_group,
        // the section headers and power_device_row.
        auto& ps = state();
        if (ps.print_state().has_preparing_job()) {
            ps.print_state().retire_preparing(helix::PreparingExit::Superseded);
        }
        helix::test::set_wire_state(ps, PrintJobState::STANDBY);
        ps.print_state().set_print_start_state(PrintStartPhase::IDLE, "", 0);
        settle();
    }

    ~PowerPanelLockFixture() override {
        auto& ps = state();
        if (ps.print_state().has_preparing_job()) {
            ps.print_state().retire_preparing(helix::PreparingExit::Superseded);
        }
        ps.print_state().set_print_start_state(PrintStartPhase::IDLE, "", 0);
        helix::test::set_wire_state(ps, PrintJobState::STANDBY);
        settle();
    }

    static void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Build the panel with a null API so setup()'s device fetch is a no-op and
    /// the rows come from the test's own list.
    lv_obj_t* build(PowerPanel& panel) {
        // Subjects before lv_xml_create (L004): power_panel binds power_status.
        panel.init_subjects();
        auto* obj = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "power_panel", nullptr));
        REQUIRE(obj != nullptr);
        panel.setup(obj, test_screen());
        lv_obj_update_layout(test_screen());
        return obj;
    }

    /// Tear the widget tree down before the panel, so nothing observes a
    /// subject the panel's destructor is about to deinit.
    ///
    /// Drain first, belt-and-braces: PowerPanel drops its cached widget pointers
    /// on tree delete, so a deferred chip rebuild drained after the delete is
    /// safe too.
    void teardown(PowerPanel& panel, lv_obj_t* obj) {
        settle();
        process_lvgl(20);
        lv_obj_delete(obj);
        settle();
        process_lvgl(20);
        panel.deinit_subjects();
    }

    /// Is the freshly built row's toggle refusing input? Its lock and note show exactly then.
    static bool toggle_disabled(lv_obj_t* panel_obj) {
        lv_obj_t* toggle = lv_obj_find_by_name(panel_obj, "device_toggle");
        REQUIRE(toggle != nullptr);
        const bool disabled = lv_obj_has_state(toggle, LV_STATE_DISABLED);
        CHECK(lv_obj_is_hidden(lv_obj_find_by_name(panel_obj, "lock_icon")) == !disabled);
        CHECK(lv_obj_is_hidden(lv_obj_find_by_name(panel_obj, "device_status")) == !disabled);
        return disabled;
    }

    static std::vector<PowerDevice> one_locked_device() {
        PowerDevice d;
        d.device = "printer";
        d.type = "gpio";
        d.status = "on";
        d.locked_while_printing = true;
        return {d};
    }
};

} // namespace

TEST_CASE_METHOD(PowerPanelLockFixture, "Power device toggle is live when nothing is printing",
                 "[power][print_state]") {
    // Non-vacuity baseline: a test that only ever saw DISABLED would pass with
    // the lock hard-coded true.
    PowerPanel panel(state(), nullptr);
    lv_obj_t* obj = build(panel);

    helix::ui::PowerPanelTestAccess::populate_device_list(panel, one_locked_device());
    lv_obj_update_layout(test_screen());

    CHECK_FALSE(toggle_disabled(obj));
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(obj, "empty_state")));

    // No devices swaps the list for the empty state.
    helix::ui::PowerPanelTestAccess::populate_device_list(panel, {});
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(obj, "device_list")));
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(obj, "empty_state")));

    teardown(panel, obj);
}

TEST_CASE_METHOD(PowerPanelLockFixture, "Power device toggle locks while a print runs",
                 "[power][print_state]") {
    auto& ps = state();

    SECTION("printing") {
        helix::test::set_wire_state(ps, PrintJobState::PRINTING);
    }
    SECTION("paused") {
        helix::test::set_wire_state(ps, PrintJobState::PAUSED);
    }
    settle();

    PowerPanel panel(state(), nullptr);
    lv_obj_t* obj = build(panel);

    helix::ui::PowerPanelTestAccess::populate_device_list(panel, one_locked_device());
    lv_obj_update_layout(test_screen());

    CHECK(toggle_disabled(obj));

    // The flag is what gates the lock, not the print state on its own.
    auto devices = one_locked_device();
    devices[0].locked_while_printing = false;
    helix::ui::PowerPanelTestAccess::populate_device_list(panel, devices);
    CHECK_FALSE(toggle_disabled(obj));

    teardown(panel, obj);
}

TEST_CASE_METHOD(PowerPanelLockFixture,
                 "Power device toggle locks during a host-side pre-print block",
                 "[power][print_state]") {
    // THE BUG. print_stats still says standby while the app runs the user's own
    // pre-start block, so the PSU toggle stayed live through homing and probing.
    auto& ps = state();
    ps.print_state().begin_preparing(helix::PrintJobRef{"chosen.gcode", "", ""});
    ps.print_state().set_print_start_state(PrintStartPhase::HOMING, "", 0);
    settle();
    REQUIRE(ps.print_state().get_print_job_state() == PrintJobState::STANDBY);
    REQUIRE(ps.print_state().get_print_lifecycle() == PrintState::Preparing);

    PowerPanel panel(state(), nullptr);
    lv_obj_t* obj = build(panel);

    helix::ui::PowerPanelTestAccess::populate_device_list(panel, one_locked_device());
    lv_obj_update_layout(test_screen());

    CHECK(toggle_disabled(obj));

    teardown(panel, obj);
}

// The chip row above the list picks which devices the main power button drives.
// A chip's tap reaches the app-wide panel through the XML callback, by index.
TEST_CASE_METHOD(PowerPanelLockFixture, "Power device chip tap toggles that device's selection",
                 "[power][print_state]") {
    PowerPanel& panel = get_global_power_panel();
    lv_obj_t* obj = build(panel);

    PowerDevice psu;
    psu.device = "printer";
    psu.type = "gpio";
    psu.status = "on";
    PowerDevice lamp = psu;
    lamp.device = "lamp";
    panel.set_selected_devices({"printer", "lamp"});
    helix::ui::PowerPanelTestAccess::populate_device_list(panel, {psu, lamp});
    settle();

    lv_obj_t* chips = helix::ui::PowerPanelTestAccess::chip_container(panel);
    REQUIRE(chips != nullptr);
    REQUIRE(lv_obj_get_child_count(chips) == 2);
    lv_obj_t* lamp_chip = lv_obj_get_child(chips, 1);
    REQUIRE(lv_obj_has_state(lamp_chip, LV_STATE_CHECKED));

    lv_obj_send_event(lamp_chip, LV_EVENT_CLICKED, nullptr);
    settle();

    const auto& selected = panel.get_selected_devices();
    CHECK(std::find(selected.begin(), selected.end(), "lamp") == selected.end());
    CHECK(std::find(selected.begin(), selected.end(), "printer") != selected.end());
    REQUIRE(lv_obj_get_child_count(chips) == 2);
    CHECK_FALSE(lv_obj_has_state(lv_obj_get_child(chips, 1), LV_STATE_CHECKED));
    CHECK(lv_obj_has_state(lv_obj_get_child(chips, 0), LV_STATE_CHECKED));

    panel.set_selected_devices({});
    teardown(panel, obj);
    StaticPanelRegistry::instance().destroy_all();
}
