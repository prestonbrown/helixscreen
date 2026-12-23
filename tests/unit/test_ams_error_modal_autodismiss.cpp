// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_error_modal_autodismiss.cpp
 * @brief The AMS error modal dismisses itself (#1185).
 *
 * Two triggers take it down, both on an edge: the AMS action leaves ERROR, and the
 * print (re)enters PRINTING. Neither runs the user-dismiss callback, which clears
 * backend fault state and arms the 3s re-show cooldown.
 */

#include "ui_ams_loading_error_modal.h"
#include "ui_ams_sidebar.h"
#include "ui_panel_ams.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/scoped_printer_discovery.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "filament_accounting_controller.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <memory>
#include <optional>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Mock backend that counts clear_fault() calls. The user-dismiss callback is
/// the only thing that should ever reach it from this panel.
class FaultCountingBackend : public AmsBackendMock {
  public:
    explicit FaultCountingBackend(int slots) : AmsBackendMock(slots) {}

    AmsError clear_fault(int slot_index) override {
        ++clear_fault_calls;
        return AmsBackendMock::clear_fault(slot_index);
    }

    int clear_fault_calls = 0;
};

/// XMLTestFixture plus the AmsPanel scaffold every case below needs.
class AmsErrorModalFixture : public XMLTestFixture {
  public:
    /// Drain queued observer callbacks, then let LVGL settle. observe<int>
    /// defers handlers onto the UpdateQueue, so both halves are required.
    void pump(int ms = 20) {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(ms);
    }

    /// Install the mock backend and bring AmsState up.
    FaultCountingBackend* install_backend() {
        auto mock = std::make_unique<FaultCountingBackend>(4);
        REQUIRE(mock->start().success());
        auto* raw = mock.get();
        AmsState::instance().set_backend(std::move(mock));
        AmsState::instance().init_subjects(true);
        AmsState::instance().sync_from_backend();
        return raw;
    }

    /// Build a real AmsPanel exactly as production does.
    lv_obj_t* build_panel(AmsPanel& panel) {
        // The production registration itself, not a copy of its list: a copy would
        // register the environment indicator as a bare component (losing the click
        // callback ensure_ams_env_indicator_registered() installs) and omit the
        // device-operations / environment overlay callbacks plus
        // ams_context_menu.xml, ams_selector_menu.xml and
        // ams_environment_overlay.xml.
        ensure_ams_widgets_registered();
        panel.init_subjects();
        auto* obj = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_panel", nullptr));
        REQUIRE(obj != nullptr);
        panel.setup(obj, test_screen());
        panel.on_activate(); // shown, the way a push shows it
        lv_obj_update_layout(test_screen());
        pump(50);
        return obj;
    }

    void teardown_panel(AmsPanel& panel, lv_obj_t* obj) {
        panel.on_deactivate(DeactivateReason::NavigateAway);
        panel.clear_panel_reference();
        lv_obj_delete(obj);
        pump(20);
        AmsState::instance().set_action(AmsAction::IDLE);
        AmsState::instance().set_backend(nullptr);
        pump(10);
    }

    void set_print_state(helix::PrintJobState s) {
        lv_subject_set_int(state().print_state().get_print_state_enum_subject(),
                           static_cast<int>(s));
    }
};

} // namespace

// Panel level — the two dismissal triggers

TEST_CASE_METHOD(AmsErrorModalFixture, "AmsPanel dismisses the error modal when AMS leaves ERROR",
                 "[ui_integration][ams][regression][1185]") {
    auto* backend = install_backend();

    AmsPanel panel(state(), &api());
    lv_obj_t* obj = build_panel(panel);

    AmsState::instance().set_action(AmsAction::ERROR);
    pump();
    REQUIRE(panel.is_error_modal_visible());

    AmsState::instance().set_action(AmsAction::IDLE);
    pump();

    CHECK_FALSE(panel.is_error_modal_visible());
    // Programmatic dismiss: the backend must not be told to clear a fault that
    // already cleared itself.
    CHECK(backend->clear_fault_calls == 0);

    teardown_panel(panel, obj);
}

TEST_CASE_METHOD(AmsErrorModalFixture,
                 "AmsPanel dismisses the error modal when a paused print resumes (#1185)",
                 "[ui_integration][ams][regression][1185]") {
    // An AFC fault pauses the print, the user recovers from the console and the print
    // resumes while ams_action stays ERROR, so only the print-state edge can take the
    // dialog down. PAUSED -> PRINTING is not an edge under printer_has_job().
    auto* backend = install_backend();
    set_print_state(helix::PrintJobState::PAUSED);

    AmsPanel panel(state(), &api());
    lv_obj_t* obj = build_panel(panel);

    AmsState::instance().set_action(AmsAction::ERROR);
    pump();
    REQUIRE(panel.is_error_modal_visible());

    set_print_state(helix::PrintJobState::PRINTING);
    pump();
    CHECK_FALSE(panel.is_error_modal_visible());
    CHECK(backend->clear_fault_calls == 0);

    // A second cycle, faulting again at once: an armed 3s re-show cooldown would
    // swallow this dialog, and the edge must still be tracked after one use.
    set_print_state(helix::PrintJobState::PAUSED);
    pump();
    lv_subject_notify(AmsState::instance().get_ams_action_subject());
    pump();
    REQUIRE(panel.is_error_modal_visible());

    set_print_state(helix::PrintJobState::PRINTING);
    pump();
    CHECK_FALSE(panel.is_error_modal_visible());
    CHECK(backend->clear_fault_calls == 0);

    teardown_panel(panel, obj);
}

// Panel level — the active spool

namespace {

/// A plain mock backend (it does not switch the active spool itself) whose
/// lanes 0 and 1 carry linked spools 42 and 43, lane 0 loaded.
AmsBackendMock* install_linked_backend() {
    auto mock = std::make_unique<AmsBackendMock>(4);
    mock->set_operation_delay(0);
    REQUIRE(mock->start().success());
    for (int slot : {0, 1}) {
        SlotInfo info = mock->get_slot_info(slot);
        info.spoolman_id = 42 + slot;
        helix::test::apply_edit(*mock, slot, info);
    }
    auto* raw = mock.get();
    AmsState::instance().set_backend(std::move(mock));
    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();
    return raw;
}

} // namespace

TEST_CASE_METHOD(AmsErrorModalFixture,
                 "the AMS panel switches the active spool only where HelixScreen owns it",
                 "[ui_integration][ams][active_spool][plugin_filament]") {
    MoonrakerClientMock mock_client;
    MoonrakerAPIMock mock_api(mock_client, state());
    const bool spoollink = GENERATE(false, true);
    CAPTURE(spoollink);
    std::optional<helix::test::ScopedPrinterDiscovery> printer;
    if (spoollink) {
        printer.emplace(helix::test::spoollink_printer_objects());
    }
    mock_client.spoolman_mock().set_active_spool_id(5);
    auto* backend = install_linked_backend();
    REQUIRE(lv_subject_get_int(AmsState::instance().get_current_slot_subject()) == 0);

    // The one rule every switch asks.
    CHECK(spool_to_activate(backend, 0) == (spoollink ? 0 : 42));
    CHECK(spool_to_activate(backend, -1) == 0);
    CHECK(spool_to_activate(nullptr, 0) == 0);

    AmsPanel panel(state(), &mock_api);
    lv_obj_t* obj = build_panel(panel);
    // Opening the panel syncs the loaded lane's spool.
    CHECK(mock_client.spoolman_mock().get_mock_active_spool_id() == (spoollink ? 5 : 42));

    // A lane change while the panel is open switches to that lane's spool.
    lv_subject_set_int(AmsState::instance().get_current_slot_subject(), 1);
    pump();
    CHECK(mock_client.spoolman_mock().get_mock_active_spool_id() == (spoollink ? 5 : 43));

    teardown_panel(panel, obj);
}
