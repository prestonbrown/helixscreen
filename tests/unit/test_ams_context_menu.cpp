// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_context_menu.h"
#include "ui_ams_detail.h"
#include "ui_ams_lane_settings.h"
#include "ui_button.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/happy_hare_test_fixtures.h"
#include "core/update_queue.h"
#include "helix/ui/text_metrics.h"
#include "test_helpers/backend_harness.h"
#if HELIX_HAS_PLUGINS
#include "../test_helpers/plugin_host_test_support.h"
#endif
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/snapmaker_test_access.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "../ui_test_utils.h"
#include "ams_backend_cfs.h"
#include "ams_backend_mock.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "ams_types.h"
#include "app_globals.h"
#include "filament_database.h"
#include "filament_op_execute.h"
#include "filament_op_slot_resolver.h"
#include "filament_variants.h"
#include "plugin_menu.h"
#include "printer_discovery.h"
#include "theme_manager.h"
#include "toolchanger_addon.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::printer;
using namespace helix::ui;

// Forwards the private static predicates (friend access).
class AmsContextMenuTestAccess {
  public:
    static bool should_show_clear_spool(const SlotInfo& slot) {
        return AmsContextMenu::should_show_clear_spool(slot);
    }

    using UnloadMode = AmsContextMenu::UnloadMode;

    static UnloadMode decide_unload_mode(bool toolhead_unload, bool can_recover,
                                         bool recovery_attributed, bool supports_eject,
                                         bool slot_has_filament, bool supports_force_eject,
                                         bool slot_empty) {
        return AmsContextMenu::decide_unload_mode(toolhead_unload, can_recover, recovery_attributed,
                                                  supports_eject, slot_has_filament,
                                                  supports_force_eject, slot_empty);
    }

    static bool decide_can_load(bool system_busy, bool toolhead_unload,
                                std::optional<bool> slot_has_filament, bool print_active,
                                std::optional<bool> print_blocks_load = std::nullopt) {
        return AmsContextMenu::decide_can_load(system_busy, toolhead_unload, slot_has_filament,
                                               print_active, /*load_feeds_filament=*/false,
                                               print_blocks_load);
    }

    static bool decide_unload_enabled(bool system_busy, UnloadMode mode, bool print_active,
                                      bool cold_ops_print_gated = false) {
        return AmsContextMenu::decide_unload_enabled(system_busy, mode, print_active,
                                                     cold_ops_print_gated);
    }

    using SlotOpDecision = AmsContextMenu::SlotOpDecision;

    static SlotOpDecision decide_slot_ops(const AmsBackend* backend, int slot_index,
                                          bool pending_is_loaded, bool system_busy,
                                          bool print_blocks_op, bool toolhead_unaccounted) {
        return AmsContextMenu::decide_slot_ops(backend, slot_index, pending_is_loaded, system_busy,
                                               print_blocks_op, toolhead_unaccounted);
    }
};

TEST_CASE("AmsContextMenu::should_show_clear_spool ignores whether filament is present",
          "[ams][context_menu]") {
    struct Row {
        const char* why;
        SlotStatus status;
        int spoolman_id;
        const char* material;
        int local_spool; // 0 for none
        bool offered;
    };
    for (const Row& row : {
             Row{"assigned and loaded", SlotStatus::LOADED, 86, "ASA", 0, true},
             Row{"assigned and empty", SlotStatus::EMPTY, 86, "ASA", 0, true},
             Row{"a material alone", SlotStatus::LOADED, 0, "PLA", 0, true},
             Row{"a Spoolman link alone", SlotStatus::AVAILABLE, 86, "", 0, true},
             Row{"a registry link alone", SlotStatus::AVAILABLE, 0, "", 5, true},
             Row{"nothing assigned", SlotStatus::AVAILABLE, 0, "", 0, false},
             Row{"empty and unassigned", SlotStatus::EMPTY, 0, "", 0, false},
         }) {
        CAPTURE(row.why);
        SlotInfo slot;
        slot.status = row.status;
        slot.spoolman_id = row.spoolman_id;
        slot.material = row.material;
        if (row.local_spool != 0) {
            helix::set_spool_link(slot, helix::LinkedSpool::local(row.local_spool));
        }
        CHECK(AmsContextMenuTestAccess::should_show_clear_spool(slot) == row.offered);
    }
}

// AmsContextMenu::decide_unload_mode() — Unload button operation selection.
//
// The BoxTurtle hub sensor is shared across every lane on a unit, so
// can_recover_lane_position() can read true for EVERY lane at once when AFC
// names no active lane. A prior version of this chain checked RecoverPosition
// unconditionally before Eject, which meant one unattributed stranded lane
// hid Eject from every seated lane sharing its hub — the bug this ruling
// fixes. lane_recovery_is_attributed() breaks the tie: attributed recovery
// outranks Eject, unattributed recovery defers to it.
using UnloadMode = AmsContextMenuTestAccess::UnloadMode;

TEST_CASE("AmsContextMenu::decide_unload_mode picks one action per lane state",
          "[ams][context_menu]") {
    struct Row {
        const char* why;
        bool toolhead_unload, can_recover, attributed, eject, has_filament, force_eject, empty;
        UnloadMode want;
    };
    const Row rows[] = {
        // A slot that unloads via the heated toolhead takes Unload whatever else is claimed.
        {"toolhead-loaded wins", true, true, true, true, true, true, false, UnloadMode::Unload},
        // The backend named this exact lane, so the confident diagnosis beats Eject.
        {"attributed strand outranks Eject", false, true, true, true, true, false, false,
         UnloadMode::RecoverPosition},
        // An unattributed hub-wide trigger must not preempt Eject on a seated lane.
        {"unattributed strand keeps Eject", false, true, false, true, true, false, false,
         UnloadMode::Eject},
        // Nothing to eject: the unattributed Recover is the last way out.
        {"unattributed, nothing ejectable", false, true, false, true, false, false, true,
         UnloadMode::RecoverPosition},
        {"empty lane with force eject", false, false, false, false, false, true, true,
         UnloadMode::ForceEject},
        {"nothing supported", false, false, false, false, false, false, true,
         UnloadMode::Unavailable},
    };
    for (const Row& r : rows) {
        CAPTURE(r.why);
        CHECK(AmsContextMenuTestAccess::decide_unload_mode(r.toolhead_unload, r.can_recover,
                                                           r.attributed, r.eject, r.has_filament,
                                                           r.force_eject, r.empty) == r.want);
    }
}

TEST_CASE("AmsContextMenu::decide_can_load agrees with the backend print guard",
          "[ams][context_menu][print_guard]") {
    using helix::ui::print_blocks_filament_op;
    struct PrintRow {
        PrintState state;
        bool self_homes;
        bool can_load;
    };
    // A paused print loads unless the backend self-homes (AD5X IFS), whose
    // macro would probe into the part.
    for (const PrintRow& row : {
             PrintRow{PrintState::Idle, false, true},
             PrintRow{PrintState::Idle, true, true},
             PrintRow{PrintState::Printing, false, false},
             PrintRow{PrintState::Printing, true, false},
             PrintRow{PrintState::Preparing, false, false},
             PrintRow{PrintState::Preparing, true, false},
             PrintRow{PrintState::Paused, false, true},
             PrintRow{PrintState::Paused, true, false},
         }) {
        CAPTURE(static_cast<int>(row.state), row.self_homes);
        CHECK(AmsContextMenuTestAccess::decide_can_load(
                  /*system_busy=*/false, /*toolhead_unload=*/false, /*slot_has_filament=*/true,
                  print_blocks_filament_op(row.state, row.self_homes)) == row.can_load);
    }

    // A paused self-homing backend loads once homed, when its home is skipped
    // (AD5X on zMod). Unload stays blocked.
    const bool blocks_op = print_blocks_filament_op(PrintState::Paused, /*self_homes=*/true);
    struct HomedRow {
        bool homed;
        bool head_loaded; // another lane at the head: the load would unload it
        bool can_load;
    };
    for (const HomedRow& row : {HomedRow{true, false, true}, HomedRow{false, false, false},
                                HomedRow{true, true, false}}) {
        CAPTURE(row.homed, row.head_loaded);
        CHECK(AmsContextMenuTestAccess::decide_can_load(
                  false, false, true, blocks_op,
                  helix::ui::print_blocks_filament_load(PrintState::Paused, true, true, row.homed,
                                                        row.head_loaded)) == row.can_load);
    }
    CHECK_FALSE(
        AmsContextMenuTestAccess::decide_unload_enabled(false, UnloadMode::Unload, blocks_op));

    CHECK_FALSE(AmsContextMenuTestAccess::decide_can_load(true, false, true, false));   // busy
    CHECK_FALSE(AmsContextMenuTestAccess::decide_can_load(false, true, true, false));   // seated
    CHECK_FALSE(AmsContextMenuTestAccess::decide_can_load(false, false, false, false)); // empty
    // Unpublished presence is not "empty": the backend refuses if it really is.
    CHECK(AmsContextMenuTestAccess::decide_can_load(false, false, std::nullopt, false));
}

TEST_CASE("AmsContextMenu::decide_unload_enabled blocks only the toolhead unload mid-print",
          "[ams][context_menu][print_guard]") {
    using helix::ui::print_blocks_filament_op;
    const auto enabled = [](UnloadMode mode, PrintState state, bool self_homes, bool gated) {
        return AmsContextMenuTestAccess::decide_unload_enabled(
            /*system_busy=*/false, mode, print_blocks_filament_op(state, self_homes), gated);
    };

    struct Row {
        PrintState state;
        bool self_homes;
        bool toolhead; // the heated Unload is offered
    };
    for (const Row& row : {
             Row{PrintState::Idle, false, true},
             Row{PrintState::Printing, false, false},
             Row{PrintState::Printing, true, false},
             Row{PrintState::Paused, false, true},
             Row{PrintState::Paused, true, false},
             Row{PrintState::Preparing, false, false},
         }) {
        CAPTURE(static_cast<int>(row.state), row.self_homes);
        CHECK(enabled(UnloadMode::Unload, row.state, row.self_homes, false) == row.toolhead);
    }

    // Cold lane ops leave the toolhead parked, so a print does not block them
    // unless the firmware refuses them too: AFC's LANE_UNLOAD checks
    // is_printing(), which a paused job does not satisfy.
    for (auto mode : {UnloadMode::Eject, UnloadMode::RecoverPosition, UnloadMode::ForceEject}) {
        CAPTURE(static_cast<int>(mode));
        CHECK(enabled(mode, PrintState::Printing, false, false));
        CHECK(enabled(mode, PrintState::Printing, true, false));
        CHECK_FALSE(enabled(mode, PrintState::Printing, false, true));
        CHECK(enabled(mode, PrintState::Paused, false, true));
    }

    // Busy and Unavailable win over everything.
    CHECK_FALSE(AmsContextMenuTestAccess::decide_unload_enabled(true, UnloadMode::Eject, false));
    CHECK_FALSE(
        AmsContextMenuTestAccess::decide_unload_enabled(false, UnloadMode::Unavailable, false));
}

// A backend that withdraws its unmount offer has to be able to make it stick.
//
// AmsContextMenu composes the loaded signal as an OR
// (`src/ui/filament/ui_ams_context_menu.cpp#AmsContextMenu::decide_slot_ops`): the
// snapshot taken when the menu opens (can_unload_from_toolhead) OR the live pair
// (slot_is_actively_loaded || slot_has_filament_at_toolhead). A rule that lives
// in only one of those three is put back by the other two, so a withdrawal that
// reads correct in the backend never reaches the button. On a tool changer the
// button dispatches UNSELECT_TOOL, which moves a physical machine.

namespace {

/// Real tool-changer backend with the MedusaHC dock sensors attached, driven by
/// raw Moonraker frames. Nothing here is a stand-in: the accessors below are the
/// ones the menu calls.
class DockSensorToolChanger : public AmsBackendToolChanger {
  public:
    DockSensorToolChanger() : AmsBackendToolChanger(nullptr, nullptr) {
        set_discovered_tools({"T0", "T1", "T2", "T3"});
        PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json::array(
            {"toolchanger", "tool T0", "tool T1", "tool T2", "tool T3", "pin_watch io"}));
        set_tool_sensor(helix::toolchanger_addon::resolve_tool_sensor(hw));
    }

    void feed(const nlohmann::json& status) {
        handle_status_update(nlohmann::json{{"method", "notify_status_update"},
                                            {"params", nlohmann::json::array({status, 0.0})}});
    }
};

/// The AMS panels' call site, so a case supplies the inputs the UI supplies:
/// both panels snapshot AmsBackend::can_unload_from_toolhead() for the slot and
/// hand that to the menu as `pending_is_loaded`. The decision itself is
/// production's - this only wires the arguments.
[[nodiscard]] AmsContextMenuTestAccess::SlotOpDecision ops_for(const AmsBackend& backend, int slot,
                                                               bool print_blocks_op = false) {
    return AmsContextMenuTestAccess::decide_slot_ops(
        &backend, slot, backend.can_unload_from_toolhead(slot), backend.get_system_info().is_busy(),
        print_blocks_op, backend.toolhead_filament_unaccounted().value_or(false));
}

} // namespace

// A U1 head whose toolhead switch reads filament while channel_state says
// preload_finish: filament parked short of the nozzle. The menu offers the
// heated Unload for it and keeps Load, since the head is not loaded.
TEST_CASE("Snapmaker lane menu offers Unload and Load for filament parked in the toolhead",
          "[ams][context_menu][snapmaker][parked]") {
    using UnloadMode = AmsContextMenuTestAccess::UnloadMode;
    helix::test::RegisteredWired<helix::AmsBackendSnapmaker> reg;
    auto& backend = *reg;
    auto feed = [&](const char* channel_state, bool switch_detected) {
        backend.fire_status(nlohmann::json{
            {"toolhead", {{"extruder", "extruder3"}}},
            {"filament_feed right",
             {{"extruder3", {{"filament_detected", true}, {"channel_state", channel_state}}}}},
            {"filament_motion_sensor e3_filament", {{"filament_detected", switch_detected}}}});
    };

    SECTION("parked") {
        feed("preload_finish", true);
        const auto d = ops_for(backend, 3);
        CHECK(d.unload_mode == UnloadMode::Unload);
        CHECK(d.unload_enabled);
        CHECK(d.can_load);
    }
    SECTION("switch clear: nothing to unload") {
        feed("preload_finish", false);
        const auto d = ops_for(backend, 3);
        CHECK(d.unload_mode == UnloadMode::Unavailable);
        CHECK_FALSE(d.unload_enabled);
        CHECK(d.can_load);
    }
    SECTION("loaded to the nozzle") {
        feed("load_finish", true);
        const auto d = ops_for(backend, 3);
        CHECK(d.unload_mode == UnloadMode::Unload);
        CHECK(d.unload_enabled);
        CHECK_FALSE(d.can_load);
    }
}

TEST_CASE("Happy Hare's loaded gate offers Eject beside Unload", "[ams][context_menu][2330]") {
    // MMU_EJECT on the selected gate unloads it first, so the loaded gate can be
    // ejected from the screen; every other gate keeps its single button.
    using UnloadMode = AmsContextMenuTestAccess::UnloadMode;
    helix::test::RegisteredBackend<helix::AmsBackendHappyHareTestHelper> reg;
    auto& hh = *reg;
    hh.initialize_test_gates(4);
    hh.set_running(true);
    hh.feed_mmu_status({{"gate", 1},
                        {"tool", 1},
                        {"filament", "Loaded"},
                        {"filament_pos", 10},
                        {"action", "Idle"},
                        {"gate_status", {1, 2, 1, 0}}});

    const auto loaded = ops_for(hh, 1);
    CHECK(loaded.unload_mode == UnloadMode::Unload);
    CHECK(loaded.unload_enabled);
    CHECK(loaded.eject_beside_unload);

    const auto idle_gate = ops_for(hh, 2);
    CHECK(idle_gate.unload_mode == UnloadMode::Eject);
    CHECK_FALSE(idle_gate.eject_beside_unload);

    const auto empty_gate = ops_for(hh, 3);
    CHECK_FALSE(empty_gate.eject_beside_unload);

    // A gate Happy Hare has not checked says why it offers no Eject.
    CHECK(hh.eject_unavailable_reason(3).empty());
    hh.feed_mmu_status({{"gate_status", {1, 2, 1, -1}}});
    CHECK(ops_for(hh, 3).unload_mode == UnloadMode::Unavailable);
    CHECK_FALSE(hh.eject_unavailable_reason(3).empty());
    CHECK(hh.eject_unavailable_reason(2).empty());
}

TEST_CASE("Lane menus withdraw Unload while the toolhead is unaccounted",
          "[ams][context_menu][1324]") {
    // Filament at the toolhead with no lane claiming it: the lane the menu is
    // open on may not be the seated one, so neither the heated unload nor a
    // cold eject is offered on any lane. The computed mode is left alone - a
    // relabel to Eject would cold-retract the lane that is secretly seated -
    // only the enablement withdraws, and the sidebar's active-head Unload
    // covers the state instead.
    using UnloadMode = AmsContextMenuTestAccess::UnloadMode;

    AmsBackendMock loaded(4);
    REQUIRE(loaded.start());
    // Slot 0 is the mock's default loaded lane.
    REQUIRE(loaded.can_unload_from_toolhead(0));
    CHECK(ops_for(loaded, 0).unload_enabled);
    loaded.stop();

    AmsBackendMock unaccounted(4);
    unaccounted.set_initial_state_scenario("unaccounted");
    REQUIRE(unaccounted.start());
    REQUIRE(unaccounted.toolhead_filament_unaccounted().value_or(false));
    const auto d = ops_for(unaccounted, 0);
    CHECK(d.unload_mode == UnloadMode::Unload);
    CHECK_FALSE(d.unload_enabled);
    unaccounted.stop();
}

TEST_CASE("A dock-sensor fault disables Unmount, says why, and recovery brings it back",
          "[ams][context_menu][toolchanger]") {
    using UnloadMode = AmsContextMenuTestAccess::UnloadMode;
    const auto mounted = [](int tool) {
        return nlohmann::json{{"medusahc", {{"operation", "idle"}, {"current_tool", tool}}}};
    };
    DockSensorToolChanger backend;
    backend.feed(mounted(1));
    REQUIRE(ops_for(backend, 1).is_loaded);

    // -2: the sensors cannot tell which tool is mounted. The parse holds the
    // last known tool, so current_slot still names tool 1.
    backend.feed(mounted(-2));
    REQUIRE(backend.get_current_slot() == 1);
    REQUIRE(backend.is_filament_loaded());
    // ERROR is not is_busy(), so the loaded signal has to grey the button.
    REQUIRE_FALSE(backend.get_system_info().is_busy());
    const auto faulted = ops_for(backend, 1);
    REQUIRE_FALSE(faulted.is_loaded);
    CHECK(faulted.unload_mode == UnloadMode::Unavailable);
    CHECK_FALSE(faulted.unload_enabled);
    // The hint is gated on !unload_enabled.
    CHECK_FALSE(backend.unload_blocked_reason(1).empty());

    backend.feed(mounted(1));
    CHECK(ops_for(backend, 1).is_loaded);
    CHECK(backend.unload_blocked_reason(1).empty());
    for (int slot : {0, 2, 3}) {
        CAPTURE(slot); // a docked tool is never a target
        CHECK_FALSE(ops_for(backend, slot).is_loaded);
    }
}

TEST_CASE("A mount-to-feed tool changer offers the heated Unload on docked tools",
          "[ams][context_menu][toolchanger][mount_feed]") {
    using UnloadMode = AmsContextMenuTestAccess::UnloadMode;
    DockSensorToolChanger backend;
    backend.set_mounts_to_feed(true);

    SECTION("nothing on the carriage") {
        backend.feed(nlohmann::json{{"medusahc", {{"operation", "idle"}, {"current_tool", -1}}}});
        for (int slot : {0, 1, 2, 3}) {
            CAPTURE(slot);
            const auto d = ops_for(backend, slot);
            CHECK(d.unload_mode == UnloadMode::Unload);
            CHECK(d.unload_enabled);
            CHECK(d.can_load);
            CHECK(helix::ui::read_unload_target_loaded(&backend, backend.get_system_info(), slot));
        }
    }
    SECTION("another tool mounted") {
        backend.feed(nlohmann::json{{"medusahc", {{"operation", "idle"}, {"current_tool", 1}}}});
        const auto docked = ops_for(backend, 2);
        CHECK(docked.unload_mode == UnloadMode::Unload);
        CHECK(docked.unload_enabled);
        CHECK(ops_for(backend, 1).unload_enabled);
    }
    SECTION("a dock-sensor fault withdraws it") {
        backend.feed(nlohmann::json{{"medusahc", {{"operation", "idle"}, {"current_tool", 1}}}});
        backend.feed(nlohmann::json{{"medusahc", {{"operation", "idle"}, {"current_tool", -2}}}});
        for (int slot : {0, 1, 2, 3}) {
            CAPTURE(slot);
            CHECK_FALSE(ops_for(backend, slot).unload_enabled);
        }
    }
    SECTION("without mount-to-feed a docked tool is still no target") {
        backend.set_mounts_to_feed(false);
        backend.feed(nlohmann::json{{"medusahc", {{"operation", "idle"}, {"current_tool", 1}}}});
        CHECK_FALSE(backend.slot_filament_parked_in_toolhead(2));
        CHECK(ops_for(backend, 2).unload_mode == UnloadMode::Unavailable);
    }
}

TEST_CASE("A no-feed tool changer's menu offers Mount and Park, never a filament op",
          "[ams][context_menu][toolchanger]") {
    // Each tool carries its own filament permanently, so presence is true for
    // all four at once and decides nothing. Which tool is on the carriage
    // decides Mount and Park; nothing decides Load or Unload, which are by hand.
    DockSensorToolChanger backend;
    backend.feed(nlohmann::json{{"medusahc", {{"operation", "idle"}, {"current_tool", 1}}}});
    REQUIRE(backend.get_current_slot() == 1);
    REQUIRE_FALSE(backend.get_system_info().is_busy());

    const auto view = helix::ui::read_filament_head_view(&backend, get_printer_state());
    REQUIRE(view.heads.size() == 4);
    CHECK(view.mounted_head == 1);

    const auto mounted = helix::ui::decide_slot_actions(view, 1);
    CHECK_FALSE(mounted.load.enabled);
    CHECK_FALSE(mounted.load.reason.empty());
    CHECK_FALSE(mounted.unload.enabled);
    CHECK(mounted.mount.visible);
    CHECK_FALSE(mounted.mount.enabled);
    CHECK(mounted.park.visible == backend.supports_tool_park());

    for (int slot : {0, 2, 3}) {
        CAPTURE(slot);
        const auto docked = helix::ui::decide_slot_actions(view, slot);
        CHECK_FALSE(docked.load.enabled);
        CHECK(docked.mount.visible);
        CHECK(docked.mount.enabled);
        CHECK_FALSE(docked.park.visible);
    }

    // A swap hands Mount over: the departed tool becomes mountable.
    backend.feed(nlohmann::json{{"medusahc", {{"operation", "idle"}, {"current_tool", 3}}}});
    const auto after = helix::ui::read_filament_head_view(&backend, get_printer_state());
    CHECK(helix::ui::decide_slot_actions(after, 1).mount.enabled);
    CHECK_FALSE(helix::ui::decide_slot_actions(after, 3).mount.enabled);
}

// on_created: the header names the position in the backend's own word

TEST_CASE_METHOD(LVGLUITestFixture,
                 "AmsContextMenu: the slot header names the position as the hardware does",
                 "[ui][ams][context_menu][cfs]") {
    // ams_context_menu.xml is registered lazily by AmsPanel/AmsOverviewPanel
    // rather than by helix::register_xml_components(), so the fixture's
    // "every component" registration does not cover it.
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);
    // AmsBackendMock reports Happy Hare, whose noun is Gate: "Slot 3" would be the
    // English word for what the firmware and every other surface call a gate.
    auto mock = std::make_unique<AmsBackendMock>(4);
    REQUIRE(mock->lane_noun() == LaneNoun::Gate);
    // A CFS prints box number and bay letter on each bay: global slot 5 is 2B.
    helix::printer::AmsBackendCfs cfs(nullptr, nullptr);
    const std::tuple<AmsBackend*, int, const char*> cases[] = {{mock.get(), 2, "Gate 3"},
                                                               {&cfs, 5, "2B"}};
    for (const auto& [backend, slot, want] : cases) {
        AmsContextMenu menu;
        REQUIRE(menu.show_near_widget(test_screen(), slot, test_screen(), /*is_loaded=*/false,
                                      backend));
        lv_obj_t* header = lv_obj_find_by_name(test_screen(), "slot_header");
        REQUIRE(header != nullptr);
        CHECK(std::string(lv_label_get_text(header)) == want);
    }
}

// on_created: Clear Spool greys out with a reason while its lane feeds the job

namespace {

/// Pin the lifecycle through the wire driver for one case and restore a
/// machine-free state on scope exit, even when an assertion throws: the
/// lifecycle subject outlives every test in this binary, and a latched
/// PRINTING changes what any later test's Clear Spool is allowed to do.
class ScopedWireState {
  public:
    ScopedWireState(PrinterState& st, helix::PrintJobState s) : st_(st) {
        helix::test::set_wire_state(st_, s);
    }
    ~ScopedWireState() {
        helix::test::set_wire_state(st_, helix::PrintJobState::STANDBY);
    }

  private:
    PrinterState& st_;
};

} // namespace

TEST_CASE("AmsContextMenu::decide_offers_pa_calibration needs the filament at an idle nozzle",
          "[ams][context_menu][pa_calibration]") {
    CHECK(AmsContextMenu::decide_offers_pa_calibration(true, true, false, false));
    CHECK_FALSE(AmsContextMenu::decide_offers_pa_calibration(false, true, false, false));
    CHECK_FALSE(AmsContextMenu::decide_offers_pa_calibration(true, false, false, false));
    CHECK_FALSE(AmsContextMenu::decide_offers_pa_calibration(true, true, true, false));
    CHECK_FALSE(AmsContextMenu::decide_offers_pa_calibration(true, true, false, true));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "AmsContextMenu: Calibrate PA shows on the loaded lane of a measuring printer",
                 "[ui][ams][context_menu][pa_calibration]") {
    auto backend = std::make_unique<AmsBackendMock>(4);
    REQUIRE(backend->slot_is_actively_loaded(0));
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);
    ScopedWireState idle(state(), helix::PrintJobState::STANDBY);

    struct Hardware {
        explicit Hardware(std::vector<std::string> objects) {
            helix::PrinterDiscovery hw;
            hw.parse_objects(objects);
            hw.set_printer_objects(objects);
            get_printer_state().set_hardware(hw);
        }
        ~Hardware() {
            get_printer_state().set_hardware(helix::PrinterDiscovery{});
        }
    };
    const auto offered = [&](int slot, bool loaded) {
        AmsContextMenu menu;
        REQUIRE(menu.show_near_widget(test_screen(), slot, test_screen(), loaded, backend.get()));
        lv_obj_t* btn = lv_obj_find_by_name(test_screen(), "btn_pa_calibrate");
        REQUIRE(btn != nullptr);
        return !lv_obj_is_hidden(btn);
    };

    SECTION("a printer that measures") {
        Hardware hw({"extruder", "prtouch_v3", "helix_pa_gauge"});
        CHECK(offered(0, true));
        CHECK_FALSE(offered(1, false));
    }
    SECTION("a printer that cannot") {
        Hardware hw({"extruder", "prtouch_v3"});
        CHECK_FALSE(offered(0, true));
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "AmsContextMenu: Clear Spool greys out with a reason while its lane feeds the job",
                 "[ui][ams][context_menu][1661]") {
    auto backend = std::make_unique<AmsBackendMock>(4);
    REQUIRE(backend->lane_noun() == LaneNoun::Gate);
    // Slot 0 is the loaded, current lane, the one a job draws from.
    REQUIRE(backend->slot_is_actively_loaded(0));
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);
    const auto subject = [](const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return s;
    };
    const auto clear_button = [this] {
        lv_obj_t* btn = lv_obj_find_by_name(test_screen(), "btn_clear_spool");
        REQUIRE(btn != nullptr);
        return btn;
    };

    {
        ScopedWireState idle(state(), helix::PrintJobState::STANDBY);
        AmsContextMenu menu;
        REQUIRE(menu.show_near_widget(test_screen(), 0, test_screen(), true, backend.get()));
        CHECK(lv_subject_get_int(subject("ams_slot_can_clear")) == 1);
        CHECK(lv_subject_get_int(subject("ams_slot_clear_hint_visible")) == 0);
        CHECK_FALSE(lv_obj_has_state(clear_button(), LV_STATE_DISABLED));
    }
    {
        ScopedWireState printing(state(), helix::PrintJobState::PRINTING);
        AmsContextMenu menu;
        REQUIRE(menu.show_near_widget(test_screen(), 0, test_screen(), true, backend.get()));
        CHECK(lv_subject_get_int(subject("ams_slot_can_clear")) == 0);
        // The reason is on screen in the backend's own word for the position.
        const std::string hint = lv_subject_get_string(subject("ams_slot_clear_hint"));
        CHECK(hint.find("Gate 1") != std::string::npos);
        CHECK(hint.find("feeding the current print") != std::string::npos);
        CHECK(lv_subject_get_int(subject("ams_slot_clear_hint_visible")) == 1);
        // Revealed but disabled, so a finger cannot fire a refused clear.
        CHECK_FALSE(lv_obj_is_hidden(clear_button()));
        CHECK(lv_obj_has_state(clear_button(), LV_STATE_DISABLED));
    }

    // The subjects outlive the menu. The bypass spool's own Clear erases its
    // assignment, not a lane's, so the refusal above must not render under it.
    AmsContextMenu ext_menu;
    REQUIRE(ext_menu.show_for_external_spool(test_screen(), test_screen()));
    CHECK(lv_subject_get_int(subject("ams_slot_can_clear")) == 1);
    CHECK(std::string(lv_subject_get_string(subject("ams_slot_clear_hint"))).empty());
    CHECK(lv_subject_get_int(subject("ams_slot_clear_hint_visible")) == 0);
    CHECK_FALSE(lv_obj_has_state(clear_button(), LV_STATE_DISABLED));
}

// on_created: Preload follows the backend capability and the print gate

namespace {
/// Open slot 1's menu and return the named widget from it.
lv_obj_t* open_lane_button(AmsContextMenu& menu, lv_obj_t* screen, AmsBackend* backend,
                           const char* name) {
    REQUIRE(menu.show_near_widget(screen, /*slot_index=*/1, screen, /*is_loaded=*/false, backend));
    lv_obj_t* found = lv_obj_find_by_name(screen, name);
    REQUIRE(found != nullptr);
    return found;
}

/// A mock whose "filament at the toolhead" answer the test sets.
class PreloadMock : public AmsBackendMock {
  public:
    using AmsBackendMock::AmsBackendMock;
    bool loaded = false;
    [[nodiscard]] bool is_filament_loaded() const override {
        return loaded;
    }
};

class MeasuringMock : public AmsBackendMock {
  public:
    using AmsBackendMock::AmsBackendMock;
    bool measures = true;
    int measured_slot = -1;
    [[nodiscard]] bool supports_measured_load() const override {
        return measures;
    }
    AmsError load_filament_measured(int slot_index) override {
        measured_slot = slot_index;
        return AmsErrorHelper::success();
    }
};
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "AmsContextMenu: Load and Measure follows the backend",
                 "[ui][ams][context_menu][load_measured]") {
    auto owned = std::make_unique<MeasuringMock>(4);
    MeasuringMock* backend = owned.get();
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);

    struct Row {
        bool measures;
        helix::PrintJobState job;
        bool hidden;
        bool disabled;
    };
    for (const Row& row : {Row{true, helix::PrintJobState::STANDBY, false, false},
                           Row{true, helix::PrintJobState::PRINTING, false, true},
                           Row{false, helix::PrintJobState::STANDBY, true, false}}) {
        CAPTURE(row.measures, static_cast<int>(row.job));
        backend->measures = row.measures;
        ScopedWireState job(state(), row.job);
        AmsContextMenu menu;
        lv_obj_t* btn = open_lane_button(menu, test_screen(), backend, "btn_load_measured");
        CHECK(lv_obj_is_hidden(btn) == row.hidden);
        if (!row.hidden) {
            CHECK(lv_obj_has_state(btn, LV_STATE_DISABLED) == row.disabled);
        }
        menu.hide();
        process_lvgl(20);
    }

    // The action reaches the backend with its slot.
    AmsState::instance().set_backend(std::move(owned));
    CHECK(ams_dispatch_backend_action(AmsContextMenu::MenuAction::LOAD_MEASURED, 2, nullptr,
                                      nullptr));
    CHECK(backend->measured_slot == 2);
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "AmsContextMenu: Preload shows for a preloading backend and greys when blocked",
                 "[ui][ams][context_menu][preload]") {
    auto backend = std::make_unique<PreloadMock>(4);
    REQUIRE(backend->supports_lane_preload());
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);

    struct Row {
        bool loaded; // filament at the toolhead
        helix::PrintJobState job;
        bool disabled;
    };
    for (const Row& row : {Row{false, helix::PrintJobState::STANDBY, false},
                           Row{true, helix::PrintJobState::STANDBY, true},
                           Row{false, helix::PrintJobState::PRINTING, true}}) {
        CAPTURE(row.loaded, static_cast<int>(row.job));
        backend->loaded = row.loaded;
        ScopedWireState job(state(), row.job);
        AmsContextMenu menu;
        lv_obj_t* btn = open_lane_button(menu, test_screen(), backend.get(), "btn_preload");
        CHECK_FALSE(lv_obj_is_hidden(btn));
        CHECK(lv_obj_has_state(btn, LV_STATE_DISABLED) == row.disabled);
        menu.hide();
        process_lvgl(20);
    }

    // The external spool hides it, even after a lane menu showed it.
    AmsContextMenu ext_menu;
    REQUIRE(ext_menu.show_for_external_spool(test_screen(), test_screen()));
    lv_obj_t* btn = lv_obj_find_by_name(test_screen(), "btn_preload");
    REQUIRE(btn != nullptr);
    CHECK(lv_obj_is_hidden(btn));
}

// A Z-Mod Creator 5 with the afclite shim: Load is a feed

TEST_CASE("Load stays offered on the mounted head when Load is a feed",
          "[ams][context_menu][toolchanger][zmod][feed]") {
    nlohmann::json objects = nlohmann::json::array(
        {"zmod", "zmod_color", "save_variables", "zmod_afclite", "AFC", "AFC_unit C5",
         "AFC_lane E0", "AFC_lane E1", "AFC_lane E2", "AFC_lane E3"});
    for (int i = 1; i <= 4; ++i) {
        objects.push_back("gcode_button extruder_pos" + std::to_string(i));
        objects.push_back("gcode_button extruder_grab" + std::to_string(i));
    }
    helix::PrinterDiscovery hw;
    hw.parse_objects(objects);

    helix::test::ToolChangerHelper feeding(4);
    feeding.set_tool_sensor(helix::toolchanger_addon::resolve_tool_sensor(hw));
    feeding.set_tool_feed(helix::toolchanger_addon::resolve_tool_feed(hw));
    feeding.feed(nlohmann::json{{"zmod_color", {{"active_tool_id", 1}}}});
    REQUIRE(feeding.get_current_slot() == 1);

    CHECK(ops_for(feeding, 1).can_load);
    CHECK(ops_for(feeding, 0).can_load);

    // The same carriage reading on a changer whose Load is a mount refuses the
    // mounted tool.
    helix::test::ToolChangerHelper mounting(4);
    mounting.set_tool_sensor(helix::toolchanger_addon::resolve_tool_sensor(hw));
    mounting.feed(nlohmann::json{{"zmod_color", {{"active_tool_id", 1}}}});
    CHECK_FALSE(ops_for(mounting, 1).can_load);
}

// on_created: the eject refusal is the backend's to explain

namespace {
class EjectReasonBackend : public AmsBackendMock {
  public:
    using AmsBackendMock::AmsBackendMock;
    std::string reason;
    [[nodiscard]] std::string eject_unavailable_reason(int /*slot_index*/) const override {
        return reason;
    }
};
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "the context menu shows a backend's eject reason",
                 "[ui][ams][context_menu]") {
    auto backend = std::make_unique<EjectReasonBackend>(4);
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);

    for (const char* reason : {"x", ""}) {
        CAPTURE(reason);
        backend->reason = reason;
        AmsContextMenu menu;
        lv_obj_t* label =
            open_lane_button(menu, test_screen(), backend.get(), "eject_force_move_hint");
        CHECK(lv_obj_is_hidden(label) == backend->reason.empty());
        lv_subject_t* hint = lv_xml_get_subject(nullptr, "ams_slot_eject_hint");
        REQUIRE(hint != nullptr);
        if (!backend->reason.empty()) {
            CHECK(std::string(lv_subject_get_string(hint)) == reason);
        }
        lv_subject_t* visible = lv_xml_get_subject(nullptr, "ams_slot_eject_hint_visible");
        REQUIRE(visible != nullptr);
        CHECK(lv_subject_get_int(visible) == (backend->reason.empty() ? 0 : 1));
        menu.hide();
        process_lvgl(20);
    }
}

// Plugin items for the slot

#if HELIX_HAS_PLUGINS
namespace {

/// One enabled plugin declaring a filament_slot item whose handler records its context.
struct SlotMenuPlugin {
    helix::plugin::test::TempDir tmp;
    std::unique_ptr<helix::plugin::test::HostRig> rig;

    SlotMenuPlugin() {
        std::filesystem::create_directories(tmp.path / "slot-plug");
        std::ofstream(tmp.path / "slot-plug" / "manifest.json")
            << R"({"id":"slot-plug","name":"Slot Plug","version":"1.0.0","menu_items":[
                 {"id":"look","menu":"filament_slot","label":"Look up","handler":"look"}]})";
        std::ofstream(tmp.path / "slot-plug" / "main.lua") << R"(
            helix.ui.on("look", function(ctx)
                seen = string.format("%s|%s|%s|%s", tostring(ctx.unit), tostring(ctx.slot),
                                     tostring(ctx.label), tostring(ctx.material))
            end)
        )";
        rig = std::make_unique<helix::plugin::test::HostRig>(
            helix::plugin::test::enabled("slot-plug", {}));
        rig->host->load_from(tmp.path.string());
    }

    std::string seen() {
        lua_State* L = rig->host->runtime("slot-plug")->state();
        lua_getglobal(L, "seen");
        std::string s = lua_isnil(L, -1) ? "nil" : lua_tostring(L, -1);
        lua_pop(L, 1);
        return s;
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "AmsContextMenu: plugin rows get their own column",
                 "[ui][ams][context_menu][plugin]") {
    SlotMenuPlugin plugin;
    auto backend = std::make_unique<AmsBackendMock>(4);
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);

    AmsContextMenu menu;
    REQUIRE(menu.show_near_widget(test_screen(), /*slot_index=*/2, test_screen(),
                                  /*is_loaded=*/false, backend.get()));
    lv_obj_t* col = lv_obj_find_by_name(test_screen(), "col_plugins");
    REQUIRE(col);
    CHECK(lv_obj_get_parent(col) == lv_obj_find_by_name(test_screen(), "menu_columns"));
    CHECK_FALSE(lv_obj_is_hidden(col));
    lv_obj_t* heading = lv_obj_find_by_name(col, "heading_text");
    REQUIRE(heading);
    CHECK(std::string(lv_label_get_text(heading)) == "Slot Plug");
    lv_obj_t* button = lv_obj_find_by_name(col, "item_button");
    REQUIRE(button);
    lv_obj_t* label = ui_button_get_label(button);
    REQUIRE(label);
    CHECK(std::string(lv_label_get_text(label)) == "Look up");

    const std::string material = backend->get_slot_info(2).material;
    lv_obj_send_event(lv_obj_get_parent(button), LV_EVENT_CLICKED, nullptr);
    CHECK_FALSE(menu.is_visible());
    CHECK(plugin.seen() == "0|2|Gate 3|" + (material.empty() ? std::string("nil") : material));
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture, "AmsContextMenu: the plugin column hides without plugin items",
                 "[ui][ams][context_menu][plugin]") {
    auto backend = std::make_unique<AmsBackendMock>(4);
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);
    AmsContextMenu menu;
    REQUIRE(menu.show_near_widget(test_screen(), /*slot_index=*/2, test_screen(),
                                  /*is_loaded=*/false, backend.get()));
    lv_obj_t* col = lv_obj_find_by_name(test_screen(), "col_plugins");
    REQUIRE(col);
    CHECK(lv_obj_get_child_count(col) == 0);
    CHECK(lv_obj_is_hidden(col));
    menu.hide();
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture, "AmsContextMenu: the external spool takes no plugin rows",
                 "[ui][ams][context_menu][plugin]") {
    SlotMenuPlugin plugin;
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);
    AmsContextMenu menu;
    REQUIRE(menu.show_for_external_spool(test_screen(), test_screen()));
    lv_obj_t* col = lv_obj_find_by_name(test_screen(), "col_plugins");
    REQUIRE(col);
    CHECK(lv_obj_get_child_count(col) == 0);
    CHECK(lv_obj_is_hidden(col));
    menu.hide();
    process_lvgl(20);
}
#endif // HELIX_HAS_PLUGINS

// Edit Spool

TEST_CASE_METHOD(LVGLUITestFixture, "AmsContextMenu: Edit Spool opens the editor",
                 "[ui][ams][context_menu][edit_spool]") {
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);
    auto backend = std::make_unique<AmsBackendMock>(4);

    AmsContextMenu menu;
    std::optional<AmsContextMenu::MenuAction> fired;
    menu.set_action_callback(
        [&](AmsContextMenu::MenuAction action, int /*slot*/) { fired = action; });
    REQUIRE(menu.show_near_widget(test_screen(), /*slot_index=*/1, test_screen(),
                                  /*is_loaded=*/false, backend.get()));

    lv_obj_t* btn = lv_obj_find_by_name(test_screen(), "btn_edit");
    REQUIRE(btn != nullptr);
    lv_obj_t* label = ui_button_get_label(btn);
    REQUIRE(label != nullptr);
    CHECK(lv_label_get_text(label)[0] != '\0');

    lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
    UpdateQueue::instance().drain();
    REQUIRE(fired.has_value());
    CHECK(*fired == AmsContextMenu::MenuAction::EDIT);
}

// A lane menu never scrolls

namespace {

/// A Happy Hare lane whose menu offers everything it can: Check Slot, Preload,
/// an editable Endless Spool and a writable tool map. With Spoolman on and the
/// mock's seeded material, Select Spool, Scan QR and Clear Spool show too.
std::unique_ptr<AmsBackendMock> fullest_lane_backend() {
    auto backend = std::make_unique<AmsBackendMock>(4);
    backend->set_operation_delay(0);
    backend->set_endless_spool_supported(true);
    backend->set_endless_spool_editable(true);
    backend->set_remap_strategy(AmsBackend::RemapStrategy::Native);
    backend->set_remap_ready(true);
    return backend;
}

/// Spoolman availability for one case, put back on scope exit.
class ScopedSpoolman {
  public:
    ScopedSpoolman() {
        // The app raises the second from the first.
        for (const char* name : {"printer_has_spoolman", "spool_source_available"}) {
            lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
            REQUIRE(subject != nullptr);
            was_.emplace_back(subject, lv_subject_get_int(subject));
            lv_subject_set_int(subject, 1);
        }
    }
    ~ScopedSpoolman() {
        for (const auto& [subject, was] : was_) {
            lv_subject_set_int(subject, was);
        }
    }

  private:
    std::vector<std::pair<lv_subject_t*, int32_t>> was_;
};

struct MenuFit {
    int32_t card_h = 0;
    int32_t available_h = 0;
    int32_t scroll_bottom = 0;
    int32_t scroll_right = 0;
    lv_area_t card{};
    std::string layout; ///< each shown column's width and height, for the failure message
};

/// Open the fullest lane menu on slot 2 at @p w x @p h and measure its card.
MenuFit measure_lane_menu(LVGLUITestFixture& fx, int32_t w, int32_t h, bool with_plugins) {
    lv_display_t* disp = lv_display_get_default();
    ScopedResolution res(disp, w, h);
    theme_manager_refresh_layout_constants(disp);

    auto backend = fullest_lane_backend();
    AmsContextMenu menu;
    REQUIRE(menu.show_near_widget(fx.test_screen(), /*slot_index=*/2, fx.test_screen(),
                                  /*is_loaded=*/false, backend.get()));
    lv_obj_t* card = lv_obj_find_by_name(fx.test_screen(), "context_menu");
    REQUIRE(card != nullptr);
    lv_obj_update_layout(lv_obj_get_screen(card));
    // Every action this backend offers is on the card being measured.
    for (const char* name : {"btn_gate_check", "btn_preload", "btn_spoolman", "btn_clear_spool"}) {
        INFO(name);
        lv_obj_t* btn = lv_obj_find_by_name(card, name);
        REQUIRE(btn != nullptr);
        CHECK_FALSE(lv_obj_is_hidden(btn));
    }
    lv_obj_t* plugins = lv_obj_find_by_name(card, "col_plugins");
    REQUIRE(plugins != nullptr);
    CHECK(lv_obj_is_hidden(plugins) == !with_plugins);

    MenuFit fit;
    lv_obj_t* columns = lv_obj_find_by_name(card, "menu_columns");
    REQUIRE(columns != nullptr);
    for (uint32_t i = 0; i < lv_obj_get_child_count(columns); ++i) {
        lv_obj_t* col = lv_obj_get_child(columns, static_cast<int32_t>(i));
        if (!lv_obj_is_hidden(col)) {
            fit.layout += std::string(lv_obj_get_name(col)) + " " +
                          std::to_string(lv_obj_get_width(col)) + "x" +
                          std::to_string(lv_obj_get_height(col)) + "; ";
        }
    }
    fit.card_h = lv_obj_get_height(card);
    fit.available_h =
        lv_obj_get_height(lv_obj_get_parent(card)) - 2 * theme_manager_get_spacing("space_md");
    fit.scroll_bottom = lv_obj_get_scroll_bottom(card);
    fit.scroll_right = lv_obj_get_scroll_right(card);
    lv_obj_get_coords(card, &fit.card);
    menu.hide();
    fx.process_lvgl(20);
    return fit;
}

void check_fits(const MenuFit& fit, int32_t w, int32_t h) {
    CAPTURE(w, h, fit.card_h, fit.available_h, fit.scroll_bottom, fit.scroll_right, fit.layout);
    CHECK(fit.card_h <= fit.available_h);
    CHECK(fit.scroll_bottom <= 0);
    CHECK(fit.scroll_right <= 0);
    CHECK(fit.card.x1 >= 0);
    CHECK(fit.card.y1 >= 0);
    CHECK(fit.card.x2 < w);
    CHECK(fit.card.y2 < h);
}

// The fixture's theme keeps the 800x480 body font at every size, so its rows
// measure wider than a device's. The landscape screens absorb that; 320x480 does
// not, so its flow is pinned with measured sizes in decide_column_flow's test.
constexpr std::pair<int32_t, int32_t> kMenuSizes[] = {{800, 480}, {480, 320}, {480, 272}};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "AmsContextMenu: the external spool offers Clear Spool for a registry link alone",
                 "[ui][ams][context_menu][local_spools]") {
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);
    SlotInfo linked;
    helix::set_spool_link(linked, helix::LinkedSpool::local(5));
    helix::AmsStateTestAccess::seed_external_spool(linked);
    REQUIRE(AmsState::instance().get_external_spool_info().has_value());

    AmsContextMenu menu;
    REQUIRE(menu.show_for_external_spool(test_screen(), test_screen()));
    lv_obj_t* btn = lv_obj_find_by_name(test_screen(), "btn_clear_spool");
    REQUIRE(btn != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(btn));
    menu.hide();
    process_lvgl(20);
    AmsState::instance().clear_external_spool_info();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "AmsContextMenu: Select Spool follows the spool source, not Spoolman alone",
                 "[ui][ams][context_menu][local_spools]") {
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);
    lv_subject_t* has_spoolman = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    lv_subject_t* has_source = lv_xml_get_subject(nullptr, "spool_source_available");
    REQUIRE(has_spoolman != nullptr);
    REQUIRE(has_source != nullptr);
    const int32_t was_spoolman = lv_subject_get_int(has_spoolman);
    const int32_t was_source = lv_subject_get_int(has_source);
    lv_subject_set_int(has_spoolman, 0);

    const auto select_spool_shown = [&](int source) {
        lv_subject_set_int(has_source, source);
        auto backend = fullest_lane_backend();
        AmsContextMenu menu;
        REQUIRE(menu.show_near_widget(test_screen(), /*slot_index=*/2, test_screen(),
                                      /*is_loaded=*/false, backend.get()));
        lv_obj_t* btn = lv_obj_find_by_name(test_screen(), "btn_spoolman");
        REQUIRE(btn != nullptr);
        const bool shown = !lv_obj_is_hidden(btn);
        menu.hide();
        process_lvgl(20);
        return shown;
    };
    const bool with_source = select_spool_shown(1);
    const bool without_source = select_spool_shown(0);
    lv_subject_set_int(has_spoolman, was_spoolman);
    lv_subject_set_int(has_source, was_source);

    CHECK(with_source);
    CHECK_FALSE(without_source);
}

#if HELIX_HAS_PLUGINS
TEST_CASE_METHOD(LVGLUITestFixture,
                 "AmsContextMenu: a lane menu with plugin items at the cap fits without scrolling",
                 "[ui][ams][context_menu][slim][plugin]") {
    // Two plugins with more filament_slot items between them than the cap
    // allows, so the plugin column holds its most.
    helix::plugin::test::TempDir tmp;
    std::string four;
    for (int i = 0; i < 4; ++i)
        four += std::string(i ? "," : "") + R"({"id":"i)" + std::to_string(i) +
                R"(","menu":"filament_slot","label":"Slot action )" + std::to_string(i) +
                R"(","handler":"go"})";
    for (const char* id : {"fit-a", "fit-b"}) {
        std::filesystem::create_directories(tmp.path / id);
        std::ofstream(tmp.path / id / "manifest.json")
            << R"({"id":")" << id << R"(","name":")" << id
            << R"(","version":"1.0.0","menu_items":[)" << four << "]}";
        std::ofstream(tmp.path / id / "main.lua") << R"(helix.ui.on("go", function() end))";
    }
    helix::plugin::test::HostRig rig(
        helix::plugin::test::enabled_all({{"fit-a", {}}, {"fit-b", {}}}));
    rig.host->load_from(tmp.path.string());
    REQUIRE(helix::plugin_menu::any_declared(helix::plugin_menu::MenuKind::FilamentSlot));

    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);
    ScopedSpoolman spoolman;
    for (const auto& [w, h] : kMenuSizes) {
        check_fits(measure_lane_menu(*this, w, h, /*with_plugins=*/true), w, h);
    }
    theme_manager_refresh_layout_constants(lv_display_get_default());
}
#endif // HELIX_HAS_PLUGINS

#if HELIX_HAS_PLUGINS
namespace {

/// One enabled plugin with two filament_slot items, the first long enough to
/// ellipsize in a narrow column.
struct SlotDemoPlugin {
    helix::plugin::test::TempDir tmp;
    std::unique_ptr<helix::plugin::test::HostRig> rig;

    SlotDemoPlugin() {
        std::filesystem::create_directories(tmp.path / "slot-demo");
        std::ofstream(tmp.path / "slot-demo" / "manifest.json")
            << R"({"id":"slot-demo","name":"Slot Demo","version":"1.0.0","menu_items":[
                 {"id":"i","menu":"filament_slot","label":"Inspect this slot","icon":"tune",
                  "handler":"go"},
                 {"id":"t","menu":"filament_slot","label":"Tag slot","handler":"go"}]})";
        std::ofstream(tmp.path / "slot-demo" / "main.lua")
            << R"(helix.ui.on("go", function() end))";
        rig = std::make_unique<helix::plugin::test::HostRig>(
            helix::plugin::test::enabled("slot-demo", {}));
        rig->host->load_from(tmp.path.string());
    }
};

int32_t screen_top(lv_obj_t* obj) {
    REQUIRE(obj != nullptr);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return a.y1;
}

/// The column's visible children that are not its heading, in order.
std::vector<lv_obj_t*> column_rows(lv_obj_t* col) {
    std::vector<lv_obj_t*> rows;
    for (uint32_t i = 0; i < lv_obj_get_child_count(col); ++i) {
        lv_obj_t* child = lv_obj_get_child(col, static_cast<int32_t>(i));
        if (!lv_obj_is_hidden(child) && lv_obj_is_clickable(child)) {
            rows.push_back(child);
        }
    }
    return rows;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "AmsContextMenu: a plugin column wrapped below the others takes the card's width",
                 "[ui][ams][context_menu][slim][plugin]") {
    lv_display_t* disp = lv_display_get_default();
    {
        ScopedResolution res(disp, 320, 480);
        theme_manager_refresh_layout_constants(disp);
        SlotDemoPlugin plugin;
        ScopedSpoolman spoolman;
        auto backend = fullest_lane_backend();
        REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") ==
                LV_RESULT_OK);
        AmsContextMenu menu;
        REQUIRE(menu.show_near_widget(test_screen(), /*slot_index=*/2, test_screen(),
                                      /*is_loaded=*/false, backend.get()));
        lv_obj_t* columns = lv_obj_find_by_name(test_screen(), "menu_columns");
        lv_obj_t* filament = lv_obj_find_by_name(test_screen(), "col_filament");
        lv_obj_t* plugins = lv_obj_find_by_name(test_screen(), "col_plugins");
        REQUIRE(columns);
        REQUIRE(filament);
        REQUIRE(plugins);
        lv_obj_update_layout(lv_obj_get_screen(columns));
        REQUIRE(lv_obj_get_style_flex_flow(columns, LV_PART_MAIN) == LV_FLEX_FLOW_ROW_WRAP);
        REQUIRE(screen_top(plugins) > screen_top(filament));

        CHECK(lv_obj_get_width(plugins) == lv_obj_get_content_width(columns));
        lv_obj_t* label = ui_button_get_label(lv_obj_find_by_name(plugins, "item_button"));
        REQUIRE(label);
        const int32_t need = helix::ui::text_width(
            "Inspect this slot", lv_obj_get_style_text_font(label, LV_PART_MAIN),
            lv_obj_get_style_text_letter_space(label, LV_PART_MAIN));
        CAPTURE(lv_obj_get_width(plugins), lv_obj_get_width(label), need);
        CHECK(lv_obj_get_width(label) >= need);
        // Its text starts beside the icon, as the action rows' do, not centred
        // in the wider row.
        CHECK(lv_obj_get_style_text_align(label, LV_PART_MAIN) == LV_TEXT_ALIGN_LEFT);
        menu.hide();
        process_lvgl(20);
    }
    theme_manager_refresh_layout_constants(disp);
}
#endif // HELIX_HAS_PLUGINS
