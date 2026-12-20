// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ui_ams_context_menu_dispatch.cpp
 * @brief Tests for the shared AMS context-menu action dispatch
 *
 * AmsPanel and AmsOverviewPanel each wire their own AmsContextMenu action
 * callback. Overview's switch ends in `case CANCELLED: default: break;`, so an
 * action only a panel's own switch handles (EJECT, SELECT_GATE, CHECK_GATE,
 * CLEAR_SPOOL) would be discarded there with no toast and no log line.
 * Multi-unit setups render the Overview (prestonbrown/helixscreen#1258).
 *
 * ams_dispatch_backend_action() owns the backend-only actions for both panels.
 * These tests pin the contract: the backend-only actions are claimed, and the
 * panel-specific ones are declined so each panel's own switch still sees them.
 */

#include "ui_ams_context_menu.h"
#include "ui_ams_detail.h"
#include "ui_ams_slot.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_lane_faults.h"
#include "ams_state.h"
#include "app_globals.h"
#include "filament_op_slot_resolver.h"
#include "printer_print_state.h"

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using MenuAction = helix::ui::AmsContextMenu::MenuAction;

namespace {

/// Install a 4-slot mock backend so dispatch reaches real backend calls
/// rather than short-circuiting on the "no MFS available" guard.
void install_mock_backend() {
    helix::AmsState::instance().init_subjects(true);
    auto mock = helix::AmsBackend::create_mock(4);
    helix::AmsState::instance().set_backend(std::move(mock));
    helix::AmsState::instance().sync_from_backend();
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "ams dispatch: claims every backend-only action",
                 "[ui][ams][context_menu][dispatch][1258]") {
    install_mock_backend();

    // These five must be handled centrally. If any one of them stops being
    // claimed here, the Overview panel silently swallows it (#1258).
    const MenuAction shared[] = {MenuAction::EJECT, MenuAction::RECOVER_POSITION,
                                 MenuAction::CHECK_GATE, MenuAction::PRELOAD,
                                 MenuAction::CLEAR_SPOOL};

    for (MenuAction action : shared) {
        INFO("action index = " << static_cast<int>(action));
        CHECK(helix::ui::ams_dispatch_backend_action(action, 0, nullptr));
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams dispatch: declines panel-specific actions",
                 "[ui][ams][context_menu][dispatch][1258]") {
    install_mock_backend();

    // These open panel-owned modals or route through the panel's sidebar, so
    // they must fall through to the caller's own switch. Claiming one here
    // would make it a no-op in BOTH panels.
    const MenuAction panel_owned[] = {MenuAction::LOAD, MenuAction::UNLOAD, MenuAction::EDIT,
                                      MenuAction::SPOOLMAN, MenuAction::SCAN_QR};

    for (MenuAction action : panel_owned) {
        INFO("action index = " << static_cast<int>(action));
        CHECK_FALSE(helix::ui::ams_dispatch_backend_action(action, 0, nullptr));
    }

    // CANCELLED is a dismissal, not an operation, so it is never claimed.
    CHECK_FALSE(helix::ui::ams_dispatch_backend_action(MenuAction::CANCELLED, 0, nullptr));
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams dispatch: EJECT reaches the backend",
                 "[ui][ams][context_menu][dispatch][1258]") {
    install_mock_backend();

    auto* backend = static_cast<helix::AmsBackendMock*>(helix::AmsState::instance().get_backend());
    REQUIRE(backend != nullptr);

    helix::SlotInfo info;
    info.slot_index = 1;
    info.material = "PLA";
    info.status = helix::SlotStatus::AVAILABLE;
    helix::test::apply_edit(*backend, 1, info);
    helix::AmsState::instance().sync_from_backend();

    // The tap must actually arrive at the backend, not be consumed by a switch
    // that has no case for it (#1258).
    REQUIRE(helix::ui::ams_dispatch_backend_action(MenuAction::EJECT, 1, nullptr));
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams dispatch: claims actions even with no backend",
                 "[ui][ams][context_menu][dispatch][1258]") {
    helix::AmsState::instance().init_subjects(true);
    helix::AmsState::instance().set_backend(nullptr);

    // With no MFS the user still gets a warning toast: the action is handled,
    // so the caller must not fall through and double-report it.
    CHECK(helix::ui::ams_dispatch_backend_action(MenuAction::EJECT, 0, nullptr));
    CHECK(helix::ui::ams_dispatch_backend_action(MenuAction::CLEAR_SPOOL, 0, nullptr));

    // Panel-specific actions are still declined regardless of backend state.
    CHECK_FALSE(helix::ui::ams_dispatch_backend_action(MenuAction::EDIT, 0, nullptr));
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams dispatch: clears the external spool with no backend",
                 "[ui][ams][context_menu][dispatch][clear_spool]") {
    helix::AmsState::instance().init_subjects(true);
    helix::AmsState::instance().set_backend(nullptr);
    helix::SlotInfo ext;
    ext.slot_index = -2;
    ext.global_index = -2;
    ext.spoolman_id = 139;
    ext.material = "ASA";
    helix::AmsStateTestAccess::seed_external_spool(ext);
    REQUIRE(helix::AmsState::instance().get_external_spool_info().has_value());

    CHECK(helix::ui::ams_dispatch_backend_action(MenuAction::CLEAR_SPOOL, -2, nullptr));

    const auto after = helix::AmsState::instance().get_external_spool_info();
    CHECK((!after || (after->spoolman_id == 0 && after->material.empty())));
}

// The menu publishes "ams_slot_is_loaded" / "ams_slot_can_load" into the
// process-wide XML subject registry, which resolves by name and holds a raw
// pointer. The subjects are therefore not instance members: three separate
// owners construct an AmsContextMenu (AmsPanel, AmsOverviewPanel,
// ExternalSpoolMenu), so a member subject freed with its menu would leave the
// names pointing at storage nobody owns for the others. A later lv_xml_create()
// binding ams_context_menu.xml would then call lv_subject_add_observer_obj()
// through the stale pointer and write an observer into a reused heap block.
//
// The assertion is deliberately on the ADDRESS, not on the subject's contents.
// lv_subject_deinit() resets neither `type` nor `subs_ll.n_size` (it only frees
// the observer nodes), so a deinited subject is indistinguishable from a live
// one by inspection: the defect is "freed", not "deinited". Reading through the
// stale pointer to prove that would be UB and would only show up under a
// sanitizer. Comparing pointer values is total and deterministic.
TEST_CASE_METHOD(LVGLUITestFixture, "ams context menu: subjects outlive every menu instance",
                 "[ui][ams][context_menu][subjects]") {
    auto menu = std::make_unique<helix::ui::AmsContextMenu>();
    const auto* object_lo = reinterpret_cast<const std::byte*>(menu.get());
    const auto* object_hi = object_lo + sizeof(helix::ui::AmsContextMenu);

    REQUIRE(lv_xml_get_subject(nullptr, "ams_slot_is_loaded") != nullptr);
    lv_subject_t* can_load_before = lv_xml_get_subject(nullptr, "ams_slot_can_load");
    REQUIRE(can_load_before != nullptr);

    menu.reset(); // storage freed, the registry still resolves both names

    for (const char* name : {"ams_slot_is_loaded", "ams_slot_can_load"}) {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        INFO("subject: " << name);
        REQUIRE(subject != nullptr);
        const auto* addr = reinterpret_cast<const std::byte*>(subject);
        CHECK_FALSE((addr >= object_lo && addr < object_hi));
    }

    // A second menu must resolve to the SAME storage, not re-point the shared
    // names at its own members — three owners construct these menus, and the
    // survivors keep using whatever the last registration left behind.
    auto second = std::make_unique<helix::ui::AmsContextMenu>();
    CHECK(lv_xml_get_subject(nullptr, "ams_slot_can_load") == can_load_before);
    second.reset();
    CHECK(lv_xml_get_subject(nullptr, "ams_slot_can_load") == can_load_before);
}

// Clear Spool vs an active print

namespace {

/// Pin the print lifecycle for one case and restore a machine-free state on
/// the way out, even when an assertion throws. The lifecycle subject outlives
/// every test in this binary (the fixture resets plain data, not subject
/// values), and CLEAR_SPOOL's behavior depends on it: a case that died with
/// Printing latched would change what any later test's clear is allowed to do.
struct LifecycleGuard {
    explicit LifecycleGuard(PrintState state) {
        if (state == PrintState::Preparing) {
            // Preparing is phase-derived, not a print_stats state, so the wire
            // driver cannot name it, so the enum value is the sanctioned route
            // (print_state_test_drivers.h).
            lv_subject_set_int(get_printer_state().print_state().get_print_lifecycle_subject(),
                               static_cast<int>(PrintState::Preparing));
        } else {
            helix::test::set_wire_state(get_printer_state(), wire_job_state(state));
        }
    }
    ~LifecycleGuard() {
        helix::test::set_wire_state(get_printer_state(), helix::PrintJobState::STANDBY);
    }

  private:
    static helix::PrintJobState wire_job_state(PrintState state) {
        switch (state) {
        case PrintState::Printing:
            return helix::PrintJobState::PRINTING;
        case PrintState::Paused:
            return helix::PrintJobState::PAUSED;
        case PrintState::Idle:
        case PrintState::Complete:
        case PrintState::Cancelled:
        case PrintState::Error:
        case PrintState::Preparing:
            break;
        }
        return helix::PrintJobState::STANDBY;
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams dispatch: Clear Spool refuses on the lane feeding an active print",
                 "[ui][ams][context_menu][dispatch][1661]") {
    install_mock_backend();
    auto* backend = static_cast<helix::AmsBackendMock*>(helix::AmsState::instance().get_backend());
    REQUIRE(backend != nullptr);

    // The warning hook is the seam the commit-slot tests use for this same
    // dispatch function; severity is pinned by which hook the toast lands in
    // (an info-severity toast would reach the info hook and this stays empty).
    std::vector<std::string> warnings;
    helix::ui::set_test_notification_warning_hook(
        [&](const std::string& msg) { warnings.push_back(msg); });

    // create_mock() seeds slot 0 as the loaded, current lane, the one a job
    // draws from. Everything the clear would erase is still there afterwards.
    REQUIRE(backend->slot_is_actively_loaded(0));

    size_t warnings_index = 0;
    for (const PrintState busy :
         {PrintState::Preparing, PrintState::Printing, PrintState::Paused}) {
        INFO("lifecycle = " << static_cast<int>(busy));
        LifecycleGuard hold(busy);

        const helix::SlotInfo before = backend->get_slot_info(0);
        REQUIRE_FALSE(before.material.empty()); // something to refuse erasing

        // Handled (true) with a refusal toast, not silently swallowed.
        REQUIRE(helix::ui::ams_dispatch_backend_action(MenuAction::CLEAR_SPOOL, 0, nullptr));
        // Exactly one refusal per lifecycle state, so a state that stops
        // refusing fails here rather than being averaged into the final count.
        CHECK(warnings.size() == warnings_index + 1);
        ++warnings_index;

        const helix::SlotInfo after = backend->get_slot_info(0);
        CHECK(after.material == before.material);
        CHECK(after.color_rgb == before.color_rgb);
        CHECK(after.color_name == before.color_name);
        CHECK(after.spoolman_id == before.spoolman_id);
        CHECK(after.remaining_weight_g == before.remaining_weight_g);
    }

    helix::ui::set_test_notification_warning_hook(nullptr);

    REQUIRE(warnings.size() == 3);
    for (const std::string& message : warnings) {
        // The mock speaks Happy Hare, whose positions are gates counted from 0.
        CHECK(message.find("Gate 0") != std::string::npos);
        CHECK(message.find("feeding the current print") != std::string::npos);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams dispatch: Clear Spool still clears other lanes mid-print and any lane idle",
                 "[ui][ams][context_menu][dispatch][1661]") {
    install_mock_backend();
    auto* backend = static_cast<helix::AmsBackendMock*>(helix::AmsState::instance().get_backend());
    REQUIRE(backend != nullptr);

    SECTION("a lane the job is not drawing from clears mid-print") {
        LifecycleGuard hold(PrintState::Printing);
        REQUIRE_FALSE(backend->slot_is_actively_loaded(1));
        REQUIRE(helix::ui::ams_dispatch_backend_action(MenuAction::CLEAR_SPOOL, 1, nullptr));

        const helix::SlotInfo after = backend->get_slot_info(1);
        CHECK(after.material.empty());
        CHECK(after.spoolman_id == 0);
    }

    SECTION("the loaded lane clears once the machine is free") {
        LifecycleGuard hold(PrintState::Idle);
        REQUIRE(backend->slot_is_actively_loaded(0));
        REQUIRE(helix::ui::ams_dispatch_backend_action(MenuAction::CLEAR_SPOOL, 0, nullptr));

        const helix::SlotInfo after = backend->get_slot_info(0);
        CHECK(after.material.empty());
        CHECK(after.spoolman_id == 0);
    }
}

namespace {

/// A backend whose firmware refuses part of the clear, the way Happy Hare's
/// Spoolman pull mode and its mid-print backstop do.
class PartialClearMock : public helix::AmsBackendMock {
  public:
    using helix::AmsBackendMock::AmsBackendMock;
    helix::AmsError apply_user_edit(int slot_index, const helix::SlotInfo& info) override {
        (void)helix::AmsBackendMock::apply_user_edit(slot_index, info);
        helix::AmsError partial(helix::AmsResult::COMMAND_FAILED, "firmware refused",
                                "Couldn't clear", "HelixScreen cleared its own copy.");
        partial.partially_applied = true;
        return partial;
    }
    void clear_slot_override(int slot_index) override {
        cleared_slots.push_back(slot_index);
        helix::AmsBackendMock::clear_slot_override(slot_index);
    }
    std::vector<int> cleared_slots;
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams dispatch: a partially applied Clear Spool still drops the local record",
                 "[ui][ams][context_menu][dispatch][1661]") {
    helix::AmsState::instance().init_subjects(true);
    auto owned = std::make_unique<PartialClearMock>(4);
    PartialClearMock* backend = owned.get();
    helix::AmsState::instance().set_backend(std::move(owned));
    helix::AmsState::instance().sync_from_backend();

    REQUIRE(helix::ui::ams_dispatch_backend_action(MenuAction::CLEAR_SPOOL, 1, nullptr));

    // The error says HelixScreen cleared its own copy; that has to be true.
    REQUIRE(backend->cleared_slots.size() == 1);
    CHECK(backend->cleared_slots.front() == 1);
}

// An insert the hardware read nothing about (prestonbrown/helixscreen#1710)

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams insert: an unverified insert offers Clear, which runs Clear Spool",
                 "[ui][ams][dispatch][insert_rule]") {
    install_mock_backend();
    auto* backend = static_cast<helix::AmsBackendMock*>(helix::AmsState::instance().get_backend());
    REQUIRE(backend != nullptr);

    std::vector<std::pair<ToastSeverity, std::string>> toasts;
    helix::ui::set_test_toast_hook([&](ToastSeverity severity, const std::string& msg, uint32_t) {
        toasts.emplace_back(severity, msg);
    });
    helix::ui::reset_insert_offers_for_test();

    SECTION("a flapping gate asks once, not on every edge") {
        LifecycleGuard hold(PrintState::Idle);
        for (int edge = 0; edge < 5; ++edge) {
            helix::ui::offer_clear_after_unverified_insert(0);
        }
        CHECK(toasts.size() == 1);

        // Another lane is its own question.
        helix::ui::offer_clear_after_unverified_insert(2);
        CHECK(toasts.size() == 2);

        // New details on the lane are a new question.
        helix::SlotInfo edited = backend->get_slot_info(0);
        edited.material = "ASA";
        REQUIRE(helix::test::apply_edit(*backend, 0, edited).success());
        helix::ui::offer_clear_after_unverified_insert(0);
        CHECK(toasts.size() == 3);
    }

    SECTION("offered on a free machine, and the button clears the lane") {
        LifecycleGuard hold(PrintState::Idle);
        REQUIRE_FALSE(backend->get_slot_info(0).material.empty());

        helix::ui::offer_clear_after_unverified_insert(0);
        REQUIRE(toasts.size() == 1);
        CHECK(toasts[0].first == ToastSeverity::INFO);
        CHECK(toasts[0].second.find("Gate 0") != std::string::npos);
        // Asking changes nothing on its own.
        CHECK_FALSE(backend->get_slot_info(0).material.empty());

        REQUIRE(helix::ui::fire_last_toast_action());
        CHECK(backend->get_slot_info(0).material.empty());
        CHECK(backend->get_slot_info(0).spoolman_id == 0);
    }

    SECTION("Clear does nothing once the lane changed since the notice") {
        LifecycleGuard hold(PrintState::Idle);
        helix::ui::offer_clear_after_unverified_insert(0);
        REQUIRE(toasts.size() == 1);

        helix::SlotInfo edited = backend->get_slot_info(0);
        edited.material = "ASA";
        REQUIRE(helix::test::apply_edit(*backend, 0, edited).success());
        REQUIRE(backend->get_slot_info(0).material == "ASA");

        REQUIRE(helix::ui::fire_last_toast_action());
        CHECK(backend->get_slot_info(0).material == "ASA");
    }

    SECTION("Clear does nothing once the lane was linked to a registry spool since the notice") {
        LifecycleGuard hold(PrintState::Idle);
        helix::ui::offer_clear_after_unverified_insert(0);
        REQUIRE(toasts.size() == 1);

        helix::SlotInfo relinked = backend->get_slot_info(0);
        helix::set_spool_link(relinked, helix::LinkedSpool::local(7));
        REQUIRE(helix::test::apply_edit(*backend, 0, relinked).success());
        REQUIRE(backend->get_slot_info(0).local_spool_id == 7);
        const std::string material = backend->get_slot_info(0).material;
        REQUIRE_FALSE(material.empty());

        REQUIRE(helix::ui::fire_last_toast_action());
        CHECK(backend->get_slot_info(0).material == material);
        CHECK(backend->get_slot_info(0).local_spool_id == 7);
    }

    SECTION("offered on a lane that holds only a registry link") {
        LifecycleGuard hold(PrintState::Idle);
        REQUIRE(helix::ui::ams_dispatch_backend_action(MenuAction::CLEAR_SPOOL, 1, nullptr));
        helix::SlotInfo linked = backend->get_slot_info(1);
        helix::set_spool_link(linked, helix::LinkedSpool::local(7));
        REQUIRE(helix::test::apply_edit(*backend, 1, linked).success());
        REQUIRE_FALSE(backend->get_slot_info(1).has_filament_info());
        toasts.clear();

        helix::ui::offer_clear_after_unverified_insert(1);
        CHECK(toasts.size() == 1);
    }

    SECTION("not offered on a lane with nothing to clear") {
        LifecycleGuard hold(PrintState::Idle);
        REQUIRE(helix::ui::ams_dispatch_backend_action(MenuAction::CLEAR_SPOOL, 1, nullptr));
        toasts.clear();
        helix::ui::offer_clear_after_unverified_insert(1);
        CHECK(toasts.empty());
    }

    SECTION("not offered on the lane feeding the print") {
        LifecycleGuard hold(PrintState::Printing);
        REQUIRE(backend->slot_is_actively_loaded(0));
        helix::ui::offer_clear_after_unverified_insert(0);
        CHECK(toasts.empty());
        CHECK_FALSE(helix::ui::fire_last_toast_action());
    }

    SECTION("offered on another lane mid-print") {
        LifecycleGuard hold(PrintState::Printing);
        REQUIRE_FALSE(backend->slot_is_actively_loaded(1));
        helix::ui::offer_clear_after_unverified_insert(1);
        CHECK(toasts.size() == 1);
    }

    helix::ui::set_test_toast_hook(nullptr);
}

// Clear error: a fault that outlived its dialog (prestonbrown/helixscreen#2049)

namespace {

/// A backend latching a fault on one lane, the way AFC keeps error_state after
/// the recovery that closed its dialog.
class LatchedFaultMock : public helix::AmsBackendMock, public helix::ILaneFaults {
  public:
    using helix::AmsBackendMock::AmsBackendMock;
    void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::ILaneFaults>()) {
            return static_cast<helix::ILaneFaults*>(this);
        }
        return helix::AmsBackendMock::capability(tag);
    }
    bool has_clearable_fault(int slot_index) const override {
        return slot_index == faulted_slot;
    }
    std::optional<helix::ErrorEvent> current_error_with_cause(const std::string&) const override {
        return std::nullopt;
    }
    bool fault_concerns_carriage() const override {
        return false;
    }
    helix::AmsError clear_fault(int slot_index) override {
        cleared_slots.push_back(slot_index);
        return helix::AmsErrorHelper::success();
    }
    int faulted_slot = 2;
    std::vector<int> cleared_slots;
};

LatchedFaultMock* install_latched_fault_mock() {
    helix::AmsState::instance().init_subjects(true);
    auto owned = std::make_unique<LatchedFaultMock>(4);
    LatchedFaultMock* backend = owned.get();
    helix::AmsState::instance().set_backend(std::move(owned));
    helix::AmsState::instance().sync_from_backend();
    return backend;
}

} // namespace

// Mark Available: a gate the firmware marked empty after a failed pickup

namespace {

/// A selector backend with one gate the firmware has marked empty.
class EmptyGateMock : public helix::AmsBackendMock {
  public:
    using helix::AmsBackendMock::AmsBackendMock;
    bool gate_marked_empty(int slot_index) const override {
        return slot_index == empty_slot;
    }
    helix::AmsError mark_gate_available(int slot_index) override {
        marked_slots.push_back(slot_index);
        return helix::AmsErrorHelper::success();
    }
    int empty_slot = 1;
    std::vector<int> marked_slots;
};

EmptyGateMock* install_empty_gate_mock() {
    helix::AmsState::instance().init_subjects(true);
    auto owned = std::make_unique<EmptyGateMock>(4);
    EmptyGateMock* backend = owned.get();
    helix::AmsState::instance().set_backend(std::move(owned));
    helix::AmsState::instance().sync_from_backend();
    return backend;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "ams dispatch: Mark Available reaches the gate selector",
                 "[ui][ams][context_menu][dispatch][mark_available]") {
    EmptyGateMock* backend = install_empty_gate_mock();

    REQUIRE(helix::ui::ams_dispatch_backend_action(MenuAction::MARK_AVAILABLE, 1, nullptr));
    REQUIRE(backend->marked_slots == std::vector<int>{1});
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams context menu: Mark Available shows only on a gate marked empty",
                 "[ui][ams][context_menu][mark_available]") {
    EmptyGateMock* backend = install_empty_gate_mock();
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);
    { helix::ui::AmsContextMenu registers_subjects; }
    lv_subject_t* mark = lv_xml_get_subject(nullptr, "ams_slot_mark_available");
    REQUIRE(mark != nullptr);

    SECTION("the empty gate, idle") {
        helix::ui::AmsContextMenu menu;
        REQUIRE(menu.show_near_widget(test_screen(), 1, test_screen(), false, backend));
        CHECK(lv_subject_get_int(mark) == 2);
        lv_obj_t* btn = lv_obj_find_by_name(test_screen(), "btn_mark_available");
        REQUIRE(btn != nullptr);
        CHECK_FALSE(lv_obj_is_hidden(btn));
        CHECK_FALSE(lv_obj_has_state(btn, LV_STATE_DISABLED));
        int tapped = -1;
        menu.set_action_callback([&](MenuAction action, int slot) {
            tapped = action == MenuAction::MARK_AVAILABLE ? slot : -2;
        });
        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(tapped == 1);
    }

    SECTION("the empty gate, paused") {
        LifecycleGuard hold(PrintState::Paused);
        helix::ui::AmsContextMenu menu;
        REQUIRE(menu.show_near_widget(test_screen(), 1, test_screen(), false, backend));
        CHECK(lv_subject_get_int(mark) == 2);
    }

    SECTION("the empty gate, printing") {
        LifecycleGuard hold(PrintState::Printing);
        helix::ui::AmsContextMenu menu;
        REQUIRE(menu.show_near_widget(test_screen(), 1, test_screen(), false, backend));
        CHECK(lv_subject_get_int(mark) == 1);
    }

    SECTION("another gate, after the empty one was shown") {
        {
            helix::ui::AmsContextMenu first;
            REQUIRE(first.show_near_widget(test_screen(), 1, test_screen(), false, backend));
            REQUIRE(lv_subject_get_int(mark) == 2);
        }
        helix::ui::AmsContextMenu menu;
        REQUIRE(menu.show_near_widget(test_screen(), 0, test_screen(), false, backend));
        CHECK(lv_subject_get_int(mark) == 0);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams dispatch: Clear error reaches the backend's clear_fault",
                 "[ui][ams][context_menu][dispatch][stale_fault]") {
    LatchedFaultMock* backend = install_latched_fault_mock();

    REQUIRE(helix::ui::ams_dispatch_backend_action(MenuAction::CLEAR_FAULT, 2, nullptr));
    REQUIRE(backend->cleared_slots == std::vector<int>{2});
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams context menu: Clear error shows only on a lane with a clearable fault",
                 "[ui][ams][context_menu][stale_fault]") {
    LatchedFaultMock* backend = install_latched_fault_mock();
    // ams_context_menu.xml is registered lazily by the AMS panels.
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);
    { helix::ui::AmsContextMenu registers_subjects; }
    lv_subject_t* clear_error = lv_xml_get_subject(nullptr, "ams_slot_clear_error");
    REQUIRE(clear_error != nullptr);

    SECTION("the faulted lane") {
        helix::ui::AmsContextMenu menu;
        REQUIRE(menu.show_near_widget(test_screen(), /*slot_index=*/2, test_screen(),
                                      /*is_loaded=*/false, backend));
        CHECK(lv_subject_get_int(clear_error) == 2);
        lv_obj_t* btn = lv_obj_find_by_name(test_screen(), "btn_clear_error");
        REQUIRE(btn != nullptr);
        CHECK_FALSE(lv_obj_is_hidden(btn));
        CHECK_FALSE(lv_obj_has_state(btn, LV_STATE_DISABLED));
    }

    SECTION("another lane, after the faulted one was shown") {
        {
            helix::ui::AmsContextMenu first;
            REQUIRE(first.show_near_widget(test_screen(), 2, test_screen(), false, backend));
            REQUIRE(lv_subject_get_int(clear_error) == 2);
        }
        helix::ui::AmsContextMenu menu;
        REQUIRE(menu.show_near_widget(test_screen(), /*slot_index=*/0, test_screen(),
                                      /*is_loaded=*/false, backend));
        CHECK(lv_subject_get_int(clear_error) == 0);
    }

    SECTION("the external spool menu never offers it, nor a lane's Check Slot") {
        lv_subject_set_int(clear_error, 2);
        lv_subject_t* gate_check = lv_xml_get_subject(nullptr, "ams_slot_gate_check");
        REQUIRE(gate_check != nullptr);
        lv_subject_set_int(gate_check, 2);
        helix::ui::AmsContextMenu menu;
        REQUIRE(menu.show_for_external_spool(test_screen(), test_screen(), true));
        CHECK(lv_subject_get_int(clear_error) == 0);
        lv_obj_t* btn_gate_check = lv_obj_find_by_name(test_screen(), "btn_gate_check");
        REQUIRE(btn_gate_check != nullptr);
        CHECK(lv_obj_is_hidden(btn_gate_check));
        // Its own rows come on, under its own header.
        lv_obj_t* btn_purge = lv_obj_find_by_name(test_screen(), "btn_purge");
        REQUIRE(btn_purge != nullptr);
        CHECK_FALSE(lv_obj_is_hidden(btn_purge));
        lv_obj_t* header = lv_obj_find_by_name(test_screen(), "slot_header");
        REQUIRE(header != nullptr);
        CHECK(std::string(lv_label_get_text(header)) == "External Spool");
    }
}

// The slot a lane menu opened from keeps its pressed look until the menu closes

TEST_CASE_METHOD(LVGLUITestFixture,
                 "helix::ui::AmsContextMenu: its slot stays marked until the menu closes",
                 "[ui][ams][context_menu][slot_mark]") {
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);
    ui_ams_slot_register();
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(true);
    ams.set_backend(std::make_unique<AmsBackendMock>(4));
    ams.sync_from_backend();
    helix::AmsBackend* backend = ams.get_backend();
    const char* a0[] = {"slot_index", "0", nullptr};
    const char* a1[] = {"slot_index", "1", nullptr};
    auto* s0 = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_slot", a0));
    auto* s1 = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_slot", a1));
    REQUIRE(s0 != nullptr);
    REQUIRE(s1 != nullptr);
    const auto marked = [](lv_obj_t* slot) { return lv_obj_has_state(slot, LV_STATE_CHECKED); };

    auto menu = std::make_unique<helix::ui::AmsContextMenu>();
    REQUIRE(menu->show_near_widget(test_screen(), 0, s0, /*is_loaded=*/false, backend));
    REQUIRE(marked(s0));
    CHECK_FALSE(marked(s1));

    SECTION("a backdrop tap clears it") {
        lv_obj_t* card = lv_obj_find_by_name(test_screen(), "context_menu");
        REQUIRE(card != nullptr);
        lv_obj_send_event(lv_obj_get_parent(card), LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        CHECK_FALSE(marked(s0));
    }
    SECTION("an action clears it") {
        lv_obj_t* edit = lv_obj_find_by_name(test_screen(), "btn_edit");
        REQUIRE(edit != nullptr);
        lv_obj_send_event(edit, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        CHECK_FALSE(marked(s0));
    }
    SECTION("the menu deleted without hide(), as a screen clean or hot reload does, clears it") {
        lv_obj_t* card = lv_obj_find_by_name(test_screen(), "context_menu");
        REQUIRE(card != nullptr);
        lv_obj_delete(lv_obj_get_parent(card));
        CHECK_FALSE(marked(s0));
    }
    SECTION("the panel dropping its menu, as leaving it does, clears it") {
        menu.reset();
        CHECK_FALSE(marked(s0));
    }
    SECTION("opening on another slot moves it") {
        REQUIRE(menu->show_near_widget(test_screen(), 1, s1, /*is_loaded=*/false, backend));
        CHECK_FALSE(marked(s0));
        CHECK(marked(s1));
    }
    SECTION("a tap on the path canvas names no slot widget") {
        menu->hide();
        REQUIRE(menu->show_near_widget(test_screen(), 1, test_screen(), /*is_loaded=*/false,
                                       backend, lv_point_t{10, 10}));
        CHECK_FALSE(marked(s0));
        CHECK_FALSE(marked(s1));
    }
    menu.reset();
    lv_obj_delete(s0);
    lv_obj_delete(s1);
    ams.clear_backends();
}
