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

namespace {} // namespace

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

namespace {} // namespace

// Mark Available (a gate the firmware marked empty after a failed pickup) and Clear
// error (a fault that outlived its dialog, prestonbrown/helixscreen#2049)

namespace {

/// A selector backend with one gate marked empty and one lane latching a fault.
class FlaggedLaneMock : public helix::AmsBackendMock, public helix::ILaneFaults {
  public:
    using helix::AmsBackendMock::AmsBackendMock;
    bool gate_marked_empty(int slot_index) const override {
        return slot_index == empty_slot;
    }
    helix::AmsError mark_gate_available(int slot_index) override {
        marked_slots.push_back(slot_index);
        return helix::AmsErrorHelper::success();
    }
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
    int empty_slot = 1;
    int faulted_slot = 2;
    std::vector<int> marked_slots;
    std::vector<int> cleared_slots;
};

FlaggedLaneMock* install_flagged_lane_mock() {
    helix::AmsState::instance().init_subjects(true);
    auto owned = std::make_unique<FlaggedLaneMock>(4);
    FlaggedLaneMock* backend = owned.get();
    helix::AmsState::instance().set_backend(std::move(owned));
    helix::AmsState::instance().sync_from_backend();
    return backend;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams context menu: Mark Available and Clear error show only on a flagged lane",
                 "[ui][ams][context_menu][mark_available][stale_fault]") {
    FlaggedLaneMock* backend = install_flagged_lane_mock();
    // ams_context_menu.xml is registered lazily by the AMS panels.
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);
    { helix::ui::AmsContextMenu registers_subjects; }
    lv_subject_t* mark = lv_xml_get_subject(nullptr, "ams_slot_mark_available");
    lv_subject_t* clear_error = lv_xml_get_subject(nullptr, "ams_slot_clear_error");
    REQUIRE(mark != nullptr);
    REQUIRE(clear_error != nullptr);

    // In order, over shared subjects: an unflagged lane follows a flagged one.
    const struct {
        const char* name;
        int slot;
        PrintState print;
        int mark;
        int clear_error;
    } rows[] = {
        {"the empty gate, idle", 1, PrintState::Idle, 2, 0},
        {"another gate, after the empty one", 0, PrintState::Idle, 0, 0},
        {"the empty gate, paused", 1, PrintState::Paused, 2, 0},
        {"the empty gate, printing", 1, PrintState::Printing, 1, 0},
        {"the faulted lane", 2, PrintState::Idle, 0, 2},
        {"another lane, after the faulted one", 0, PrintState::Idle, 0, 0},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        process_lvgl(10); // the previous row's card is gone before a name is looked up
        LifecycleGuard hold(row.print);
        helix::ui::AmsContextMenu menu;
        REQUIRE(menu.show_near_widget(test_screen(), row.slot, test_screen(),
                                      /*is_loaded=*/false, backend));
        CHECK(lv_subject_get_int(mark) == row.mark);
        CHECK(lv_subject_get_int(clear_error) == row.clear_error);
        if (row.print != PrintState::Idle || (row.mark != 2 && row.clear_error != 2)) {
            continue;
        }
        lv_obj_t* btn = lv_obj_find_by_name(test_screen(), row.mark == 2 ? "btn_mark_available"
                                                                         : "btn_clear_error");
        REQUIRE(btn != nullptr);
        CHECK_FALSE(lv_obj_is_hidden(btn));
        CHECK_FALSE(lv_obj_has_state(btn, LV_STATE_DISABLED));
        if (row.mark == 2) {
            int tapped = -1;
            menu.set_action_callback([&](MenuAction action, int slot) {
                tapped = action == MenuAction::MARK_AVAILABLE ? slot : -2;
            });
            lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
            helix::ui::UpdateQueue::instance().drain();
            CHECK(tapped == row.slot);
        }
    }

    // The external spool menu offers neither, nor a lane's Check Slot.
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
