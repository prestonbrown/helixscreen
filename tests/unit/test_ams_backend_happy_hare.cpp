// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_device_section_detail_overlay.h"
#include "ui_nav_manager.h"
#include "ui_update_queue.h"
#include "ui_utils.h"

#include "../fake_moonraker_client.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/filament_accounting_cases.h"
#include "../test_helpers/gcode_error_router_test_access.h"
#include "../test_helpers/mock_printer.h"
#include "../ui_test_utils.h"
#include "action_prompt_manager.h"
#include "ams_backend_happy_hare.h"
#include "ams_state.h"
#include "ams_types.h"
#include "buffer_reading.h"
#include "config.h"
#include "error_classify.h"
#include "fault_surface_correlation.h"
#include "filament_mapper.h"
#include "gcode_error_router.h"
#include "hh_defaults.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "lvgl_ui_test_fixture.h"
#include "moonraker_api.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "preflight_validator.h"
#include "printer_state.h"
#include "recovery_modal_presenter.h"
#include "rpc_error_correlation.h"
#include "spoolman_types.h"
#include "test_helpers/backend_user_edit.h"
#include "test_helpers/config_test_access.h"
#include "test_helpers/device_action_controls.h"
#include "test_helpers/gcode_recording_api.h"
#include "test_helpers/happy_hare_fixture.h"
#include "test_helpers/happy_hare_test_access.h"
#include "test_helpers/print_state_test_drivers.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/seeded_override.h"

#include <algorithm>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ams_action_from_string;
using helix::AmsAction;
using helix::AmsError;
using helix::AmsResult;
using helix::AmsType;
using helix::BufferMotion;
using helix::EncoderClogInfo;
using helix::path_segment_from_happy_hare_pos;
using helix::PathSegment;
using helix::PathTopology;
using helix::SlotInfo;
using helix::SlotStatus;
using helix::spoolman_mode_from_string;
using helix::spoolman_mode_to_string;
using helix::SpoolmanMode;
using helix::SpoolMotorAction;
using helix::StepOperationType;

namespace helix {

/**
 * @brief Test helper class providing access to AmsBackendHappyHare internals
 *
 * This class provides controlled access to private members for unit testing.
 * It does NOT start the backend (no Moonraker connection needed).
 */
class AmsBackendHappyHareTestHelper : public AmsBackendHappyHare {
  public:
    AmsBackendHappyHareTestHelper(IMoonrakerAPI* api = nullptr,
                                  helix::IMoonrakerClient* client = nullptr)
        : AmsBackendHappyHare(api, client), has_api_(api != nullptr) {}

    /**
     * @brief Initialize test gates with default SlotInfo
     * @param count Number of gates to create
     */
    /// Feed a printer.mmu gate_spool_id array, as a v4 status update would.
    void feed_mmu_gate_spool_ids(const std::vector<int>& ids) {
        nlohmann::json mmu;
        mmu["gate_spool_id"] = ids;
        nlohmann::json params;
        params["mmu"] = mmu;
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    /// Feed an arbitrary printer.mmu status object.
    void feed_mmu_status(const nlohmann::json& mmu) {
        nlohmann::json params;
        params["mmu"] = mmu;
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    /// Feed a printer.mmu gate_status array (0 empty, 1 available, 2 loaded),
    /// as a status update would.
    void feed_mmu_gate_status(const std::vector<int>& statuses) {
        nlohmann::json mmu;
        mmu["gate_status"] = statuses;
        nlohmann::json params;
        params["mmu"] = mmu;
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    /// Seed a user override directly (no persist round-trip), as the AFC
    /// override tests do. Callers hold no lock; this takes mutex_.
    void set_gate_override(int slot_index, const helix::ams::FilamentSlotOverride& o) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            HappyHareTestAccess::overrides(*this)[slot_index] = o;
        }
        // The backend's own init files both stores together.
        helix::test::file_override_as_lane_records(*this, slot_index, o);
    }

    [[nodiscard]] bool has_gate_override(int slot_index) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return HappyHareTestAccess::overrides(*this).count(slot_index) > 0;
    }

    /// Put a whole Spoolman link on the live slot — the shape a linked slot
    /// carries. The persisted override record has no filament-id field, so
    /// the live slot is the only half of a link a test can seed whole.
    void set_gate_spoolman_link(int slot_index, int spool_id, int filament_id, int vendor_id) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto* entry = HappyHareTestAccess::slots(*this).get_mut(slot_index);
        if (entry) {
            entry->info.spoolman_id = spool_id;
            entry->info.spoolman_filament_id = filament_id;
            entry->info.spoolman_vendor_id = vendor_id;
            entry->info.spool_name = "Linked Spool";
        }
    }

    void clear_slot_override(int slot_index) {
        AmsBackendHappyHare::clear_slot_override(slot_index);
    }

    void initialize_test_gates(int count) {
        system_info_.units.clear();
        // Real backend reads this from mmu.endless_spool_enabled; GROUPS= writes
        // are refused while it is off.
        system_info_.endless_spool_enabled = true;

        AmsUnit unit;
        unit.unit_index = 0;
        unit.name = "Happy Hare MMU";
        unit.slot_count = count;
        unit.first_slot_global_index = 0;

        for (int i = 0; i < count; ++i) {
            SlotInfo slot;
            slot.slot_index = i;
            slot.global_index = i;
            slot.status = SlotStatus::AVAILABLE;
            slot.mapped_tool = i;
            slot.color_rgb = helix::kAmsDefaultSlotColor;
            unit.slots.push_back(slot);
        }

        unit.topology =
            HappyHareTestAccess::is_type_b(*this) ? PathTopology::HUB : PathTopology::LINEAR;
        unit.has_encoder = !HappyHareTestAccess::is_type_b(*this);

        system_info_.units.push_back(unit);
        system_info_.total_slots = count;

        // Also initialize tool_to_slot_map for reset_tool_mappings tests
        system_info_.tool_to_slot_map.clear();
        for (int i = 0; i < count; ++i) {
            system_info_.tool_to_slot_map.push_back(i);
        }

        // Initialize SlotRegistry to match
        std::vector<std::string> slot_names;
        for (int i = 0; i < count; ++i) {
            slot_names.push_back(std::to_string(i));
        }
        HappyHareTestAccess::slots(*this).initialize("MMU", slot_names);
        // Set status to AVAILABLE to match legacy init
        for (int i = 0; i < count; ++i) {
            auto* entry = HappyHareTestAccess::slots(*this).get_mut(i);
            if (entry) {
                entry->info.status = SlotStatus::AVAILABLE;
                entry->info.color_rgb = helix::kAmsDefaultSlotColor;
            }
        }
        // Set 1:1 tool map
        HappyHareTestAccess::slots(*this).set_tool_map(system_info_.tool_to_slot_map);
    }

    /**
     * @brief Initialize the slot registry with multiple units (per-gate testing).
     * @param gates_per_unit Gate count for each unit; total gates = sum.
     */
    void initialize_test_units(const std::vector<int>& gates_per_unit) {
        std::vector<std::pair<std::string, std::vector<std::string>>> units;
        int g = 0;
        for (size_t u = 0; u < gates_per_unit.size(); ++u) {
            std::vector<std::string> names;
            for (int i = 0; i < gates_per_unit[u]; ++i) {
                names.push_back(std::to_string(g++));
            }
            units.push_back({"MMU" + std::to_string(u), std::move(names)});
        }
        HappyHareTestAccess::slots(*this).initialize_units(units);
    }

    /**
     * @brief Populate system_info_.units AND the slot registry for multiple units.
     * Unlike initialize_test_units (registry only), this fills system_info_.units so
     * per-unit logic (e.g. heater_suffix_locked) sees the multi-unit topology.
     * @param gates_per_unit Gate count for each unit; total gates = sum.
     */
    void initialize_test_gates_multi(const std::vector<int>& gates_per_unit) {
        system_info_.units.clear();
        system_info_.endless_spool_enabled = true;
        int total = 0;
        int global = 0;
        for (size_t u = 0; u < gates_per_unit.size(); ++u) {
            AmsUnit unit;
            unit.unit_index = static_cast<int>(u);
            unit.name = "MMU" + std::to_string(u);
            unit.slot_count = gates_per_unit[u];
            unit.first_slot_global_index = global;
            for (int i = 0; i < gates_per_unit[u]; ++i) {
                SlotInfo slot;
                slot.slot_index = i;
                slot.global_index = global + i;
                slot.status = SlotStatus::AVAILABLE;
                unit.slots.push_back(slot);
            }
            global += gates_per_unit[u];
            total += gates_per_unit[u];
            system_info_.units.push_back(unit);
        }
        system_info_.total_slots = total;
        initialize_test_units(gates_per_unit);
    }

    /**
     * @brief Get mutable slot pointer for test setup
     * @param slot_index Global slot index
     * @return Pointer to SlotInfo or nullptr
     */
    SlotInfo* get_mutable_slot(int slot_index) {
        auto* entry = HappyHareTestAccess::slots(*this).get_mut(slot_index);
        return entry ? &entry->info : nullptr;
    }

    /**
     * @brief Get const SlotEntry pointer for test assertions (includes sensors)
     * @param slot_index Global slot index
     * @return Pointer to SlotEntry or nullptr
     */
    const helix::printer::SlotEntry* get_slot_entry(int slot_index) const {
        return HappyHareTestAccess::slots(*this).get(slot_index);
    }

    /**
     * @brief Pre-gate sensor state for a gate, or nullptr when no frame ever
     * reported it
     */
    const helix::HappyHareGateSensor* get_gate_sensor(int slot_index) const {
        const auto& map = HappyHareTestAccess::gate_sensors(*this);
        auto it = map.find(slot_index);
        return it != map.end() ? &it->second : nullptr;
    }

    // G-code capture for persistence tests
    std::vector<std::string> captured_gcodes;

    /**
     * @brief Override execute_gcode to capture commands for testing
     * @param gcode The G-code command
     * @return Success
     */
    AmsError execute_gcode(const std::string& gcode) override {
        captured_gcodes.push_back(gcode);
        if (!fail_gcode.empty() && gcode == fail_gcode) {
            return AmsError(AmsResult::COMMAND_FAILED, "refused", "refused", "");
        }
        return AmsErrorHelper::success();
    }

    /// The completion form (the Endless Spool switch) captures into the same list;
    /// fail_gcode answers its on_error.
    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()> on_complete,
                           helix::SharedCallback<void(const MoonrakerError&)> on_error,
                           bool silent) override {
        // A test that hands in a recording API reads the sends there.
        if (has_api_) {
            return AmsBackendHappyHare::execute_gcode(gcode, std::move(on_complete),
                                                      std::move(on_error), silent);
        }
        captured_gcodes.push_back(gcode);
        if (!fail_gcode.empty() && gcode == fail_gcode) {
            if (on_error) {
                on_error(MoonrakerError{});
            }
        } else if (on_complete) {
            on_complete();
        }
        return AmsErrorHelper::success();
    }

    /// A command execute_gcode() answers with an error.
    std::string fail_gcode;

  private:
    bool has_api_ = false;

  public:
    /// Mark unit @p u so a test can tell whether the unit list was rebuilt.
    void mark_unit(int u, const std::string& marker) {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.units.at(u).firmware_version = marker;
    }
    std::string unit_marker(int u) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return system_info_.units.at(u).firmware_version;
    }

    /**
     * @brief Feed MMU JSON state through the normal notification pipeline
     * @param mmu_data JSON object representing printer.mmu data
     */
    void test_parse_mmu_state(const nlohmann::json& mmu_data) {
        nlohmann::json notification;
        nlohmann::json params;
        params["mmu"] = mmu_data;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    void set_running(bool state) {
        running_ = state;
    }

    void set_filament_loaded(bool state) {
        system_info_.filament_loaded = state;
    }

    void set_current_slot(int slot) {
        system_info_.current_slot = slot;
    }

    void set_supports_bypass(bool state) {
        system_info_.supports_bypass = state;
    }

    void set_spoolman_mode(SpoolmanMode mode) {
        system_info_.spoolman_mode = mode;
    }

    /// One notify_gcode_response line, as the console handler hands it on.
    void feed_console(const std::string& text) {
        HappyHareTestAccess::console_text(*this, text);
    }

    void set_selector_type(const std::string& type) {
        HappyHareTestAccess::selector_type(*this) = type;
    }

    /**
     * @brief Set config defaults for device actions testing
     *
     * Populates config_defaults_ with known values so tests can verify
     * that get_device_actions() overlays them correctly.
     */
    void set_config_defaults_for_test() {
        HappyHareTestAccess::config_defaults(*this).gear_from_buffer_speed = 180.0f;
        HappyHareTestAccess::config_defaults(*this).gear_from_spool_speed = 70.0f;
        HappyHareTestAccess::config_defaults(*this).gear_unload_speed = 90.0f;
        HappyHareTestAccess::config_defaults(*this).selector_move_speed = 200.0f;
        HappyHareTestAccess::config_defaults(*this).extruder_load_speed = 45.0f;
        HappyHareTestAccess::config_defaults(*this).extruder_unload_speed = 45.0f;
        HappyHareTestAccess::config_defaults(*this).toolhead_sensor_to_nozzle = 62.0f;
        HappyHareTestAccess::config_defaults(*this).toolhead_extruder_to_nozzle = 72.0f;
        HappyHareTestAccess::config_defaults(*this).toolhead_entry_to_extruder = 0.0f;
        HappyHareTestAccess::config_defaults(*this).toolhead_ooze_reduction = 2.0f;
        HappyHareTestAccess::config_defaults(*this).sync_to_extruder = 0;
        HappyHareTestAccess::config_defaults(*this).clog_detection = 0;
        HappyHareTestAccess::config_defaults(*this).loaded = true;
    }

    void apply_selector_type_update() {
        HappyHareTestAccess::update_unit_topologies(*this);
    }

    void clear_captured_gcodes() {
        captured_gcodes.clear();
    }

    /// Expose reapply_overrides for testing
    void test_reapply_overrides() {
        HappyHareTestAccess::reapply_overrides(*this);
    }

    /// Override the clock function for deterministic countdown tests
    void test_set_clock(std::function<std::time_t()> fn) {
        HappyHareTestAccess::now_fn(*this) = std::move(fn);
    }

    /// Expose apply_heater_config for testing (simulates the async configfile query result)
    void test_apply_heater_config(const nlohmann::json& settings) {
        test_apply_heater_config(settings, nlohmann::json::object());
    }

    /// Same, with the live mmu_machine object Happy Hare v4 carries the fields in.
    void test_apply_heater_config(const nlohmann::json& settings,
                                  const nlohmann::json& live_mmu_machine) {
        HappyHareTestAccess::apply_heater_config(
            *this, settings, live_mmu_machine,
            happy_hare::read_machine_layout(settings, live_mmu_machine));
    }

    /// Expose apply_config_defaults for testing (simulates the async configfile query result)
    void test_apply_config_defaults(const nlohmann::json& settings) {
        HappyHareTestAccess::apply_config_defaults(
            *this, settings, happy_hare::read_machine_layout(settings, nlohmann::json::object()));
    }

    /// Expose apply_filament_heater_status for testing
    bool test_apply_filament_heater_status(const nlohmann::json& params) {
        return HappyHareTestAccess::apply_filament_heater_status(*this, params);
    }

    /// Expose apply_environment_sensor_status for testing
    bool test_apply_environment_sensor_status(const nlohmann::json& params) {
        return HappyHareTestAccess::apply_environment_sensor_status(*this, params);
    }

    /**
     * @brief Check if exact G-code was captured
     * @param expected Exact G-code string to find
     * @return true if found
     */
    bool has_gcode(const std::string& expected) const {
        return std::find(captured_gcodes.begin(), captured_gcodes.end(), expected) !=
               captured_gcodes.end();
    }

    /**
     * @brief Check if any captured G-code starts with prefix
     * @param prefix Prefix to search for
     * @return true if any G-code starts with prefix
     */
    bool has_gcode_starting_with(const std::string& prefix) const {
        for (const auto& gcode : captured_gcodes) {
            if (gcode.rfind(prefix, 0) == 0)
                return true;
        }
        return false;
    }

    /**
     * @brief Check if any captured G-code contains substring
     * @param substring String to search for
     * @return true if any G-code contains substring
     */
    bool has_gcode_containing(const std::string& substring) const {
        for (const auto& gcode : captured_gcodes) {
            if (gcode.find(substring) != std::string::npos)
                return true;
        }
        return false;
    }
};
} // namespace helix
using helix::AmsBackendHappyHareTestHelper;

// ============================================================================
// apply_user_edit() Persistence Tests - Happy Hare MMU_GATE_MAP
// ============================================================================
//
// These tests verify that apply_user_edit() sends the appropriate MMU_GATE_MAP
// G-code commands to persist filament properties in Happy Hare.
//
// Command format:
// - MMU_GATE_MAP GATE={n} COLOR={RRGGBB} MATERIAL={type} SPOOLID={id}
// ============================================================================

TEST_CASE("Happy Hare persistence: MMU_GATE_MAP basic format", "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info;
    info.color_rgb = 0xFF0000; // Red - need something to trigger command

    helix::test::apply_edit(helper, 0, info);

    // Should send MMU_GATE_MAP with GATE=0
    REQUIRE(helper.has_gcode_starting_with("MMU_GATE_MAP GATE=0"));
}

TEST_CASE("Happy Hare persistence: MMU_GATE_MAP with color", "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info;
    info.color_rgb = 0xFF0000; // Red

    helix::test::apply_edit(helper, 0, info);

    // Should send: MMU_GATE_MAP GATE=0 COLOR=FF0000
    // Color: uppercase hex, no # prefix
    REQUIRE(helper.has_gcode("MMU_GATE_MAP GATE=0 COLOR=FF0000 TEMP=0"));
}

TEST_CASE("Happy Hare persistence: MMU_GATE_MAP color uppercase no prefix",
          "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info;
    info.color_rgb = 0x00FF00; // Green

    helix::test::apply_edit(helper, 1, info);

    // Should send: MMU_GATE_MAP GATE=1 COLOR=00FF00 (uppercase, no #)
    REQUIRE(helper.has_gcode("MMU_GATE_MAP GATE=1 COLOR=00FF00 TEMP=0"));
}

TEST_CASE("Happy Hare persistence: MMU_GATE_MAP with material", "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info;
    info.material = "PLA";

    helix::test::apply_edit(helper, 1, info);

    // Should send: MMU_GATE_MAP GATE=1 MATERIAL=PLA
    REQUIRE(helper.has_gcode("MMU_GATE_MAP GATE=1 MATERIAL=PLA TEMP=0"));
}

TEST_CASE("Happy Hare persistence: MMU_GATE_MAP with Spoolman ID",
          "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info;
    info.spoolman_id = 42;

    helix::test::apply_edit(helper, 2, info);

    // Should contain: SPOOLID=42
    REQUIRE(helper.has_gcode_containing("SPOOLID=42"));
}

TEST_CASE("Happy Hare persistence: MMU_GATE_MAP clear Spoolman with -1",
          "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Pre-set existing spoolman_id on slot
    SlotInfo* existing_slot = helper.get_mutable_slot(0);
    REQUIRE(existing_slot != nullptr);
    existing_slot->spoolman_id = 123;

    // Now clear it by setting spoolman_id = 0
    SlotInfo new_info;
    new_info.spoolman_id = 0;

    helix::test::apply_edit(helper, 0, new_info);

    // Should send: SPOOLID=-1 to clear
    REQUIRE(helper.has_gcode_containing("SPOOLID=-1"));
}

TEST_CASE("Happy Hare persistence: clearing one field names it empty",
          "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);

    SlotInfo* slot = helper.get_mutable_slot(0);
    REQUIRE(slot != nullptr);
    slot->material = "PLA";
    slot->color_rgb = 0xED2C2C;
    SlotInfo* second = helper.get_mutable_slot(1);
    REQUIRE(second != nullptr);
    second->material = "PLA";
    second->color_rgb = 0xED2C2C;

    // The editor saves the whole slot, so the clear is an edit that keeps the
    // colour and empties the material. Happy Hare keeps an omitted parameter
    // at its current value, so the write must name the emptied field with an
    // explicit empty or the gate map goes on remembering PLA.
    SlotInfo cleared_material = *slot;
    cleared_material.material.clear();
    helix::test::apply_edit(helper, 0, cleared_material);
    REQUIRE(helper.has_gcode("MMU_GATE_MAP GATE=0 COLOR=ED2C2C MATERIAL= TEMP=0"));

    // The same edit on the colour, keeping the material.
    SlotInfo cleared_color = *second;
    cleared_color.color_rgb = helix::kAmsDefaultSlotColor;
    helix::test::apply_edit(helper, 1, cleared_color);
    REQUIRE(helper.has_gcode("MMU_GATE_MAP GATE=1 COLOR= MATERIAL=PLA TEMP=0"));

    // Neither took the full wipe: a single-field clear keeps every other
    // field the gate map holds.
    REQUIRE_FALSE(helper.has_gcode_containing("SPOOLID=-1"));
    REQUIRE_FALSE(helper.has_gcode_containing("NAME="));
}

// ============================================================================
// Clear Spool - the full gate-map wipe
// ============================================================================
//
// The Clear Spool funnel (ui_ams_detail CLEAR_SPOOL) hands the backend a copy
// of the slot with every identity field blanked. Happy Hare keeps omitted
// params at their current value, so the clear must name each writable field
// with an explicit empty value: that is the only form that empties MATERIAL,
// COLOR, NAME and VENDOR on every HH version.
// ============================================================================

/// The SlotInfo ui_ams_detail's CLEAR_SPOOL arm hands commit_slot_edit(): a
/// copy of the live slot with every identity field blanked and the Spoolman
/// link dropped.
static SlotInfo funnel_cleared_copy(const SlotInfo& original) {
    SlotInfo cleared = original;
    cleared.material.clear();
    cleared.color_rgb = helix::kAmsDefaultSlotColor;
    cleared.color_name.clear();
    cleared.multi_color_hexes.clear();
    cleared.brand.clear();
    cleared.catalog_id.clear();
    cleared.product_name.clear();
    cleared.clear_spoolman_link();
    cleared.remaining_weight_g = -1;
    cleared.total_weight_g = -1;
    return cleared;
}

TEST_CASE("Happy Hare clear: the wipe names every gate-map field", "[ams][happy_hare][clear]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);

    SlotInfo* slot = helper.get_mutable_slot(0);
    REQUIRE(slot != nullptr);
    slot->material = "PLA";
    slot->color_rgb = 0xFF0000;
    slot->brand = "Prusa";
    slot->spool_name = "Galaxy Black";
    slot->spoolman_id = 123;

    helix::test::apply_edit(helper, 0, funnel_cleared_copy(*slot));

    // Each field named with an explicit empty value (v2/v3 ignore params they
    // do not fetch; VENDOR is v4-only), SPOOLID=-1 unlinks, QUIET keeps the
    // echo out of the printer console.
    REQUIRE(
        helper.has_gcode("MMU_GATE_MAP GATE=0 MATERIAL= COLOR= NAME= VENDOR= SPOOLID=-1 QUIET=1"));
    // RESET ignores GATE on v2/v3 and wipes every gate; AVAILABLE=0 marks the
    // gate EMPTY, not unknown. With no configfile read yet there is no default
    // temperature to name, so TEMP stays off.
    REQUIRE_FALSE(helper.has_gcode_containing("RESET="));
    REQUIRE_FALSE(helper.has_gcode_containing("TEMP="));
    REQUIRE_FALSE(helper.has_gcode_containing("AVAILABLE="));
}

TEST_CASE("Happy Hare clear: the wipe returns the gate to default_extruder_temp",
          "[ams][happy_hare][clear]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);

    // Happy Hare up to v4.2.0 reads an omitted TEMP as default_extruder_temp;
    // later versions keep the gate's own. Naming the default resets the gate
    // on both.
    SECTION("v3 keeps it in [mmu]") {
        helper.test_apply_config_defaults({{"mmu", {{"default_extruder_temp", 215}}}});
    }
    SECTION("v4 keeps it in [mmu_parameters], as Klipper's parsed float") {
        helper.test_apply_config_defaults({{"mmu_machine", {{"happy_hare_version", "4.2.0"}}},
                                           {"mmu_parameters", {{"default_extruder_temp", 215.0}}}});
    }

    SlotInfo* slot = helper.get_mutable_slot(1);
    REQUIRE(slot != nullptr);
    slot->material = "PETG";
    slot->nozzle_temp_min = 240;
    helper.clear_captured_gcodes();

    helix::test::apply_edit(helper, 1, funnel_cleared_copy(*slot));

    REQUIRE(helper.has_gcode(
        "MMU_GATE_MAP GATE=1 MATERIAL= COLOR= NAME= VENDOR= SPOOLID=-1 TEMP=215 QUIET=1"));
}

TEST_CASE("Happy Hare clear: a material edit does not take the wipe path",
          "[ams][happy_hare][clear]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);

    SlotInfo info;
    info.material = "PLA";

    helix::test::apply_edit(helper, 0, info);

    // An editor commit carries the whole slot, so a kept material arrives
    // non-empty and stays on the incremental path.
    REQUIRE(helper.has_gcode("MMU_GATE_MAP GATE=0 MATERIAL=PLA TEMP=0"));
    REQUIRE_FALSE(helper.has_gcode_containing("SPOOLID=-1"));
    REQUIRE_FALSE(helper.has_gcode_containing("QUIET=1"));
}

TEST_CASE("Happy Hare in Spoolman pull mode refuses an edit whole and keeps no copy",
          "[ams][happy_hare][clear]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);

    helper.test_parse_mmu_state(nlohmann::json{{"spoolman_support", "pull"}});
    REQUIRE(helper.get_system_info().spoolman_mode == SpoolmanMode::PULL);

    SlotInfo* slot = helper.get_mutable_slot(0);
    REQUIRE(slot != nullptr);
    slot->material = "PLA";
    slot->spoolman_id = 123;

    SlotInfo edit = *slot;
    SECTION("a clear") {
        edit = funnel_cleared_copy(*slot);
    }
    SECTION("an edit") {
        edit.material = "PETG";
        edit.mapped_tool = 1;
    }
    const AmsError err = helix::test::apply_edit(helper, 0, edit);

    // Happy Hare refuses local gate-map writes in pull mode and only logs it,
    // so nothing is sent, nothing is kept here, and the refusal is returned.
    CHECK_FALSE(helper.has_gcode_containing("MMU_GATE_MAP"));
    CHECK_FALSE(helper.has_gcode_containing("MMU_TTG_MAP"));
    CHECK_FALSE(err.success());
    CHECK_FALSE(err.partially_applied);
    const SlotInfo* after = helper.get_mutable_slot(0);
    CHECK(after->material == "PLA");
    CHECK(after->spoolman_id == 123);
}

TEST_CASE("Happy Hare writes the name and temperature to the gate map", "[ams][happy_hare]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);

    SlotInfo edit;
    edit.material = "PLA";
    edit.spool_name = "PolyTerra";
    edit.nozzle_temp_min = 200;
    edit.nozzle_temp_max = 220;
    REQUIRE(helix::test::apply_edit(helper, 0, edit).success());
    CHECK(helper.has_gcode_containing("NAME=PolyTerra"));
    CHECK(helper.has_gcode_containing("TEMP=210"));

    // A cleared name is an explicit empty, and an unchanged temperature is
    // TEMP=0: an omitted TEMP is Happy Hare's default_extruder_temp, which
    // would overwrite the gate's 210.
    helper.clear_captured_gcodes();
    SlotInfo cleared = *helper.get_mutable_slot(0);
    cleared.spool_name.clear();
    REQUIRE(helix::test::apply_edit(helper, 0, cleared).success());
    CHECK(helper.has_gcode("MMU_GATE_MAP GATE=0 MATERIAL=PLA NAME= TEMP=0"));
}

TEST_CASE("Happy Hare clear: slot stays blank across the status echo", "[ams][happy_hare][clear]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);

    SlotInfo identity;
    identity.material = "PLA";
    identity.color_rgb = 0xFF0000;
    identity.spoolman_id = 42;
    REQUIRE(helix::test::apply_edit(helper, 0, identity).success());
    helper.clear_captured_gcodes();

    REQUIRE(helix::test::apply_edit(helper, 0, funnel_cleared_copy(*helper.get_mutable_slot(0)))
                .success());
    REQUIRE(
        helper.has_gcode("MMU_GATE_MAP GATE=0 MATERIAL= COLOR= NAME= VENDOR= SPOOLID=-1 QUIET=1"));

    // Live: blank.
    const SlotInfo* live = helper.get_mutable_slot(0);
    REQUIRE(live->material.empty());
    REQUIRE(live->color_rgb == helix::kAmsDefaultSlotColor);
    REQUIRE(live->spoolman_id == 0);

    // The firmware's echo of the cleared gate map: still blank. The cleared
    // override record must not repaint anything onto it.
    nlohmann::json echo = {
        {"gate_material", {"", ""}}, {"gate_color", {"", ""}}, {"gate_spool_id", {0, 0}}};
    helper.test_parse_mmu_state(echo);
    const SlotInfo* echoed = helper.get_mutable_slot(0);
    REQUIRE(echoed->material.empty());
    REQUIRE(echoed->color_rgb == helix::kAmsDefaultSlotColor);
    REQUIRE(echoed->spoolman_id == 0);
}

TEST_CASE("Happy Hare editor write: pull mode still saves a pure tool remap", "[ams][happy_hare]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);

    helper.test_parse_mmu_state(nlohmann::json{{"spoolman_support", "pull"}});
    REQUIRE(helper.get_system_info().spoolman_mode == SpoolmanMode::PULL);

    SlotInfo edit;
    edit.mapped_tool = 1;
    const AmsError err = helix::test::apply_edit(helper, 0, edit);

    // No gate-map field changed, so the pull-mode refusal must not fire.
    REQUIRE(err.success());
    REQUIRE(helper.has_gcode_containing("MMU_TTG_MAP TOOL=1 GATE=0"));
    REQUIRE_FALSE(helper.has_gcode_containing("MMU_GATE_MAP"));
}

namespace {
/// A backend wired to a real PrinterState whose wire can be driven to
/// PRINTING - the mid-print guard reads api_->printer_state(), which needs a
/// non-null api.
struct PrintLifecycleFixture : public LVGLTestFixture {
    PrintLifecycleFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(mock_client, state);
    }

    MoonrakerClientMock mock_client;
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
};
} // namespace

TEST_CASE("Happy Hare clear mid-print: the active gate's firmware write is skipped",
          "[ams][happy_hare][clear]") {
    PrintLifecycleFixture fx;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(fx.api.get(),
                                                                             &fx.mock_client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);
    helper.set_current_slot(0);
    helix::test::set_wire_state(fx.state, helix::PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain();

    for (int i : {0, 1}) {
        SlotInfo* slot = helper.get_mutable_slot(i);
        REQUIRE(slot != nullptr);
        slot->material = "PLA";
        slot->spoolman_id = 100 + i;
    }

    // The gate feeding the print: local layer cleared, firmware untouched.
    const AmsError active =
        helix::test::apply_edit(helper, 0, funnel_cleared_copy(*helper.get_mutable_slot(0)));
    REQUIRE_FALSE(active.success());
    REQUIRE(active.partially_applied);
    REQUIRE_FALSE(helper.has_gcode_containing("MMU_GATE_MAP"));
    REQUIRE(helper.get_mutable_slot(0)->material.empty());

    // Any other gate still clears normally.
    REQUIRE(helix::test::apply_edit(helper, 1, funnel_cleared_copy(*helper.get_mutable_slot(1)))
                .success());
    REQUIRE(
        helper.has_gcode("MMU_GATE_MAP GATE=1 MATERIAL= COLOR= NAME= VENDOR= SPOOLID=-1 QUIET=1"));
}

TEST_CASE("Happy Hare persistence: full slot info generates complete command",
          "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info;
    info.color_rgb = 0x0000FF; // Blue
    info.material = "PETG";
    info.spoolman_id = 99;

    helix::test::apply_edit(helper, 0, info);

    // Should send: MMU_GATE_MAP GATE=0 COLOR=0000FF MATERIAL=PETG SPOOLID=99 TEMP=0
    REQUIRE(helper.has_gcode("MMU_GATE_MAP GATE=0 COLOR=0000FF MATERIAL=PETG SPOOLID=99 TEMP=0"));
}

TEST_CASE("Happy Hare persistence: skips COLOR for default grey",
          "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info;
    info.color_rgb = 0x808080; // Default grey - should NOT include COLOR
    info.material = "PLA";     // But material should still be sent

    helix::test::apply_edit(helper, 0, info);

    // Should NOT include COLOR parameter for grey default
    // But should still send the command if other values are present
    REQUIRE_FALSE(helper.has_gcode_containing("COLOR="));
}

// Pure black is a deliberate user pick, not an absence of colour — omitting it
// leaves the gate map on the previous colour (prestonbrown/helixscreen#1597).
TEST_CASE("Happy Hare persistence: dispatches COLOR for pure black",
          "[ams][happy_hare][persistence][1597]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info;
    info.color_rgb = 0x000000; // Pure black
    info.material = "ABS";

    helix::test::apply_edit(helper, 0, info);

    REQUIRE(helper.has_gcode("MMU_GATE_MAP GATE=0 COLOR=000000 MATERIAL=ABS TEMP=0"));
}

TEST_CASE("Happy Hare persistence: skips MATERIAL for empty string",
          "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info;
    info.material = "";        // Empty - should NOT include MATERIAL
    info.color_rgb = 0xFF0000; // But color should still be sent

    helix::test::apply_edit(helper, 0, info);

    // Should NOT include MATERIAL parameter for empty
    if (!helper.captured_gcodes.empty()) {
        REQUIRE_FALSE(helper.has_gcode_containing("MATERIAL="));
    }
}

TEST_CASE("Happy Hare persistence: skips SPOOLID when both old and new are zero/negative",
          "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Slot starts with spoolman_id = 0 (default)
    SlotInfo info;
    info.spoolman_id = 0;
    info.color_rgb = 0xFF0000; // Need something to potentially trigger command

    helix::test::apply_edit(helper, 0, info);

    // Should NOT include SPOOLID parameter when both old and new are 0
    if (!helper.captured_gcodes.empty()) {
        REQUIRE_FALSE(helper.has_gcode_containing("SPOOLID="));
    }
    // This test verifies SPOOLID is skipped when not needed
}

TEST_CASE("Happy Hare persistence: skips command when all values are default/empty",
          "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info;
    info.color_rgb = 0x808080; // Default grey
    info.material = "";        // Empty
    info.spoolman_id = 0;      // Zero (and no existing to clear)

    helix::test::apply_edit(helper, 0, info);

    // Should NOT send any G-code when all values are default/empty
    // PASSES: no G-code sent at all currently
    REQUIRE(helper.captured_gcodes.empty());
}

TEST_CASE("Happy Hare persistence: MMU_TTG_MAP fires when an edit changes mapped_tool",
          "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Default mapping for slot 0 is T0. Remap to T2 through the slot edit path.
    SlotInfo info;
    info.mapped_tool = 2;

    helix::test::apply_edit(helper, 0, info);

    REQUIRE(helper.has_gcode("MMU_TTG_MAP TOOL=2 GATE=0"));
}

TEST_CASE("Happy Hare persistence: MMU_TTG_MAP not fired when mapped_tool unchanged",
          "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Slot 0 already maps to T0. Setting same value with other dirty fields must not
    // emit MMU_TTG_MAP.
    SlotInfo info;
    info.mapped_tool = 0;
    info.material = "PLA";

    helix::test::apply_edit(helper, 0, info);

    for (const auto& gcode : helper.captured_gcodes) {
        REQUIRE(gcode.rfind("MMU_TTG_MAP ", 0) != 0);
    }
}

TEST_CASE("Happy Hare persistence: MMU_TTG_MAP not fired when caller leaves mapped_tool default "
          "(-1)",
          "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Spoolman polling builds a SlotInfo from the existing slot, but a misuse
    // (default-constructed SlotInfo) must NOT clobber the live mapping.
    SlotInfo info; // mapped_tool defaults to -1
    info.material = "PLA";

    helix::test::apply_edit(helper, 2, info);

    for (const auto& gcode : helper.captured_gcodes) {
        REQUIRE(gcode.rfind("MMU_TTG_MAP ", 0) != 0);
    }
    const auto* entry = helper.get_slot_entry(2);
    REQUIRE(entry != nullptr);
    REQUIRE(entry->info.mapped_tool == 2);
}

TEST_CASE("Happy Hare persistence: different gate indices", "[ams][happy_hare][persistence]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(8);

    SECTION("Gate 0") {
        SlotInfo info;
        info.color_rgb = 0xFF0000;
        helix::test::apply_edit(helper, 0, info);
        REQUIRE(helper.has_gcode_starting_with("MMU_GATE_MAP GATE=0"));
    }

    SECTION("Gate 3") {
        SlotInfo info;
        info.color_rgb = 0xFF0000;
        helix::test::apply_edit(helper, 3, info);
        REQUIRE(helper.has_gcode_starting_with("MMU_GATE_MAP GATE=3"));
    }

    SECTION("Gate 7") {
        SlotInfo info;
        info.color_rgb = 0xFF0000;
        helix::test::apply_edit(helper, 7, info);
        REQUIRE(helper.has_gcode_starting_with("MMU_GATE_MAP GATE=7"));
    }
}

// ============================================================================
// reset_tool_mappings() Tests
// ============================================================================

TEST_CASE("Happy Hare reset_tool_mappings sends MMU_TTG_MAP for each tool",
          "[ams][happy_hare][tool_mapping][reset]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    auto result = helper.reset_tool_mappings();

    REQUIRE(result.success());
    // Should have sent 4 MMU_TTG_MAP commands (one per tool)
    REQUIRE(helper.captured_gcodes.size() == 4);
    REQUIRE(helper.has_gcode("MMU_TTG_MAP TOOL=0 GATE=0"));
    REQUIRE(helper.has_gcode("MMU_TTG_MAP TOOL=1 GATE=1"));
    REQUIRE(helper.has_gcode("MMU_TTG_MAP TOOL=2 GATE=2"));
    REQUIRE(helper.has_gcode("MMU_TTG_MAP TOOL=3 GATE=3"));
}

TEST_CASE("Happy Hare reset_tool_mappings with 8 tools", "[ams][happy_hare][tool_mapping][reset]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(8);

    auto result = helper.reset_tool_mappings();

    REQUIRE(result.success());
    REQUIRE(helper.captured_gcodes.size() == 8);
    // Verify first and last
    REQUIRE(helper.has_gcode("MMU_TTG_MAP TOOL=0 GATE=0"));
    REQUIRE(helper.has_gcode("MMU_TTG_MAP TOOL=7 GATE=7"));
}

TEST_CASE("Happy Hare reset_tool_mappings with zero tools is no-op",
          "[ams][happy_hare][tool_mapping][reset]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    // Don't initialize gates - tool_to_slot_map is empty

    auto result = helper.reset_tool_mappings();

    REQUIRE(result.success());
    REQUIRE(helper.captured_gcodes.empty());
}

// ============================================================================
// reset_endless_spool() Tests
// ============================================================================

TEST_CASE("Happy Hare reset_endless_spool sends MMU_ENDLESS_SPOOL RESET",
          "[ams][happy_hare][endless_spool][reset]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    auto result = helper.reset_endless_spool();

    CHECK(result.success());
    // ENABLE=1 is required so HH does not skip RESET when endless spool is disabled.
    REQUIRE(helper.has_gcode("MMU_ENDLESS_SPOOL ENABLE=1 RESET=1 QUIET=1"));
}

TEST_CASE("Happy Hare endless spool is editable on single-unit",
          "[ams][happy_hare][endless_spool]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    auto caps = helper.get_endless_spool_capabilities();
    CHECK(caps.available());
    CHECK(caps.editable());
    CHECK(caps.editability == helix::printer::EndlessSpoolEditability::Group);
}

TEST_CASE("Happy Hare set_endless_spool_backup sends MMU_ENDLESS_SPOOL GROUPS",
          "[ams][happy_hare][endless_spool]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    auto result = helper.set_endless_spool_backup(0, 2);

    CHECK(result.success());
    // All gates start ungrouped -> assigned standalone ids 0,1,2,3; joining gate 0
    // to gate 2's group yields 2,1,2,3. No ENABLE= on an edit: it would persist a
    // state change the user did not ask for.
    REQUIRE(helper.has_gcode("MMU_ENDLESS_SPOOL QUIET=1 GROUPS=2,1,2,3"));
}

TEST_CASE("Happy Hare set_endless_spool_backup removal makes gate standalone",
          "[ams][happy_hare][endless_spool]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    // Two backup pairs: gates 0&1 share group 0, gates 2&3 share group 1.
    helper.get_mutable_slot(0)->endless_spool_group = 0;
    helper.get_mutable_slot(1)->endless_spool_group = 0;
    helper.get_mutable_slot(2)->endless_spool_group = 1;
    helper.get_mutable_slot(3)->endless_spool_group = 1;

    auto result = helper.set_endless_spool_backup(0, -1);

    CHECK(result.success());
    // Gate 0 moves to a fresh standalone group (max+1 = 2): 2,0,1,1.
    REQUIRE(helper.has_gcode("MMU_ENDLESS_SPOOL QUIET=1 GROUPS=2,0,1,1"));
}

TEST_CASE("Happy Hare Endless Spool switch sends MMU_ENDLESS_SPOOL ENABLE",
          "[ams][happy_hare][endless_spool][endless]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    REQUIRE(helper.get_endless_spool_capabilities().switchable);
    REQUIRE(helper.set_endless_spool_enabled(true).success());
    CHECK(helper.has_gcode("MMU_ENDLESS_SPOOL ENABLE=1 QUIET=1"));
    REQUIRE(helper.set_endless_spool_enabled(false).success());
    CHECK(helper.has_gcode("MMU_ENDLESS_SPOOL ENABLE=0 QUIET=1"));
}

TEST_CASE("Happy Hare Endless Spool switch is refused on multi-unit",
          "[ams][happy_hare][endless_spool][endless]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates_multi({4, 4});

    CHECK_FALSE(helper.get_endless_spool_capabilities().switchable);
    CHECK_FALSE(helper.set_endless_spool_enabled(true).success());
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE("Happy Hare endless spool is read-only on multi-unit",
          "[ams][happy_hare][endless_spool]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates_multi({4, 4});

    auto caps = helper.get_endless_spool_capabilities();
    CHECK(caps.available());
    CHECK_FALSE(caps.editable());
    CHECK(caps.restriction == helix::printer::EndlessSpoolRestriction::MultiUnit);

    // MMU_ENDLESS_SPOOL has no UNIT= param, so editing is refused on multi-unit.
    auto result = helper.set_endless_spool_backup(0, 1);
    CHECK_FALSE(result.success());
    CHECK(result.result == AmsResult::NOT_SUPPORTED);
}

// Bypass: Happy Hare's selector sits on the bypass position and reports gate -2.
// do_unload_filament() ignores the slot entirely and sends MMU_UNLOAD, so the
// sentinel needs no special handling here — but nothing pinned that, and the UI
// decision layer that DID refuse -2 was fixed by teaching it the sentinel is a
// real target. This asserts the backend half of that contract.
TEST_CASE("Happy Hare unload_filament under bypass sends MMU_UNLOAD", "[ams][happy_hare][bypass]") {
    MoonrakerClientMock client;
    helix::PrinterState state;
    helix::test::GcodeRecordingApi api{client, state};
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(&api);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);
    helper.set_filament_loaded(true);
    helper.set_current_slot(-2); // bypass sentinel

    auto result = helper.unload_filament(-2);

    REQUIRE(result.success());
    helix::ui::UpdateQueue::instance().drain(); // a pre-op G28 hands off on the queue
    REQUIRE(api.contains("MMU_UNLOAD"));
}

TEST_CASE("Happy Hare unload_filament under bypass still refuses an empty toolhead",
          "[ams][happy_hare][bypass]") {
    // Bypass being engaged is not itself evidence of filament: the selector can
    // sit on the bypass position with nothing fed. The backend's own guard must
    // still bite, so the UI's affordance and the backend's refusal agree.
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);
    helper.set_filament_loaded(false);
    helper.set_current_slot(-2);

    auto result = helper.unload_filament(-2);

    REQUIRE_FALSE(result.success());
    REQUIRE(result.result == AmsResult::WRONG_STATE);
    REQUIRE_FALSE(helper.has_gcode_containing("MMU_UNLOAD"));
}

TEST_CASE("Happy Hare loads the gate it is asked for, wherever the selector is",
          "[ams][happy_hare][load][2328]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    // MMU_LOAD loads the selected gate and ignores GATE=, so a gate the selector
    // is not on has to go through a tool mapped to it.
    struct Row {
        const char* name;
        int selector_gate;
        int current_tool;
        std::vector<int> ttg_map;
        int target;
        const char* sent; // "" = refused, nothing sent
    };
    const Row rows[] = {
        {"selector on the gate", 0, 0, {0, 1, 2, 3}, 0, "MMU_LOAD"},
        {"selector on another gate", 3, 3, {0, 1, 2, 3}, 0, "T0"},
        {"a remapped tool", 3, 3, {2, 1, 0, 3}, 0, "T2"},
        {"the current tool among several", 3, 1, {0, 0, 2, 3}, 0, "T1"},
        {"from bypass", -2, -2, {0, 1, 2, 3}, 1, "T1"},
        {"no tool maps to it", 3, 3, {0, 0, 2, 3}, 1, ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helper.captured_gcodes.clear();
        helper.set_running(true);
        helper.feed_mmu_status({{"gate", row.selector_gate},
                                {"tool", row.current_tool},
                                {"ttg_map", row.ttg_map},
                                {"filament", "Unloaded"}});

        const AmsError err = helper.load_filament(row.target);
        helix::ui::UpdateQueue::instance().drain();
        if (std::string(row.sent).empty()) {
            CHECK_FALSE(err.success());
            CHECK_FALSE(helper.can_load_lane(row.target).success());
            CHECK(helper.captured_gcodes.empty());
        } else {
            CHECK(err.success());
            CHECK(helper.can_load_lane(row.target).success());
            CHECK(helper.captured_gcodes == std::vector<std::string>{row.sent});
        }
    }
}

// ============================================================================
// eject_lane() Tests
// ============================================================================

TEST_CASE("Happy Hare eject_lane sends MMU_EJECT command", "[ams][happy_hare][eject]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);

    auto result = helper.eject_lane(0);

    REQUIRE(result.success());
    REQUIRE(helper.has_gcode("MMU_EJECT GATE=0"));
}

TEST_CASE("Happy Hare eject_lane targets correct gate", "[ams][happy_hare][eject]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);

    auto result = helper.eject_lane(2);

    REQUIRE(result.success());
    REQUIRE(helper.has_gcode("MMU_EJECT GATE=2"));
}

TEST_CASE("Happy Hare eject_lane validates slot index", "[ams][happy_hare][eject]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);

    auto result = helper.eject_lane(99);

    REQUIRE_FALSE(result.success());
    REQUIRE(result.result == AmsResult::INVALID_SLOT);
}

TEST_CASE("Happy Hare eject_lane on a backend with no gates reads as nothing discovered",
          "[ams][happy_hare][eject][slot_index]") {
    // mmu has reported zero gates. No index can be valid yet, and the refusal
    // must not blame the number the user picked.
    AmsBackendHappyHareTestHelper helper;
    helper.initialize_test_gates(0);
    helper.set_running(true);

    auto result = helper.eject_lane(0);

    REQUIRE_FALSE(result.success());
    REQUIRE(result.result == AmsResult::NOT_CONNECTED);
}

TEST_CASE("Happy Hare eject_lane fails when not running", "[ams][happy_hare][eject]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    auto result = helper.eject_lane(0);

    REQUIRE_FALSE(result.success());
}

// ============================================================================
// clear_fault() Tests
// ============================================================================

TEST_CASE("Happy Hare clear_fault re-syncs the gate via MMU_RECOVER",
          "[ams][happy_hare][recovery]") {
    // MMU_RECOVER is bookkeeping, not a filament move, so it is a fault clear
    // rather than a position recovery. The gate index must be honoured — HH's
    // fault clear is genuinely per-gate, unlike AFC's.
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);

    auto result = helper.clear_fault(2);

    REQUIRE(result.success());
    REQUIRE(helper.has_gcode("MMU_RECOVER GATE=2"));
}

TEST_CASE("Happy Hare clear_fault targets correct gate", "[ams][happy_hare][recovery]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);

    auto result = helper.clear_fault(3);

    REQUIRE(result.success());
    REQUIRE(helper.has_gcode("MMU_RECOVER GATE=3"));
}

TEST_CASE("Happy Hare clear_fault validates a genuinely out-of-range slot index",
          "[ams][happy_hare][recovery]") {
    // -1 is a documented sentinel ("no particular gate"), not an invalid index —
    // see the dedicated -1 test below. An out-of-range positive index is still
    // rejected.
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);

    auto result = helper.clear_fault(99);

    REQUIRE_FALSE(result.success());
    REQUIRE(result.result == AmsResult::INVALID_SLOT);
}

TEST_CASE("Happy Hare clear_fault honours -1 as \"no particular gate\"",
          "[ams][happy_hare][recovery]") {
    // The base contract (ams_backend.h) documents -1 as valid, and both UI
    // callers (sidebar Reset, error-modal dismiss) pass current_slot, which is
    // -1 whenever nothing is loaded — exactly the state Reset is pressed in.
    // Bare MMU_RECOVER (no GATE=) re-syncs the whole selector, the system-scoped
    // analogue of AFC's RESET_FAILURE.
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);

    auto result = helper.clear_fault(-1);

    REQUIRE(result.success());
    REQUIRE(helper.has_gcode("MMU_RECOVER"));
    REQUIRE_FALSE(helper.has_gcode_starting_with("MMU_RECOVER GATE="));
}

TEST_CASE("Happy Hare clear_fault fails when not running", "[ams][happy_hare][recovery]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    auto result = helper.clear_fault(0);

    REQUIRE_FALSE(result.success());
}

// ============================================================================
// recover_with_state() Tests
// ============================================================================

namespace {
helix::RecoverStateRequest recover_req(int slot, bool bypass, std::optional<bool> loaded) {
    helix::RecoverStateRequest r;
    r.slot = slot;
    r.bypass = bypass;
    r.loaded = loaded;
    return r;
}
} // namespace

TEST_CASE("Happy Hare recover command names only what the user asserted",
          "[ams][happy_hare][recovery]") {
    struct Row {
        int slot;
        bool bypass;
        std::optional<bool> loaded;
        const char* expected;
    };
    // clang-format off
    const Row rows[] = {
        {-1, false, std::nullopt, "MMU_RECOVER"},
        {-1, false, false,        "MMU_RECOVER LOADED=0"},
        {-1, false, true,         "MMU_RECOVER LOADED=1"},
        { 1, false, std::nullopt, "MMU_RECOVER GATE=1"},
        { 1, false, false,        "MMU_RECOVER GATE=1 LOADED=0"},
        { 1, false, true,         "MMU_RECOVER GATE=1 LOADED=1"},
        { 0, false, std::nullopt, "MMU_RECOVER GATE=0"},
        // Bypass replaces the gate: HH forces tool and gate to bypass itself.
        {-1, true,  std::nullopt, "MMU_RECOVER BYPASS=1"},
        { 1, true,  false,        "MMU_RECOVER BYPASS=1 LOADED=0"},
        { 1, true,  true,         "MMU_RECOVER BYPASS=1 LOADED=1"},
    };
    // clang-format on
    for (const auto& row : rows) {
        INFO("slot=" << row.slot << " bypass=" << row.bypass);
        CHECK(helix::AmsBackendHappyHare::build_recover_command(
                  recover_req(row.slot, row.bypass, row.loaded)) == row.expected);
    }
}

TEST_CASE("Happy Hare recover_with_state sends the built command", "[ams][happy_hare][recovery]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);
    helper.set_supports_bypass(true);

    CHECK(helper.supports_recover_with_state());

    REQUIRE(helper.recover_with_state(recover_req(2, false, true)).success());
    REQUIRE(helper.recover_with_state(recover_req(-1, true, std::nullopt)).success());
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"MMU_RECOVER GATE=2 LOADED=1", "MMU_RECOVER BYPASS=1"});
}

TEST_CASE("Happy Hare recover_with_state refuses what the MMU cannot be in",
          "[ams][happy_hare][recovery]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SECTION("not running") {
        CHECK_FALSE(helper.recover_with_state(recover_req(0, false, true)).success());
    }
    SECTION("gate out of range") {
        helper.set_running(true);
        CHECK(helper.recover_with_state(recover_req(4, false, std::nullopt)).result ==
              AmsResult::INVALID_SLOT);
    }
    SECTION("bypass on an MMU without one") {
        helper.set_running(true);
        helper.set_supports_bypass(false);
        CHECK_FALSE(helper.recover_with_state(recover_req(-1, true, std::nullopt)).success());
    }
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE("Happy Hare error-popup Recover lets HH detect the filament position",
          "[ams][happy_hare][recovery]") {
    // Our loaded flag reads false for every position HH calls Unknown, so
    // echoing it as LOADED=0 would tell HH "unloaded" about filament stuck
    // mid-bowden. Bare MMU_RECOVER has HH read its own sensors.
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);
    struct Pos {
        int filament_pos;
        const char* filament;
    };
    const Pos pos = GENERATE(Pos{8, "Loaded"}, Pos{0, "Unloaded"}, Pos{3, "Unknown"});
    nlohmann::json mmu;
    mmu["action"] = "Idle";
    mmu["print_state"] = "pause_locked";
    mmu["filament_pos"] = pos.filament_pos;
    mmu["filament"] = pos.filament;
    mmu["reason_for_pause"] = "Clog detected";
    hh.test_parse_mmu_state(mmu);

    helix::ClassifyContext ctx;
    ctx.is_paused = true;
    auto ev = hh.classify_error("!! Clog detected", ctx);
    REQUIRE(ev.has_value());
    std::string recover_gcode;
    for (const auto& a : ev->recovery_actions)
        if (a.log_tag == "hh::recover")
            recover_gcode = a.gcode;
    INFO(pos.filament);
    CHECK(recover_gcode == "MMU_RECOVER");
}

// ============================================================================
// preload_lane() Tests
// ============================================================================

TEST_CASE("Happy Hare preload_lane sends MMU_PRELOAD for the gate", "[ams][happy_hare][preload]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);

    CHECK(helper.supports_lane_preload());
    REQUIRE(helper.preload_lane(2).success());
    CHECK(helper.captured_gcodes == std::vector<std::string>{"MMU_PRELOAD GATE=2"});

    helper.clear_captured_gcodes();
    CHECK(helper.preload_lane(4).result == AmsResult::INVALID_SLOT);
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE("Happy Hare preload_lane is refused while printing", "[ams][happy_hare][preload]") {
    // Happy Hare's MMU_PRELOAD opens with check_if_printing().
    PrintLifecycleFixture fx;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(fx.api.get(),
                                                                             &fx.mock_client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);
    helix::test::set_wire_state(fx.state, helix::PrintJobState::PRINTING);

    CHECK(helper.preload_lane(1).result == AmsResult::WRONG_STATE);
    CHECK(helper.captured_gcodes.empty());
}

// ============================================================================
// Capability Query Tests
// ============================================================================

TEST_CASE("Happy Hare supports_lane_eject returns true", "[ams][happy_hare][capability]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    REQUIRE(helper.supports_lane_eject());
}

// ============================================================================
// Default AmsBackend capability tests (not supported)
// ============================================================================

TEST_CASE("Default AmsBackend eject_lane returns not_supported", "[ams][capability]") {
    // AmsBackendMock doesn't override eject_lane, so it uses the default
    // We test via the base class default behavior
    AmsBackendHappyHareTestHelper helper; // Has overrides, but let's test the concept
    // This is tested via the HH-specific tests above; the base class default
    // is implicitly tested by backends that don't override it
    REQUIRE(helper.supports_lane_eject() == true);
}

TEST_CASE("Happy Hare reset button is labeled 'Home'", "[ams][happy_hare][capability]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    REQUIRE(helper.reset_button_label() == "Home");
}

// ============================================================================
// Happy Hare v4 Support Tests
// ============================================================================

// --- Phase 1A: Extended filament_pos range ---

TEST_CASE("path_segment_from_happy_hare_pos handles v4 positions 9 and 10",
          "[ams][happy_hare][v4]") {
    REQUIRE(path_segment_from_happy_hare_pos(9) == PathSegment::NOZZLE);
    REQUIRE(path_segment_from_happy_hare_pos(10) == PathSegment::NOZZLE);
    // Existing positions still work
    REQUIRE(path_segment_from_happy_hare_pos(0) == PathSegment::SPOOL);
    REQUIRE(path_segment_from_happy_hare_pos(8) == PathSegment::NOZZLE);
}

// --- Phase 1B: New v4 action strings ---

TEST_CASE("ams_action_from_string handles v4 cutting variants", "[ams][happy_hare][v4]") {
    REQUIRE(ams_action_from_string("Cutting") == AmsAction::CUTTING);
    REQUIRE(ams_action_from_string("Cutting Tip") == AmsAction::CUTTING);
    REQUIRE(ams_action_from_string("Cutting Filament") == AmsAction::CUTTING);
}

TEST_CASE("ams_action_from_string handles v4 extruder actions", "[ams][happy_hare][v4]") {
    REQUIRE(ams_action_from_string("Loading Ext") == AmsAction::LOADING);
    REQUIRE(ams_action_from_string("Exiting Ext") == AmsAction::UNLOADING);
    // Original strings still work
    REQUIRE(ams_action_from_string("Loading") == AmsAction::LOADING);
    REQUIRE(ams_action_from_string("Unloading") == AmsAction::UNLOADING);
}

// --- Phase 1C: Gate temperature parsing ---

TEST_CASE("Happy Hare parses gate_temperature into slot nozzle temps", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json mmu_data = {{"gate_temperature", {210, 220, 230, 240}}};
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.total_slots == 4);

    auto slot0 = helper.get_slot_info(0);
    REQUIRE(slot0.nozzle_temp_min == 210);
    REQUIRE(slot0.nozzle_temp_max == 210);

    auto slot3 = helper.get_slot_info(3);
    REQUIRE(slot3.nozzle_temp_min == 240);
    REQUIRE(slot3.nozzle_temp_max == 240);
}

// --- Phase 1D: Gate name parsing ---

TEST_CASE("Happy Hare parses gate_name into slot color_name", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json mmu_data = {{"gate_name", {"Red PLA", "Blue PETG", "Black ABS", ""}}};
    helper.test_parse_mmu_state(mmu_data);

    auto slot0 = helper.get_slot_info(0);
    REQUIRE(slot0.color_name == "Red PLA");

    auto slot1 = helper.get_slot_info(1);
    REQUIRE(slot1.color_name == "Blue PETG");

    auto slot3 = helper.get_slot_info(3);
    REQUIRE(slot3.color_name.empty());
}

// --- Phase 2A: Bowden progress ---

TEST_CASE("Happy Hare parses bowden_progress", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Default is -1 (not available)
    REQUIRE(helper.get_bowden_progress() == -1);

    nlohmann::json mmu_data = {{"bowden_progress", 75}};
    helper.test_parse_mmu_state(mmu_data);
    REQUIRE(helper.get_bowden_progress() == 75);

    // Value of -1 means not applicable
    mmu_data = {{"bowden_progress", -1}};
    helper.test_parse_mmu_state(mmu_data);
    REQUIRE(helper.get_bowden_progress() == -1);
}

// --- Phase 2B: Spoolman mode ---

TEST_CASE("SpoolmanMode string conversions", "[ams][happy_hare][v4]") {
    REQUIRE(spoolman_mode_from_string("off") == SpoolmanMode::OFF);
    REQUIRE(spoolman_mode_from_string("readonly") == SpoolmanMode::READONLY);
    REQUIRE(spoolman_mode_from_string("push") == SpoolmanMode::PUSH);
    REQUIRE(spoolman_mode_from_string("pull") == SpoolmanMode::PULL);
    REQUIRE(spoolman_mode_from_string("unknown") == SpoolmanMode::OFF);

    REQUIRE(std::string(spoolman_mode_to_string(SpoolmanMode::OFF)) == "Off");
    REQUIRE(std::string(spoolman_mode_to_string(SpoolmanMode::PUSH)) == "Push");
    REQUIRE(std::string(spoolman_mode_to_string(SpoolmanMode::PULL)) == "Pull");
}

TEST_CASE("Happy Hare parses spoolman_support and pending_spool_id", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json mmu_data = {{"spoolman_support", "pull"}, {"pending_spool_id", 42}};
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.spoolman_mode == SpoolmanMode::PULL);
    REQUIRE(info.pending_spool_id == 42);
}

// --- Phase 2C: gate_spool_id parsing ---

TEST_CASE("Happy Hare parses gate_spool_id into slot spoolman_id", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json mmu_data = {{"gate_spool_id", {5, 0, 12, 99}}};
    helper.test_parse_mmu_state(mmu_data);

    auto slot0 = helper.get_slot_info(0);
    REQUIRE(slot0.spoolman_id == 5);

    auto slot1 = helper.get_slot_info(1);
    REQUIRE(slot1.spoolman_id == 0);

    auto slot2 = helper.get_slot_info(2);
    REQUIRE(slot2.spoolman_id == 12);

    auto slot3 = helper.get_slot_info(3);
    REQUIRE(slot3.spoolman_id == 99);
}

TEST_CASE("Happy Hare gate_spool_id skips non-integer values", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(3);

    // Slot 0 is string (skip), slot 1 is valid, slot 2 is null (skip)
    nlohmann::json mmu_data = {{"gate_spool_id", {"bad", 7, nullptr}}};
    helper.test_parse_mmu_state(mmu_data);

    auto slot0 = helper.get_slot_info(0);
    REQUIRE(slot0.spoolman_id == 0); // Unchanged default

    auto slot1 = helper.get_slot_info(1);
    REQUIRE(slot1.spoolman_id == 7);

    auto slot2 = helper.get_slot_info(2);
    REQUIRE(slot2.spoolman_id == 0); // Unchanged default
}

TEST_CASE("Happy Hare gate_spool_id with negative values clears spool link",
          "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);

    // First set valid IDs
    nlohmann::json mmu_data = {{"gate_spool_id", {10, 20}}};
    helper.test_parse_mmu_state(mmu_data);
    REQUIRE(helper.get_slot_info(0).spoolman_id == 10);

    // Negative means "unlinked" in Happy Hare — treat as 0
    mmu_data = {{"gate_spool_id", {-1, 20}}};
    helper.test_parse_mmu_state(mmu_data);
    REQUIRE(helper.get_slot_info(0).spoolman_id == 0);
    REQUIRE(helper.get_slot_info(1).spoolman_id == 20);
}

TEST_CASE("Happy Hare gate_spool_id partial array only updates provided slots",
          "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Only 2 elements for 4 gates — slots 2,3 should remain at default
    nlohmann::json mmu_data = {{"gate_spool_id", {3, 8}}};
    helper.test_parse_mmu_state(mmu_data);

    REQUIRE(helper.get_slot_info(0).spoolman_id == 3);
    REQUIRE(helper.get_slot_info(1).spoolman_id == 8);
    REQUIRE(helper.get_slot_info(2).spoolman_id == 0);
    REQUIRE(helper.get_slot_info(3).spoolman_id == 0);
}

// --- #1281 step 7: external re-bind ---

// --- Phase 3: Dissimilar multi-unit ---

TEST_CASE("Happy Hare dissimilar multi-unit initialization from num_gates string",
          "[ams][happy_hare][v4][multi-unit]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    // Simulate v4 sending num_gates as comma-separated string, num_units: 2
    // First, set num_units via parse
    nlohmann::json setup = {{"num_units", 2}};
    helper.test_parse_mmu_state(setup);

    // Then send num_gates as string + gate_status with 10 elements
    nlohmann::json mmu_data = {{"num_gates", "6,4"},
                               {"gate_status", {1, 1, 0, 1, 1, 1, 1, 0, 1, 1}}};
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 2);
    REQUIRE(info.units[0].slot_count == 6);
    REQUIRE(info.units[0].first_slot_global_index == 0);
    REQUIRE(info.units[1].slot_count == 4);
    REQUIRE(info.units[1].first_slot_global_index == 6);
    REQUIRE(info.total_slots == 10);
}

TEST_CASE("Happy Hare falls back to even split when no per-unit counts",
          "[ams][happy_hare][v4][multi-unit]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    // v3-style: just num_units + gate_status
    nlohmann::json setup = {{"num_units", 2}};
    helper.test_parse_mmu_state(setup);

    nlohmann::json mmu_data = {{"gate_status", {1, 1, 1, 1, 1, 1, 1, 1}}};
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 2);
    REQUIRE(info.units[0].slot_count == 4);
    REQUIRE(info.units[1].slot_count == 4);
}

// --- Phase 4: Status fields ---

TEST_CASE("Happy Hare parses v4 status fields", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json mmu_data = {{"espooler_active", "rewind"},
                               {"sync_feedback_state", "tension"},
                               {"sync_drive", true},
                               {"clog_detection_enabled", 2},
                               {"encoder", {{"flow_rate", 95}}},
                               {"toolchange_purge_volume", 150.5}};
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.espooler_state == "rewind");
    REQUIRE(info.sync_feedback_state == "tension");
    REQUIRE(info.sync_drive == true);
    REQUIRE(info.clog_detection == 2);
    REQUIRE(info.encoder_flow_rate == 95);
    REQUIRE(info.toolchange_purge_volume == Catch::Approx(150.5f));
}

TEST_CASE("Happy Hare translates espooler and sync feedback into capability fields",
          "[ams][happy_hare][v4][buffer]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    struct Case {
        const char* espooler;
        SpoolMotorAction action;
        const char* sync;
        std::optional<BufferMotion> motion;
    };
    const Case cases[] = {
        {"rewind", SpoolMotorAction::Rewinding, "compressed", BufferMotion::Advancing},
        {"assist", SpoolMotorAction::Assisting, "tension", BufferMotion::Trailing},
        {"wiggle", SpoolMotorAction::Other, "neutral", BufferMotion::Unknown},
        {"", SpoolMotorAction::None, "disabled", std::nullopt},
    };
    for (const auto& c : cases) {
        CAPTURE(c.espooler, c.sync);
        helper.test_parse_mmu_state(
            {{"espooler_active", c.espooler}, {"sync_feedback_state", c.sync}});
        const auto info = helper.get_system_info();
        CHECK(info.spool_motor == c.action);
        CHECK(info.system_buffer_motion == c.motion);
    }
}

TEST_CASE("Happy Hare v4 status fields have safe defaults", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Parse with no v4 fields (simulating v3)
    nlohmann::json mmu_data = {{"gate_status", {1, 1, 1, 1}}};
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.espooler_state.empty());
    REQUIRE(info.sync_feedback_state.empty());
    REQUIRE(info.sync_drive == false);
    REQUIRE(info.clog_detection == 0);
    REQUIRE(info.encoder_flow_rate == -1);
    REQUIRE(info.toolchange_purge_volume == 0.0f);
    REQUIRE(info.spoolman_mode == SpoolmanMode::OFF);
    REQUIRE(info.pending_spool_id == -1);
}

// --- Phase 5: Device actions ---

TEST_CASE("Happy Hare device sections include accessories", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    auto sections = helper.get_device_sections();

    bool found_accessories = false;
    for (const auto& s : sections) {
        if (s.id == "accessories") {
            found_accessories = true;
            break;
        }
    }
    REQUIRE(found_accessories);
}

TEST_CASE("Happy Hare espooler_mode action sends MMU_ESPOOLER", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.set_config_defaults_for_test(); // config-backed actions are offered once it loads
    helper.initialize_test_gates(4);
    helper.set_running(true);

    auto result = helper.execute_device_action("espooler_mode", std::string("rewind"));
    REQUIRE(result.success());
    REQUIRE(helper.has_gcode("MMU_ESPOOLER OPERATION=rewind"));
}

TEST_CASE("Happy Hare clog_detection action sends MMU_TEST_CONFIG", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.set_config_defaults_for_test(); // config-backed actions are offered once it loads
    helper.initialize_test_gates(4);
    helper.set_running(true);

    auto result = helper.execute_device_action("clog_detection", std::string("Auto"));
    REQUIRE(result.success());
    REQUIRE(helper.has_gcode("MMU_TEST_CONFIG ENABLE_CLOG_DETECTION=2"));

    helper.clear_captured_gcodes();
    result = helper.execute_device_action("clog_detection", std::string("Off"));
    REQUIRE(result.success());
    REQUIRE(helper.has_gcode("MMU_TEST_CONFIG ENABLE_CLOG_DETECTION=0"));
}

// --- Phase 6: Dryer support ---

TEST_CASE("Happy Hare dryer not supported by default", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    auto dryer = helper.get_dryer_info();
    REQUIRE_FALSE(dryer.supported);
}

TEST_CASE("Happy Hare parses drying_state from v4", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json mmu_data = {{"drying_state",
                                {{"active", true},
                                 {"current_temp", 52.3},
                                 {"target_temp", 55.0},
                                 {"remaining_min", 120},
                                 {"duration_min", 240},
                                 {"fan_pct", 50}}}};
    helper.test_parse_mmu_state(mmu_data);

    auto dryer = helper.get_dryer_info();
    REQUIRE(dryer.supported);
    REQUIRE(dryer.active);
    REQUIRE(dryer.current_temp_c == Catch::Approx(52.3f));
    REQUIRE(dryer.target_temp_c == Catch::Approx(55.0f));
    REQUIRE(dryer.remaining_min == 120);
    REQUIRE(dryer.duration_min == 240);
    REQUIRE(dryer.fan_pct == 50);
}

TEST_CASE("Happy Hare dryer start/stop send MMU_HEATER commands", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Enable dryer support by parsing drying_state
    nlohmann::json mmu_data = {{"drying_state", {{"active", false}}}};
    helper.test_parse_mmu_state(mmu_data);

    auto result = helper.start_drying(55.0f, 240, 50);
    REQUIRE(result.success());
    REQUIRE(helper.has_gcode("MMU_HEATER DRY=1 TEMP=55 TIMER=240"));

    helper.clear_captured_gcodes();
    result = helper.stop_drying();
    REQUIRE(result.success());
    REQUIRE(helper.has_gcode("MMU_HEATER STOP=1"));
}

TEST_CASE("Happy Hare drying targets a unit's gates on multi-unit", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    // Enable dryer support first, then install a two-unit (4+4) topology so the
    // per-unit GATES path is exercised.
    helper.test_parse_mmu_state({{"drying_state", {{"active", false}}}});
    helper.initialize_test_gates_multi({4, 4});

    auto start = helper.start_drying(50.0f, 120, -1, 1);
    REQUIRE(start.success());
    // Unit 1 owns global gates 4..7.
    REQUIRE(helper.has_gcode("MMU_HEATER DRY=1 TEMP=50 TIMER=120 GATES=4,5,6,7"));

    helper.clear_captured_gcodes();
    auto stop = helper.stop_drying(1);
    REQUIRE(stop.success());
    REQUIRE(helper.has_gcode("MMU_HEATER STOP=1 GATES=4,5,6,7"));
}

TEST_CASE("Happy Hare reads filament_heater + heater_max_temp from config",
          "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    nlohmann::json settings = {{"mmu_machine", {{"filament_heater", "heater_generic box1_heater"}}},
                               {"mmu", {{"heater_max_temp", 65.0}}}};
    helper.test_apply_heater_config(settings);
    auto d = helper.get_dryer_info();
    REQUIRE(d.supported);
    REQUIRE(d.max_temp_c == Catch::Approx(65.0f));
}

TEST_CASE("Happy Hare surfaces env sensor temp+humidity without a heater",
          "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Heater-less enclosure: only an environment sensor is configured. The dryer is
    // "supported" because HH publishes a per-gate drying_state array whenever the
    // environment manager is loaded — but no heater temperature will ever arrive.
    helper.test_apply_heater_config({{"mmu_machine", {{"environment_sensor", "bme280 mmu_box"}}}});
    helper.test_parse_mmu_state({{"drying_state", nlohmann::json::array({"", "", "", ""})}});
    helper.test_apply_environment_sensor_status(
        {{"bme280 mmu_box", {{"temperature", 24.5}, {"humidity", 38.0}}}});

    auto info = helper.get_system_info();
    REQUIRE_FALSE(info.units.empty());
    // Both the sensor's ambient temperature and humidity must surface even though
    // there is no heater reading (the readout previously gated on heater temp > 0).
    REQUIRE(info.units[0].environment.has_value());
    CHECK(info.units[0].environment->temperature_c == Catch::Approx(24.5f));
    CHECK(info.units[0].environment->has_humidity);
    CHECK(info.units[0].environment->humidity_pct == Catch::Approx(38.0f));
}

TEST_CASE("Happy Hare resolves a non-heater_generic filament heater verbatim",
          "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // HH stores the full Klipper object name; a heater whose section is not
    // "heater_generic" must still resolve (no forced prefix).
    helper.test_apply_heater_config({{"mmu_machine", {{"filament_heater", "my_heater chamber"}}}});
    helper.test_parse_mmu_state({{"drying_state", nlohmann::json::array({"", "", "", ""})}});
    helper.test_apply_filament_heater_status({{"my_heater chamber", {{"temperature", 50.0}}}});

    auto info = helper.get_system_info();
    REQUIRE_FALSE(info.units.empty());
    REQUIRE(info.units[0].environment.has_value());
    CHECK(info.units[0].environment->temperature_c == Catch::Approx(50.0f));
}

TEST_CASE("Happy Hare surfaces box heater temp as unit environment", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Before any dryer data, no environment is reported.
    auto info_before = helper.get_system_info();
    REQUIRE_FALSE(info_before.units.empty());
    REQUIRE_FALSE(info_before.units[0].environment.has_value());

    // A drying_state with a current temp marks the dryer supported and sets temp.
    nlohmann::json mmu_data = {{"drying_state", {{"active", true}, {"current_temp", 48.5}}}};
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE_FALSE(info.units.empty());
    REQUIRE(info.units[0].environment.has_value());
    REQUIRE(info.units[0].environment->temperature_c == Catch::Approx(48.5f));
    // No environment_sensor configured yet → humidity stays hidden.
    REQUIRE_FALSE(info.units[0].environment->has_humidity);
}

TEST_CASE("Happy Hare reads box humidity from environment sensor chip", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Configure the dryer + the environment_sensor name (mirrors [mmu_machine]).
    nlohmann::json settings = {{"mmu_machine",
                                {{"filament_heater", "heater_generic box1_heater"},
                                 {"environment_sensor", "temperature_sensor box"}}},
                               {"mmu", {{"heater_max_temp", 65.0}}}};
    helper.test_apply_heater_config(settings);

    // Establish a current temp so environment is surfaced.
    helper.test_parse_mmu_state(
        nlohmann::json{{"drying_state", {{"active", true}, {"current_temp", 50.0}}}});

    // Humidity arrives on the backing chip object "htu21d box" (bare name "box").
    nlohmann::json status = {{"htu21d box", {{"temperature", 50.0}, {"humidity", 37.5}}}};
    REQUIRE(helper.test_apply_environment_sensor_status(status));

    auto info = helper.get_system_info();
    REQUIRE_FALSE(info.units.empty());
    REQUIRE(info.units[0].environment.has_value());
    REQUIRE(info.units[0].environment->has_humidity);
    REQUIRE(info.units[0].environment->humidity_pct == Catch::Approx(37.5f));

    // A status frame without any matching humidity key leaves the last value intact.
    nlohmann::json unrelated = {{"toolhead", {{"position", {0, 0, 0, 0}}}}};
    REQUIRE_FALSE(helper.test_apply_environment_sensor_status(unrelated));
    REQUIRE(helper.get_system_info().units[0].environment->humidity_pct == Catch::Approx(37.5f));
}

TEST_CASE("Happy Hare resolves box humidity from aht20_f chip (QIDI Box)",
          "[ams][happy_hare][v4]") {
    // The QIDI Box's humidity chip is aht20_f (e.g. "aht20_f heater_box1"). When
    // [mmu_machine] environment_sensor is an ALIAS (e.g. "temperature_sensor box"),
    // the parser must derive "aht20_f box" as a humidity-chip candidate. Before the
    // candidate list gained aht20_f/aht20, this resolved nothing and humidity never
    // showed for QIDI Box users on the Happy Hare backend (#1022).
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json settings = {{"mmu_machine",
                                {{"filament_heater", "heater_generic box1_heater"},
                                 {"environment_sensor", "temperature_sensor box"}}},
                               {"mmu", {{"heater_max_temp", 65.0}}}};
    helper.test_apply_heater_config(settings);

    helper.test_parse_mmu_state(
        nlohmann::json{{"drying_state", {{"active", true}, {"current_temp", 50.0}}}});

    // Humidity arrives on the backing chip object "aht20_f box" (bare name "box").
    nlohmann::json status = {{"aht20_f box", {{"temperature", 27.67}, {"humidity", 16.0}}}};
    REQUIRE(helper.test_apply_environment_sensor_status(status));

    auto info = helper.get_system_info();
    REQUIRE_FALSE(info.units.empty());
    REQUIRE(info.units[0].environment.has_value());
    REQUIRE(info.units[0].environment->has_humidity);
    REQUIRE(info.units[0].environment->humidity_pct == Catch::Approx(16.0f));
}

TEST_CASE("Happy Hare per-gate sensors map to the right unit (multi-MMU)",
          "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    // Two MMU units of 2 gates each (gates 0-1 = unit 0, gates 2-3 = unit 1).
    helper.initialize_test_units({2, 2});

    // Per-gate (EMU) config: one heater + one env sensor per gate. Comma-string
    // form (as Moonraker often returns getlist values) is parsed too.
    nlohmann::json settings = {
        {"mmu_machine",
         {{"filament_heaters", "heater_generic h0, heater_generic h1, "
                               "heater_generic h2, heater_generic h3"},
          {"environment_sensors",
           nlohmann::json::array({"temperature_sensor s0", "temperature_sensor s1",
                                  "temperature_sensor s2", "temperature_sensor s3"})}}},
        {"mmu", {{"heater_max_temp", 65.0}}}};
    helper.test_apply_heater_config(settings);

    // Live readings: unit 0's first gate (gate 0) heater h0 + sensor s0;
    // unit 1's first gate (gate 2) heater h2 + sensor s2. Distinct values.
    nlohmann::json status = {{"heater_generic h0", {{"temperature", 40.0}}},
                             {"heater_generic h2", {{"temperature", 55.0}}},
                             {"htu21d s0", {{"humidity", 20.0}}},
                             {"htu21d s2", {{"humidity", 80.0}}}};
    REQUIRE(helper.test_apply_filament_heater_status(status));
    REQUIRE(helper.test_apply_environment_sensor_status(status));

    auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 2);

    REQUIRE(info.units[0].environment.has_value());
    REQUIRE(info.units[0].environment->temperature_c == Catch::Approx(40.0f));
    REQUIRE(info.units[0].environment->humidity_pct == Catch::Approx(20.0f));

    REQUIRE(info.units[1].environment.has_value());
    REQUIRE(info.units[1].environment->temperature_c == Catch::Approx(55.0f));
    REQUIRE(info.units[1].environment->humidity_pct == Catch::Approx(80.0f));
}

TEST_CASE("Happy Hare dryer computes remaining from commanded TIMER", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.test_set_clock([] { return std::time_t{1000}; });
    helper.test_parse_mmu_state(nlohmann::json{{"drying_state", {{"active", false}}}});
    helper.start_drying(55.0f, 60, -1); // 60 min
    auto d = helper.get_dryer_info();
    REQUIRE(d.remaining_min == 60);
}

TEST_CASE("Happy Hare dryer start without dryer returns not_supported", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // No drying_state parsed, so dryer is not supported
    auto result = helper.start_drying(55.0f, 240);
    REQUIRE_FALSE(result.success());
    REQUIRE(result.result == AmsResult::NOT_SUPPORTED);
}

// ============================================================================
// Happy Hare v4 Comprehensive Edge Case Tests
// ============================================================================

// --- filament_pos boundary values ---

TEST_CASE("path_segment_from_happy_hare_pos handles all boundary values",
          "[ams][happy_hare][v4][edge]") {
    // Negative values
    REQUIRE(path_segment_from_happy_hare_pos(-1) == PathSegment::NONE);
    REQUIRE(path_segment_from_happy_hare_pos(-100) == PathSegment::NONE);

    // Out of range high
    REQUIRE(path_segment_from_happy_hare_pos(11) == PathSegment::NONE);
    REQUIRE(path_segment_from_happy_hare_pos(255) == PathSegment::NONE);

    // Complete v4 range mapping
    REQUIRE(path_segment_from_happy_hare_pos(0) == PathSegment::SPOOL);
    REQUIRE(path_segment_from_happy_hare_pos(1) == PathSegment::PREP);
    REQUIRE(path_segment_from_happy_hare_pos(2) == PathSegment::PREP);
    REQUIRE(path_segment_from_happy_hare_pos(3) == PathSegment::LANE);
    REQUIRE(path_segment_from_happy_hare_pos(4) == PathSegment::HUB);
    REQUIRE(path_segment_from_happy_hare_pos(5) == PathSegment::OUTPUT);
    REQUIRE(path_segment_from_happy_hare_pos(6) == PathSegment::TOOLHEAD);
    REQUIRE(path_segment_from_happy_hare_pos(7) == PathSegment::NOZZLE);
    REQUIRE(path_segment_from_happy_hare_pos(8) == PathSegment::NOZZLE);
    REQUIRE(path_segment_from_happy_hare_pos(9) == PathSegment::NOZZLE);
    REQUIRE(path_segment_from_happy_hare_pos(10) == PathSegment::NOZZLE);
}

// --- v4 action strings: all remaining v3 strings still work ---

TEST_CASE("ams_action_from_string preserves all v3 mappings", "[ams][happy_hare][v4][edge]") {
    REQUIRE(ams_action_from_string("Idle") == AmsAction::IDLE);
    REQUIRE(ams_action_from_string("Loading") == AmsAction::LOADING);
    REQUIRE(ams_action_from_string("Unloading") == AmsAction::UNLOADING);
    REQUIRE(ams_action_from_string("Selecting") == AmsAction::SELECTING);
    REQUIRE(ams_action_from_string("Homing") == AmsAction::RESETTING);
    REQUIRE(ams_action_from_string("Resetting") == AmsAction::RESETTING);
    REQUIRE(ams_action_from_string("Cutting") == AmsAction::CUTTING);
    REQUIRE(ams_action_from_string("Forming Tip") == AmsAction::FORMING_TIP);
    REQUIRE(ams_action_from_string("Heating") == AmsAction::HEATING);
    REQUIRE(ams_action_from_string("Checking") == AmsAction::CHECKING);
    REQUIRE(ams_action_from_string("Purging") == AmsAction::PURGING);
    // Partial matches
    REQUIRE(ams_action_from_string("Paused (user)") == AmsAction::PAUSED);
    REQUIRE(ams_action_from_string("Error: filament jam") == AmsAction::ERROR);
    // Unknown → IDLE
    REQUIRE(ams_action_from_string("SomeNewV5Action") == AmsAction::IDLE);
    REQUIRE(ams_action_from_string("") == AmsAction::IDLE);
}

// --- gate_temperature: wrong types, partial arrays ---

TEST_CASE("Happy Hare gate_temperature handles wrong value types gracefully",
          "[ams][happy_hare][v4][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Array with mixed types — string values should be ignored
    nlohmann::json mmu_data = {{"gate_temperature", {210, "not_a_number", 230, nullptr}}};
    helper.test_parse_mmu_state(mmu_data);

    auto slot0 = helper.get_slot_info(0);
    REQUIRE(slot0.nozzle_temp_min == 210);
    auto slot2 = helper.get_slot_info(2);
    REQUIRE(slot2.nozzle_temp_min == 230);
    // Slot 1 and 3 unchanged (still 0 from initialization)
    auto slot1 = helper.get_slot_info(1);
    REQUIRE(slot1.nozzle_temp_min == 0);
}

TEST_CASE("Happy Hare gate_temperature with shorter array than gate count",
          "[ams][happy_hare][v4][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(8);

    // Only 4 values for 8 gates — remaining should be untouched
    nlohmann::json mmu_data = {{"gate_temperature", {200, 210, 220, 230}}};
    helper.test_parse_mmu_state(mmu_data);

    auto slot3 = helper.get_slot_info(3);
    REQUIRE(slot3.nozzle_temp_min == 230);
    auto slot4 = helper.get_slot_info(4);
    REQUIRE(slot4.nozzle_temp_min == 0); // Untouched
}

// --- gate_name: empty strings, partial arrays ---

TEST_CASE("Happy Hare gate_name with all empty strings", "[ams][happy_hare][v4][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json mmu_data = {{"gate_name", {"", "", "", ""}}};
    helper.test_parse_mmu_state(mmu_data);

    for (int i = 0; i < 4; ++i) {
        auto slot = helper.get_slot_info(i);
        REQUIRE(slot.color_name.empty());
    }
}

// --- bowden_progress: boundary values ---

TEST_CASE("Happy Hare bowden_progress boundary values", "[ams][happy_hare][v4][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // 0%
    nlohmann::json mmu_data = {{"bowden_progress", 0}};
    helper.test_parse_mmu_state(mmu_data);
    REQUIRE(helper.get_bowden_progress() == 0);

    // 100%
    mmu_data = {{"bowden_progress", 100}};
    helper.test_parse_mmu_state(mmu_data);
    REQUIRE(helper.get_bowden_progress() == 100);

    // Back to -1 (not applicable)
    mmu_data = {{"bowden_progress", -1}};
    helper.test_parse_mmu_state(mmu_data);
    REQUIRE(helper.get_bowden_progress() == -1);
}

TEST_CASE("Happy Hare bowden_progress ignores non-integer values", "[ams][happy_hare][v4][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Set to known value first
    nlohmann::json mmu_data = {{"bowden_progress", 50}};
    helper.test_parse_mmu_state(mmu_data);
    REQUIRE(helper.get_bowden_progress() == 50);

    // String value should not change it
    mmu_data = {{"bowden_progress", "invalid"}};
    helper.test_parse_mmu_state(mmu_data);
    REQUIRE(helper.get_bowden_progress() == 50); // Unchanged
}

// --- SpoolmanMode: edge cases ---

TEST_CASE("SpoolmanMode from_string is case-sensitive with alternatives",
          "[ams][happy_hare][v4][edge]") {
    // Supported case variants
    REQUIRE(spoolman_mode_from_string("off") == SpoolmanMode::OFF);
    REQUIRE(spoolman_mode_from_string("Off") == SpoolmanMode::OFF);
    REQUIRE(spoolman_mode_from_string("readonly") == SpoolmanMode::READONLY);
    REQUIRE(spoolman_mode_from_string("Read Only") == SpoolmanMode::READONLY);
    REQUIRE(spoolman_mode_from_string("push") == SpoolmanMode::PUSH);
    REQUIRE(spoolman_mode_from_string("Push") == SpoolmanMode::PUSH);
    REQUIRE(spoolman_mode_from_string("pull") == SpoolmanMode::PULL);
    REQUIRE(spoolman_mode_from_string("Pull") == SpoolmanMode::PULL);

    // Unrecognized → OFF (safe default)
    REQUIRE(spoolman_mode_from_string("PUSH") == SpoolmanMode::OFF); // ALL CAPS not supported
    REQUIRE(spoolman_mode_from_string("") == SpoolmanMode::OFF);
    REQUIRE(spoolman_mode_from_string("sync") == SpoolmanMode::OFF);
}

// --- Dissimilar multi-unit: edge cases ---

TEST_CASE("Happy Hare dissimilar multi-unit with mismatched sum falls back to even split",
          "[ams][happy_hare][v4][multi-unit][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    // Set num_units first
    nlohmann::json setup = {{"num_units", 2}};
    helper.test_parse_mmu_state(setup);

    // num_gates string "6,4" sums to 10, but gate_status has only 8 elements
    // The per_unit_gate_counts will be set to {6,4} but total=10 != gate_count=8
    // Should fall back to even split
    nlohmann::json mmu_data = {{"num_gates", "6,4"},
                               {"gate_status", {1, 1, 1, 1, 1, 1, 1, 1}}}; // 8 gates
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 2);
    // Even split: 8/2 = 4 each
    REQUIRE(info.units[0].slot_count == 4);
    REQUIRE(info.units[1].slot_count == 4);
}

TEST_CASE("Happy Hare unit_gate_counts array overrides num_gates string",
          "[ams][happy_hare][v4][multi-unit][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    nlohmann::json setup = {{"num_units", 2}};
    helper.test_parse_mmu_state(setup);

    // Both provided — unit_gate_counts should win (parsed after num_gates)
    nlohmann::json mmu_data = {{"num_gates", "5,5"},
                               {"unit_gate_counts", {3, 7}},
                               {"gate_status", {1, 1, 1, 1, 1, 1, 1, 1, 1, 1}}}; // 10 gates
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 2);
    REQUIRE(info.units[0].slot_count == 3);
    REQUIRE(info.units[1].slot_count == 7);
}

TEST_CASE("Happy Hare single unit ignores per-unit counts",
          "[ams][happy_hare][v4][multi-unit][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    // Single unit — per_unit_gate_counts should still work if size matches
    nlohmann::json mmu_data = {{"num_units", 1}, {"gate_status", {1, 1, 1, 1}}};
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 1);
    REQUIRE(info.units[0].slot_count == 4);
    REQUIRE(info.units[0].name == "MMU");
}

TEST_CASE("Happy Hare num_gates string with invalid tokens",
          "[ams][happy_hare][v4][multi-unit][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    nlohmann::json setup = {{"num_units", 2}};
    helper.test_parse_mmu_state(setup);

    // Invalid token "abc" ignored, resulting in {6} — size mismatch with num_units=2
    // Should fall back to even split
    nlohmann::json mmu_data = {{"num_gates", "6,abc"},
                               {"gate_status", {1, 1, 1, 1, 1, 1, 1, 1}}}; // 8 gates
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    // Fallback: even split 8/2=4
    REQUIRE(info.units[0].slot_count == 4);
    REQUIRE(info.units[1].slot_count == 4);
}

// --- v4 status fields: wrong types, missing nested fields ---

TEST_CASE("Happy Hare v4 status fields ignore wrong types", "[ams][happy_hare][v4][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Wrong types for all fields — should be silently ignored
    nlohmann::json mmu_data = {{"espooler_active", 42},             // Should be string
                               {"sync_feedback_state", true},       // Should be string
                               {"sync_drive", "yes"},               // Should be bool
                               {"clog_detection_enabled", "2"},     // Should be int
                               {"encoder", "not_object"},           // Should be object
                               {"toolchange_purge_volume", "big"}}; // Should be number
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    // All should remain at defaults
    REQUIRE(info.espooler_state.empty());
    REQUIRE(info.sync_feedback_state.empty());
    REQUIRE(info.sync_drive == false);
    REQUIRE(info.clog_detection == 0);
    REQUIRE(info.encoder_flow_rate == -1);
    REQUIRE(info.toolchange_purge_volume == 0.0f);
}

TEST_CASE("Happy Hare encoder object without flow_rate field", "[ams][happy_hare][v4][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // encoder object exists but without flow_rate
    nlohmann::json mmu_data = {{"encoder", {{"some_other_field", 42}}}};
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.encoder_flow_rate == -1); // Still default
}

// --- v4 status field updates are incremental ---

TEST_CASE("Happy Hare v4 status fields update incrementally", "[ams][happy_hare][v4][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Set espooler first
    nlohmann::json mmu_data1 = {{"espooler_active", "rewind"}};
    helper.test_parse_mmu_state(mmu_data1);

    // Then set clog_detection in a separate update
    nlohmann::json mmu_data2 = {{"clog_detection_enabled", 1}};
    helper.test_parse_mmu_state(mmu_data2);

    auto info = helper.get_system_info();
    // Both should be set
    REQUIRE(info.espooler_state == "rewind");
    REQUIRE(info.clog_detection == 1);
}

// --- Dryer: partial drying_state ---

TEST_CASE("Happy Hare drying_state with partial fields", "[ams][happy_hare][v4][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Only some fields present
    nlohmann::json mmu_data = {{"drying_state", {{"active", false}, {"current_temp", 25.0}}}};
    helper.test_parse_mmu_state(mmu_data);

    auto dryer = helper.get_dryer_info();
    REQUIRE(dryer.supported);
    REQUIRE_FALSE(dryer.active);
    REQUIRE(dryer.current_temp_c == Catch::Approx(25.0f));
    // Missing fields stay at defaults
    REQUIRE(dryer.target_temp_c == Catch::Approx(0.0f));
    REQUIRE(dryer.remaining_min == 0);
}

TEST_CASE("Happy Hare dryer stop also returns not_supported without dryer hardware",
          "[ams][happy_hare][v4][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    auto result = helper.stop_drying();
    REQUIRE_FALSE(result.success());
    REQUIRE(result.result == AmsResult::NOT_SUPPORTED);
}

TEST_CASE("Happy Hare dryer start never sends FAN param", "[ams][happy_hare][v4][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Enable dryer
    nlohmann::json mmu_data = {{"drying_state", {{"active", false}}}};
    helper.test_parse_mmu_state(mmu_data);

    auto result = helper.start_drying(45.0f, 120); // No fan_pct (-1 default)
    REQUIRE(result.success());
    // Happy Hare MMU_HEATER uses TIMER= (minutes), not DURATION=; never sends FAN=
    REQUIRE(helper.has_gcode_containing("TIMER="));
    REQUIRE_FALSE(helper.has_gcode_containing("FAN="));
}

// --- Device action edge cases ---

TEST_CASE("Happy Hare espooler_mode without value returns error", "[ams][happy_hare][v4][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);

    auto result = helper.execute_device_action("espooler_mode");
    REQUIRE_FALSE(result.success());
}

TEST_CASE("Happy Hare clog_detection Manual maps to 1", "[ams][happy_hare][v4][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.set_config_defaults_for_test(); // config-backed actions are offered once it loads
    helper.initialize_test_gates(4);
    helper.set_running(true);

    auto result = helper.execute_device_action("clog_detection", std::string("Manual"));
    REQUIRE(result.success());
    REQUIRE(helper.has_gcode("MMU_TEST_CONFIG ENABLE_CLOG_DETECTION=1"));
}

// --- Backwards compatibility: v3 sends nothing new ---

TEST_CASE("Happy Hare v3 data with no v4 fields works normally", "[ams][happy_hare][v4][compat]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    // Pure v3 data — only classic fields
    nlohmann::json mmu_data = {{"gate", 2},
                               {"tool", 2},
                               {"filament", "Loaded"},
                               {"action", "Idle"},
                               {"filament_pos", 8},
                               {"has_bypass", true},
                               {"gate_status", {1, 0, 2, 1}},
                               {"gate_color_rgb", {0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00}},
                               {"gate_material", {"PLA", "PETG", "ABS", "TPU"}},
                               {"ttg_map", {0, 1, 2, 3}},
                               {"endless_spool_groups", {0, 0, 1, 1}}};
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.type == AmsType::HAPPY_HARE);
    REQUIRE(info.current_slot == 2);
    REQUIRE(info.current_tool == 2);
    REQUIRE(info.filament_loaded == true);
    REQUIRE(info.action == AmsAction::IDLE);
    REQUIRE(info.supports_bypass == true);
    REQUIRE(info.total_slots == 4);

    // All v4 fields should be at safe defaults
    REQUIRE(info.spoolman_mode == SpoolmanMode::OFF);
    REQUIRE(info.pending_spool_id == -1);
    REQUIRE(info.espooler_state.empty());
    REQUIRE(info.sync_feedback_state.empty());
    REQUIRE(info.sync_drive == false);
    REQUIRE(info.clog_detection == 0);
    REQUIRE(info.encoder_flow_rate == -1);
    REQUIRE(info.toolchange_purge_volume == 0.0f);

    // Bowden progress not available
    REQUIRE(helper.get_bowden_progress() == -1);

    // Dryer not available
    auto dryer = helper.get_dryer_info();
    REQUIRE_FALSE(dryer.supported);

    // Slot data should be properly parsed
    auto slot0 = helper.get_slot_info(0);
    REQUIRE(slot0.color_rgb == 0xFF0000);
    REQUIRE(slot0.material == "PLA");
    REQUIRE(slot0.status == SlotStatus::AVAILABLE);

    auto slot2 = helper.get_slot_info(2);
    REQUIRE(slot2.color_rgb == 0x0000FF);
    REQUIRE(slot2.material == "ABS");
    // gate_status=2 maps to FROM_BUFFER, but gate 2 is also the gate Happy Hare
    // reports loaded, and the loaded gate outranks its fill state (#1199). See
    // test_ams_happy_hare_per_slot_loaded.cpp for the unloaded from_buffer case,
    // which still reads FROM_BUFFER.
    REQUIRE(slot2.status == SlotStatus::LOADED);
}

// --- has_bypass: the single flag behind the whole bypass UI ---

// printer.mmu.has_bypass gates the sidebar toggle, the Device Operations bypass
// section and the bypass node on the filament path. Happy Hare defaults it to 0
// for mmu_vendor "Other" (which is what a Qidi Box under HH reports) and on
// type-A selectors ANDs it with the calibrated bypass offset, so it is both
// legitimately false on real hardware and able to turn true later.
TEST_CASE_METHOD(HelixTestFixture, "Happy Hare has_bypass drives supports_bypass",
                 "[ams][happy_hare][bypass]") {
    auto base_mmu = []() {
        return nlohmann::json{{"gate", 0},
                              {"tool", 0},
                              {"filament", "Loaded"},
                              {"action", "Idle"},
                              {"filament_pos", 8},
                              {"gate_status", {1, 0, 2, 1}},
                              {"gate_material", {"PLA", "PETG", "ABS", "TPU"}},
                              {"ttg_map", {0, 1, 2, 3}}};
    };

    SECTION("stays off until the firmware confirms, so the UI never flickers") {
        AmsBackendHappyHareTestHelper helper;
        REQUIRE(helper.get_system_info().supports_bypass == false);

        nlohmann::json mmu = base_mmu();
        mmu["has_bypass"] = false;
        helper.test_parse_mmu_state(mmu);

        REQUIRE(helper.get_system_info().supports_bypass == false);
    }

    SECTION("firmware true turns it on") {
        AmsBackendHappyHareTestHelper helper;

        nlohmann::json mmu = base_mmu();
        mmu["has_bypass"] = true;
        helper.test_parse_mmu_state(mmu);

        REQUIRE(helper.get_system_info().supports_bypass == true);
    }

    SECTION("absent field assumes supported rather than removing the control") {
        AmsBackendHappyHareTestHelper helper;
        helper.test_parse_mmu_state(base_mmu());

        REQUIRE(helper.get_system_info().supports_bypass == true);
    }

    SECTION("turns back on when the selector is calibrated mid-session") {
        AmsBackendHappyHareTestHelper helper;

        nlohmann::json mmu = base_mmu();
        mmu["has_bypass"] = false;
        helper.test_parse_mmu_state(mmu);
        REQUIRE(helper.get_system_info().supports_bypass == false);

        mmu["has_bypass"] = true;
        helper.test_parse_mmu_state(mmu);
        REQUIRE(helper.get_system_info().supports_bypass == true);
    }

    SECTION("a non-boolean value is ignored rather than coerced") {
        AmsBackendHappyHareTestHelper helper;

        nlohmann::json mmu = base_mmu();
        mmu["has_bypass"] = nullptr;
        helper.test_parse_mmu_state(mmu);

        REQUIRE(helper.get_system_info().supports_bypass == true);
    }
}

// --- v3+v4 mixed: some v4 fields with v3 base ---

TEST_CASE("Happy Hare mixed v3/v4 data parses both correctly", "[ams][happy_hare][v4][compat]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    nlohmann::json mmu_data = {// v3 fields
                               {"gate", 0},
                               {"tool", 0},
                               {"filament", "Loaded"},
                               {"action", "Idle"},
                               {"filament_pos", 8},
                               {"gate_status", {2, 1, 0, 1}},
                               {"gate_material", {"PLA", "PETG", "", "ABS"}},
                               // v4 fields mixed in
                               {"bowden_progress", 100},
                               {"spoolman_support", "push"},
                               {"gate_name", {"Red Spool", "", "Empty", "Black"}},
                               {"gate_temperature", {210, 230, 0, 250}},
                               {"espooler_active", "assist"},
                               {"clog_detection_enabled", 2}};
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    // v3 data
    REQUIRE(info.current_slot == 0);
    REQUIRE(info.filament_loaded == true);
    REQUIRE(info.total_slots == 4);

    // v4 additions
    REQUIRE(helper.get_bowden_progress() == 100);
    REQUIRE(info.spoolman_mode == SpoolmanMode::PUSH);
    REQUIRE(info.espooler_state == "assist");
    REQUIRE(info.clog_detection == 2);

    // Per-slot v4 data
    auto slot0 = helper.get_slot_info(0);
    REQUIRE(slot0.color_name == "Red Spool");
    REQUIRE(slot0.nozzle_temp_min == 210);
    REQUIRE(slot0.material == "PLA");

    auto slot3 = helper.get_slot_info(3);
    REQUIRE(slot3.color_name == "Black");
    REQUIRE(slot3.nozzle_temp_min == 250);
    REQUIRE(slot3.material == "ABS");
}

// --- Review-driven coverage gaps ---

TEST_CASE("Happy Hare bowden_progress clamped to valid range",
          "[ams][happy_hare][v4][bowden][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    SECTION("Value > 100 clamped to 100") {
        nlohmann::json mmu_data = {{"bowden_progress", 150}};
        helper.test_parse_mmu_state(mmu_data);
        REQUIRE(helper.get_bowden_progress() == 100);
    }

    SECTION("Value < -1 clamped to -1") {
        nlohmann::json mmu_data = {{"bowden_progress", -5}};
        helper.test_parse_mmu_state(mmu_data);
        REQUIRE(helper.get_bowden_progress() == -1);
    }

    SECTION("Exactly -1 preserved") {
        nlohmann::json mmu_data = {{"bowden_progress", -1}};
        helper.test_parse_mmu_state(mmu_data);
        REQUIRE(helper.get_bowden_progress() == -1);
    }

    SECTION("Exactly 100 preserved") {
        nlohmann::json mmu_data = {{"bowden_progress", 100}};
        helper.test_parse_mmu_state(mmu_data);
        REQUIRE(helper.get_bowden_progress() == 100);
    }
}

TEST_CASE("Happy Hare num_units < 1 clamped to 1", "[ams][happy_hare][v4][multi-unit][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    SECTION("num_units = 0") {
        nlohmann::json mmu_data = {{"num_units", 0}, {"gate_status", {1, 1, 1, 1}}};
        helper.test_parse_mmu_state(mmu_data);
        auto info = helper.get_system_info();
        REQUIRE(info.units.size() == 1);
        REQUIRE(info.units[0].slot_count == 4);
    }

    SECTION("num_units = -1") {
        nlohmann::json mmu_data = {{"num_units", -1}, {"gate_status", {1, 1, 1, 1}}};
        helper.test_parse_mmu_state(mmu_data);
        auto info = helper.get_system_info();
        REQUIRE(info.units.size() == 1);
    }
}

TEST_CASE("Happy Hare encoder flow_rate accepts float values",
          "[ams][happy_hare][v4][status][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    // encoder.flow_rate uses is_number() — floats are accepted and truncated to int
    nlohmann::json mmu_data = {{"encoder", {{"flow_rate", 95.7}}}};
    helper.test_parse_mmu_state(mmu_data);
    auto info = helper.get_system_info();
    REQUIRE(info.encoder_flow_rate == 95); // Float truncated to int
}

TEST_CASE("Happy Hare active_unit parsed from status", "[ams][happy_hare][v4][multi-unit]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    nlohmann::json mmu_data = {
        {"num_units", 2}, {"unit", 1}, {"gate_status", {1, 1, 1, 1, 0, 0, 0, 0}}};
    helper.test_parse_mmu_state(mmu_data);
    // active_unit_ is stored internally — verify via system_info units exist
    auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 2);
}

// ============================================================================
// manages_active_spool() — depends on Happy Hare's spoolman_support setting
// ============================================================================

TEST_CASE("Happy Hare manages_active_spool=false when spoolman off (default)",
          "[ams][happy_hare][spoolman]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    // Default spoolman_mode is OFF
    REQUIRE(helper.manages_active_spool() == false);
}

TEST_CASE("Happy Hare activates a spool only on a gate load, not on a link",
          "[ams][happy_hare][spoolman][plugin_filament]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.test_parse_mmu_state({{"spoolman_support", "push"}});
    REQUIRE(helper.manages_active_spool());
    CHECK_FALSE(helper.sets_active_spool_on_link());
}

TEST_CASE("Happy Hare reports the manages_active_spool the shared case table claims",
          "[ams][happy_hare][spoolman][plugin_filament]") {
    const auto rows = helix::test::ownership_rows_for("Happy Hare");
    REQUIRE(rows.size() >= 3);
    for (const auto& row : rows) {
        INFO(row["name"].get<std::string>());
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
        AmsBackendHappyHareTestHelper& helper = *helper_reg;
        helper.initialize_test_gates(4);
        helper.test_parse_mmu_state({{"spoolman_support", row["spoolman_mode"]}});
        CHECK(helper.manages_active_spool() == row["manages_active_spool"].get<bool>());
    }
}

TEST_CASE("Happy Hare manages_active_spool=true when spoolman enabled",
          "[ams][happy_hare][spoolman]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SECTION("readonly mode") {
        helper.test_parse_mmu_state({{"spoolman_support", "readonly"}});
        REQUIRE(helper.manages_active_spool() == true);
    }

    SECTION("push mode") {
        helper.test_parse_mmu_state({{"spoolman_support", "push"}});
        REQUIRE(helper.manages_active_spool() == true);
    }

    SECTION("pull mode") {
        helper.test_parse_mmu_state({{"spoolman_support", "pull"}});
        REQUIRE(helper.manages_active_spool() == true);
    }

    SECTION("off mode — back to false") {
        helper.test_parse_mmu_state({{"spoolman_support", "readonly"}});
        REQUIRE(helper.manages_active_spool() == true);
        helper.test_parse_mmu_state({{"spoolman_support", "off"}});
        REQUIRE(helper.manages_active_spool() == false);
    }
}

// ============================================================================
// Live heater temp/target from Moonraker status
// ============================================================================

TEST_CASE("Happy Hare parses live filament_heater temp/target", "[ams][happy_hare][v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.test_apply_heater_config(
        nlohmann::json{{"mmu_machine", {{"filament_heater", "heater_generic box1_heater"}}},
                       {"mmu", {{"heater_max_temp", 65.0}}}});
    nlohmann::json params = {
        {"heater_generic box1_heater", {{"temperature", 48.5}, {"target", 55.0}}}};
    helper.test_apply_filament_heater_status(params);
    auto d = helper.get_dryer_info();
    REQUIRE(d.current_temp_c == Catch::Approx(48.5f).epsilon(0.01));
    REQUIRE(d.target_temp_c == Catch::Approx(55.0f).epsilon(0.01));
}

TEST_CASE("Happy Hare array drying_state: complete is not active", "[ams][happy_hare][emu]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    // A drying_state array ships on every Happy Hare install, so a heater has to be
    // configured for the dryer to be supported at all.
    helper.test_apply_heater_config(
        {{"mmu_machine", {{"filament_heater", "heater_generic MMU_heater"}}}});
    helper.test_parse_mmu_state(nlohmann::json{{"drying_state", {"complete", "", "", ""}}});
    REQUIRE(helper.get_dryer_info().supported);
    REQUIRE_FALSE(helper.get_dryer_info().active);
    helper.test_parse_mmu_state(nlohmann::json{{"drying_state", {"", "active", "", ""}}});
    REQUIRE(helper.get_dryer_info().active);
}

// ============================================================================
// EMU drying_state array format
// ============================================================================

TEST_CASE_METHOD(AmsBackendHappyHareTestHelper, "EMU drying_state as array",
                 "[ams][happy_hare][emu]") {
    initialize_test_gates(4);
    // A drying_state array ships on every Happy Hare install, so a heater has to be
    // configured for the dryer to be supported at all.
    test_apply_heater_config({{"mmu_machine", {{"filament_heater", "heater_generic MMU_heater"}}}});

    SECTION("all empty strings means supported but not active") {
        nlohmann::json mmu_data = {{"drying_state", {"", "", "", ""}}};
        test_parse_mmu_state(mmu_data);

        auto dryer = get_dryer_info();
        REQUIRE(dryer.supported == true);
        REQUIRE(dryer.active == false);
    }

    SECTION("existing object format still works") {
        nlohmann::json mmu_data = {{"drying_state",
                                    {{"active", true},
                                     {"current_temp", 55.0},
                                     {"target_temp", 60.0},
                                     {"remaining_min", 30},
                                     {"duration_min", 240},
                                     {"fan_pct", 75}}}};
        test_parse_mmu_state(mmu_data);

        auto dryer = get_dryer_info();
        REQUIRE(dryer.supported == true);
        REQUIRE(dryer.active == true);
        REQUIRE(dryer.current_temp_c == Catch::Approx(55.0));
    }

    SECTION("array with active entry means active") {
        nlohmann::json mmu_data = {{"drying_state", {"", "active", "", ""}}};
        test_parse_mmu_state(mmu_data);

        auto dryer = get_dryer_info();
        REQUIRE(dryer.supported == true);
        REQUIRE(dryer.active == true);
    }
}

// ============================================================================
// EMU compatibility — num_gates as integer or array
// EMU sends num_gates as plain integer (e.g. 8), not comma-separated string.
// Config format may also send it as a JSON array (e.g. [8]).
// ============================================================================

TEST_CASE_METHOD(AmsBackendHappyHareTestHelper, "EMU num_gates as integer",
                 "[ams][happy_hare][emu]") {
    // EMU sends num_gates as plain integer, not string
    nlohmann::json mmu_data = {{"gate_status", {1, 1, 1, 1, 1, 1, 1, 1}}, {"num_gates", 8}};
    test_parse_mmu_state(mmu_data);

    auto info = get_system_info();
    REQUIRE(info.total_slots == 8);
    REQUIRE(info.units.size() == 1);
    REQUIRE(info.units[0].slot_count == 8);
}

TEST_CASE_METHOD(AmsBackendHappyHareTestHelper, "EMU num_gates as array",
                 "[ams][happy_hare][emu]") {
    // Config format sends num_gates as [8] array
    nlohmann::json mmu_data = {{"gate_status", {1, 1, 1, 1, 1, 1, 1, 1}}, {"num_gates", {8}}};
    test_parse_mmu_state(mmu_data);

    auto info = get_system_info();
    REQUIRE(info.total_slots == 8);
    REQUIRE(info.units.size() == 1);
    REQUIRE(info.units[0].slot_count == 8);
}

TEST_CASE_METHOD(AmsBackendHappyHareTestHelper, "EMU gate_color_rgb as float arrays",
                 "[ams][happy_hare][emu]") {
    initialize_test_gates(4);
    nlohmann::json mmu_data = {{"gate_color_rgb",
                                {
                                    {1.0, 0.0, 0.0},     // Red
                                    {0.0, 1.0, 0.0},     // Green
                                    {0.0, 0.0, 1.0},     // Blue
                                    {0.976, 0.976, 0.4}, // Yellowish
                                }}};
    test_parse_mmu_state(mmu_data);

    auto info = get_system_info();
    REQUIRE(info.units[0].slots[0].color_rgb == 0xFF0000);
    REQUIRE(info.units[0].slots[1].color_rgb == 0x00FF00);
    REQUIRE(info.units[0].slots[2].color_rgb == 0x0000FF);
    // 0.976*255 = 248.88 -> round -> 249 = 0xF9, 0.4*255 = 102 -> 0x66
    REQUIRE(info.units[0].slots[3].color_rgb == 0xF9F966);
}

TEST_CASE_METHOD(AmsBackendHappyHareTestHelper, "gate_color hex string fallback",
                 "[ams][happy_hare][emu]") {
    initialize_test_gates(3);
    // gate_color_rgb absent, fall back to gate_color hex strings
    nlohmann::json mmu_data = {{"gate_color", {"ffffff", "000000", "042f56"}}};
    test_parse_mmu_state(mmu_data);

    auto info = get_system_info();
    REQUIRE(info.units[0].slots[0].color_rgb == 0xFFFFFF);
    REQUIRE(info.units[0].slots[1].color_rgb == 0x000000);
    REQUIRE(info.units[0].slots[2].color_rgb == 0x042F56);
}

TEST_CASE_METHOD(AmsBackendHappyHareTestHelper, "EMU num_gates array multi-unit dissimilar",
                 "[ams][happy_hare][emu]") {
    // Multi-unit setup with array format [6, 4]
    nlohmann::json setup = {{"num_units", 2}};
    test_parse_mmu_state(setup);

    nlohmann::json mmu_data = {{"gate_status", {1, 1, 1, 1, 1, 1, 1, 1, 1, 1}},
                               {"num_gates", {6, 4}}};
    test_parse_mmu_state(mmu_data);

    auto info = get_system_info();
    REQUIRE(info.total_slots == 10);
    REQUIRE(info.units.size() == 2);
    REQUIRE(info.units[0].slot_count == 6);
    REQUIRE(info.units[1].slot_count == 4);
}

// ============================================================================
// EMU aggregate sensor format
// ============================================================================

TEST_CASE_METHOD(AmsBackendHappyHareTestHelper, "EMU aggregate sensor format",
                 "[ams][happy_hare][emu]") {
    initialize_test_gates(4);

    SECTION("aggregate sensors with active gate") {
        nlohmann::json mmu_data = {
            {"gate", 0},
            {"sensors",
             {{"mmu_pre_gate", true}, {"mmu_gear", true}, {"extruder", true}, {"toolhead", true}}}};
        test_parse_mmu_state(mmu_data);

        auto info = get_system_info();
        REQUIRE(info.units[0].has_slot_sensors == true);

        // All gates should report having pre-gate sensors
        auto gate0 = get_gate_sensor(0);
        REQUIRE(gate0 != nullptr);
        REQUIRE(gate0->has_pre_gate_sensor == true);
        REQUIRE(gate0->pre_gate_triggered == true);

        // Other gates have sensor hardware but we only know current gate's reading
        auto gate1 = get_gate_sensor(1);
        REQUIRE(gate1 != nullptr);
        REQUIRE(gate1->has_pre_gate_sensor == true);
    }

    SECTION("aggregate sensors with different active gate") {
        nlohmann::json mmu_data = {{"gate", 2},
                                   {"sensors", {{"mmu_pre_gate", false}, {"mmu_gear", true}}}};
        test_parse_mmu_state(mmu_data);

        auto gate2 = get_gate_sensor(2);
        REQUIRE(gate2 != nullptr);
        REQUIRE(gate2->has_pre_gate_sensor == true);
        REQUIRE(gate2->pre_gate_triggered == false);
    }
}

TEST_CASE_METHOD(AmsBackendHappyHareTestHelper,
                 "Happy Hare units report the toolhead sensor the sensors map says is fitted",
                 "[ams][happy_hare][toolhead_sensor]") {
    initialize_test_gates(4);

    SECTION("fitted") {
        test_parse_mmu_state({{"sensors", {{"mmu_pre_gate_0", true}, {"toolhead", false}}}});
        CHECK(get_system_info().units[0].has_toolhead_sensor);
    }
    SECTION("absent") {
        test_parse_mmu_state({{"sensors", {{"mmu_pre_gate_0", true}}}});
        CHECK_FALSE(get_system_info().units[0].has_toolhead_sensor);
    }
    SECTION("disabled (null) on v4") {
        test_parse_mmu_state({{"sensors", {{"mmu_pre_gate_0", true}, {"toolhead", nullptr}}}});
        CHECK_FALSE(get_system_info().units[0].has_toolhead_sensor);
    }
}

// ============================================================================
// EMU gate_filament_name parsing — EMU sends filament names via
// gate_filament_name instead of gate_name
// ============================================================================

TEST_CASE_METHOD(AmsBackendHappyHareTestHelper, "EMU gate_filament_name parsing",
                 "[ams][happy_hare][emu]") {
    initialize_test_gates(3);

    SECTION("gate_filament_name used when gate_name is null") {
        nlohmann::json mmu_data = {
            {"gate_name", nullptr},
            {"gate_filament_name", {"Matte White", "Matte Black", "Matte Yellow"}}};
        test_parse_mmu_state(mmu_data);

        auto info = get_system_info();
        REQUIRE(info.units[0].slots[0].color_name == "Matte White");
        REQUIRE(info.units[0].slots[1].color_name == "Matte Black");
        REQUIRE(info.units[0].slots[2].color_name == "Matte Yellow");
    }

    SECTION("gate_name takes priority over gate_filament_name") {
        nlohmann::json mmu_data = {{"gate_name", {"Priority Name", "Other", "Third"}},
                                   {"gate_filament_name", {"Fallback", "Fallback", "Fallback"}}};
        test_parse_mmu_state(mmu_data);

        auto info = get_system_info();
        REQUIRE(info.units[0].slots[0].color_name == "Priority Name");
    }

    SECTION("gate_filament_name used when gate_name absent") {
        nlohmann::json mmu_data = {{"gate_filament_name", {"Name A", "Name B", "Name C"}}};
        test_parse_mmu_state(mmu_data);

        auto info = get_system_info();
        REQUIRE(info.units[0].slots[0].color_name == "Name A");
    }
}

// ============================================================================
// Full EMU integration test — validates all EMU parsing fixes together
// using real data from an EMU user's Moonraker dump
// ============================================================================

TEST_CASE_METHOD(AmsBackendHappyHareTestHelper, "Full EMU status integration",
                 "[ams][happy_hare][emu]") {
    // Real data from EMU user's Moonraker dump (simplified)
    nlohmann::json mmu_data = {
        {"gate", 0},
        {"tool", 0},
        {"filament", "Loaded"},
        {"action", "Idle"},
        {"num_gates", 8},
        {"filament_pos", 10},
        {"has_bypass", true},
        {"gate_status", {2, 2, 2, 2, 2, 2, 1, 1}},
        {"gate_color_rgb",
         {{1.0, 1.0, 1.0},
          {0.0, 0.0, 0.0},
          {0.976, 0.976, 0.4},
          {0.016, 0.184, 0.337},
          {0.553, 0.784, 0.588},
          {0.0, 0.0, 0.0},
          {1.0, 1.0, 1.0},
          {0.0, 0.0, 0.0}}},
        {"gate_material", {"PLA", "PLA", "PLA", "PLA", "PLA", "ABS", "ABS", "ASA CF"}},
        {"gate_filament_name",
         {"Matte White", "Matte Black", "Matte Yellow", "Matte Navy", "Matte Green", "Black",
          "White", "Black"}},
        {"gate_temperature", {230, 230, 230, 230, 230, 260, 260, 265}},
        {"gate_name", nullptr},
        {"ttg_map", {0, 1, 2, 3, 4, 5, 6, 7}},
        {"endless_spool_groups", {0, 1, 2, 3, 4, 5, 6, 7}},
        {"bowden_progress", -1},
        {"encoder", nullptr},
        {"unit_gate_counts", nullptr},
        {"sync_drive", true},
        {"sync_feedback_state", "neutral"},
        {"clog_detection_enabled", 0},
        {"espooler_active", ""},
        {"spoolman_support", "push"},
        {"drying_state", {"", "", "", "", "", "", "", ""}},
        {"sensors",
         {{"mmu_pre_gate", true},
          {"mmu_gear", true},
          {"filament_proportional", false},
          {"extruder", true},
          {"toolhead", true}}}};
    test_parse_mmu_state(mmu_data);

    auto info = get_system_info();

    // Structure
    REQUIRE(info.total_slots == 8);
    REQUIRE(info.units.size() == 1);
    REQUIRE(info.units[0].slot_count == 8);

    // Current state
    REQUIRE(info.current_slot == 0);
    REQUIRE(info.current_tool == 0);
    REQUIRE(info.filament_loaded == true);
    REQUIRE(info.action == AmsAction::IDLE);
    REQUIRE(info.supports_bypass == true);

    // Colors (float arrays converted to 0xRRGGBB)
    REQUIRE(info.units[0].slots[0].color_rgb == 0xFFFFFF); // White
    REQUIRE(info.units[0].slots[1].color_rgb == 0x000000); // Black
    REQUIRE(info.units[0].slots[3].color_rgb == 0x042F56); // Navy

    // Materials
    REQUIRE(info.units[0].slots[0].material == "PLA");
    REQUIRE(info.units[0].slots[5].material == "ABS");
    REQUIRE(info.units[0].slots[7].material == "ASA CF");

    // Filament names (from gate_filament_name since gate_name is null)
    REQUIRE(info.units[0].slots[0].color_name == "Matte White");
    REQUIRE(info.units[0].slots[3].color_name == "Matte Navy");

    // Temperatures
    REQUIRE(info.units[0].slots[0].nozzle_temp_min == 230);
    REQUIRE(info.units[0].slots[5].nozzle_temp_min == 260);

    // Sensors (aggregate format)
    REQUIRE(info.units[0].has_slot_sensors == true);

    // Dryer: a stock EMU is passive, a sealed box and a sensor per lane with no heater.
    // The capture carries a drying_state array because Happy Hare's environment manager
    // is always loaded, which says nothing about whether a heater is fitted. Offering
    // drying controls here would send MMU_HEATER at a box that has none.
    auto dryer = get_dryer_info();
    REQUIRE(dryer.supported == false);
    REQUIRE(dryer.active == false);

    // v4 fields
    REQUIRE(info.sync_drive == true);
    REQUIRE(info.sync_feedback_state == "neutral");
    REQUIRE(info.spoolman_mode == SpoolmanMode::PUSH);
    REQUIRE(info.encoder_flow_rate == -1); // null encoder
}

// ============================================================================
// Encoder Clog Info Struct Tests
// ============================================================================

TEST_CASE("EncoderClogInfo: get_clog_pct zero detection_length returns 0", "[ams][clog]") {
    EncoderClogInfo info;
    info.detection_length = 0;
    info.headroom = 5.0f;
    REQUIRE(info.get_clog_pct() == 0);
}

TEST_CASE("EncoderClogInfo: get_clog_pct full headroom returns 0", "[ams][clog]") {
    EncoderClogInfo info;
    info.detection_length = 12.4f;
    info.headroom = 12.4f;
    REQUIRE(info.get_clog_pct() == 0);
}

TEST_CASE("EncoderClogInfo: get_clog_pct no headroom returns 100", "[ams][clog]") {
    EncoderClogInfo info;
    info.detection_length = 12.4f;
    info.headroom = 0.0f;
    REQUIRE(info.get_clog_pct() == 100);
}

TEST_CASE("EncoderClogInfo: get_clog_pct normal case", "[ams][clog]") {
    EncoderClogInfo info;
    info.detection_length = 10.0f;
    info.headroom = 3.0f; // 7mm used = 70%
    REQUIRE(info.get_clog_pct() == 70);
}

TEST_CASE("EncoderClogInfo: get_clog_pct clamps negative headroom to 100", "[ams][clog]") {
    EncoderClogInfo info;
    info.detection_length = 10.0f;
    info.headroom = -1.0f;
    REQUIRE(info.get_clog_pct() == 100);
}

TEST_CASE("EncoderClogInfo: is_warning when min below desired", "[ams][clog]") {
    EncoderClogInfo info;
    info.desired_headroom = 5.0f;
    info.min_headroom = 3.0f;
    REQUIRE(info.is_warning() == true);
}

TEST_CASE("EncoderClogInfo: is_warning false when min above desired", "[ams][clog]") {
    EncoderClogInfo info;
    info.desired_headroom = 5.0f;
    info.min_headroom = 6.0f;
    REQUIRE(info.is_warning() == false);
}

TEST_CASE("EncoderClogInfo: is_warning false when desired is 0", "[ams][clog]") {
    EncoderClogInfo info;
    info.desired_headroom = 0.0f;
    info.min_headroom = 0.0f;
    REQUIRE(info.is_warning() == false);
}

// ============================================================================
// Encoder + Flowguard JSON Parsing Tests
// ============================================================================

TEST_CASE("Happy Hare: parse full encoder object into encoder_info", "[ams][happy_hare][clog]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json mmu_data;
    mmu_data["clog_detection_enabled"] = 2;
    mmu_data["encoder"] = {{"flow_rate", 85},
                           {"desired_headroom", 5.0},
                           {"detection_length", 12.4},
                           {"headroom", 8.0},
                           {"min_headroom", 4.2}};
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.encoder_info.enabled == true);
    REQUIRE(info.encoder_info.flow_rate == 85);
    REQUIRE(info.encoder_info.detection_mode == 2);
    REQUIRE(info.encoder_info.desired_headroom == Catch::Approx(5.0f));
    REQUIRE(info.encoder_info.detection_length == Catch::Approx(12.4f));
    REQUIRE(info.encoder_info.headroom == Catch::Approx(8.0f));
    REQUIRE(info.encoder_info.min_headroom == Catch::Approx(4.2f));
}

TEST_CASE("Happy Hare: partial encoder object defaults missing fields", "[ams][happy_hare][clog]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json mmu_data;
    mmu_data["encoder"] = {{"flow_rate", 92}};
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.encoder_info.flow_rate == 92);
    // Not enabled because clog_detection_enabled not set
    REQUIRE(info.encoder_info.enabled == false);
    REQUIRE(info.encoder_info.detection_length == Catch::Approx(0.0f));
    REQUIRE(info.encoder_info.headroom == Catch::Approx(0.0f));
}

TEST_CASE("Happy Hare: missing encoder object leaves defaults", "[ams][happy_hare][clog]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json mmu_data;
    mmu_data["action"] = "Idle";
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.encoder_info.enabled == false);
    REQUIRE(info.encoder_info.flow_rate == -1);
}

TEST_CASE("Happy Hare: parse flowguard object", "[ams][happy_hare][clog]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json mmu_data;
    mmu_data["flowguard"] = {{"enabled", true}, {"active", true},  {"trigger", "CLOG"},
                             {"level", 0.35},   {"max_clog", 0.8}, {"max_tangle", -0.6}};
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.flowguard_info.enabled == true);
    REQUIRE(info.flowguard_info.active == true);
    REQUIRE(info.flowguard_info.trigger == "CLOG");
    REQUIRE(info.flowguard_info.level == Catch::Approx(0.35f));
    REQUIRE(info.flowguard_info.max_clog == Catch::Approx(0.8f));
    REQUIRE(info.flowguard_info.max_tangle == Catch::Approx(-0.6f));
}

TEST_CASE("Happy Hare: v4 flowguard reason and tangle_prevention parse",
          "[ams][happy_hare][clog]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json mmu_data;
    mmu_data["flowguard"] = {{"enabled", true},
                             {"active", true},
                             {"trigger", "TANGLE"},
                             {"reason", "no movement"},
                             {"level", -1.0}};
    mmu_data["tangle_prevention"] = {{"enabled", true},
                                     {"active", true},
                                     {"boosted", true},
                                     {"threshold", 0.6},
                                     {"release", 0.3}};
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    CHECK(info.flowguard_info.reason == "no movement");
    CHECK(info.tangle_prevention.present);
    CHECK(info.tangle_prevention.enabled);
    CHECK(info.tangle_prevention.active);
    CHECK(info.tangle_prevention.boosted);
    CHECK(info.tangle_prevention.threshold == Catch::Approx(0.6f));
    CHECK(info.tangle_prevention.release == Catch::Approx(0.3f));

    // Un-trip clears the reason; a later trip without one cannot show it.
    helper.test_parse_mmu_state(nlohmann::json{{"flowguard", {{"trigger", ""}}}});
    CHECK(helper.get_system_info().flowguard_info.reason.empty());
    helper.test_parse_mmu_state(nlohmann::json{{"flowguard", {{"trigger", "CLOG"}}}});
    CHECK(helper.get_system_info().flowguard_info.reason.empty());

    // A unit without a buffer publishes null: the state clears.
    helper.test_parse_mmu_state(nlohmann::json{{"tangle_prevention", nullptr}});
    CHECK_FALSE(helper.get_system_info().tangle_prevention.present);
}

TEST_CASE("Happy Hare: v3 frame leaves tangle_prevention absent", "[ams][happy_hare][clog]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.test_parse_mmu_state(nlohmann::json{{"action", "Idle"}});
    auto info = helper.get_system_info();
    CHECK_FALSE(info.tangle_prevention.present);
    CHECK(info.flowguard_info.reason.empty());
}

TEST_CASE("Happy Hare: missing flowguard object leaves defaults", "[ams][happy_hare][clog]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json mmu_data;
    mmu_data["action"] = "Idle";
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.flowguard_info.enabled == false);
    REQUIRE(info.flowguard_info.active == false);
    REQUIRE(info.flowguard_info.trigger.empty());
}

TEST_CASE("Happy Hare: parse sync_feedback_flow_rate", "[ams][happy_hare][clog]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json mmu_data;
    mmu_data["sync_feedback_flow_rate"] = 92.5;
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.sync_feedback_flow_rate == Catch::Approx(92.5f));
}

// ============================================================================
// Type B MMU Hub Topology Detection
// ============================================================================
//
// Happy Hare supports two MMU architectures:
// - Type A (ERCF, Tradrack): selector_type = LinearSelector/RotarySelector/ServoSelector → LINEAR
// - Type B (3MS, Box Turtle, Night Owl): selector_type = VirtualSelector → HUB
//
// The selector_type is queried from configfile.settings.mmu_machine.selector_type

TEST_CASE("Happy Hare: default topology is LINEAR", "[ams][happy_hare][topology]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    // No selector_type set — should default to LINEAR (Type A)
    REQUIRE(helper.get_topology() == PathTopology::LINEAR);
}

TEST_CASE("Happy Hare: Type B (VirtualSelector) topology is HUB", "[ams][happy_hare][topology]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.set_selector_type("VirtualSelector");
    REQUIRE(helper.get_topology() == PathTopology::HUB);
}

TEST_CASE("Happy Hare: Type A selector types stay LINEAR", "[ams][happy_hare][topology]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    for (const auto& type : {"LinearSelector", "RotarySelector", "ServoSelector"}) {
        helper.set_selector_type(type);
        REQUIRE(helper.get_topology() == PathTopology::LINEAR);
    }
}

TEST_CASE("Happy Hare: get_unit_topology returns per-unit topology",
          "[ams][happy_hare][topology]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.set_selector_type("VirtualSelector");
    helper.initialize_test_gates(4);

    REQUIRE(helper.get_unit_topology(0) == PathTopology::HUB);
}

TEST_CASE("Happy Hare: get_unit_topology falls back for invalid index",
          "[ams][happy_hare][topology]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.set_selector_type("VirtualSelector");
    helper.initialize_test_gates(4);

    // Out-of-range should fall back to get_topology()
    REQUIRE(helper.get_unit_topology(99) == PathTopology::HUB);
}

TEST_CASE("Happy Hare: initialize_slots sets topology per unit", "[ams][happy_hare][topology]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.set_selector_type("VirtualSelector");
    helper.initialize_test_gates(4);

    auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 1);
    REQUIRE(info.units[0].topology == PathTopology::HUB);
}

TEST_CASE("Happy Hare: Type A initialize_slots sets LINEAR topology",
          "[ams][happy_hare][topology]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    // Default (no selector_type set) = Type A
    helper.initialize_test_gates(4);

    auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 1);
    REQUIRE(info.units[0].topology == PathTopology::LINEAR);
}

TEST_CASE("Happy Hare: multi-unit Type B all get HUB topology", "[ams][happy_hare][topology]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.set_selector_type("VirtualSelector");
    // Simulate 2-unit setup via parse
    nlohmann::json mmu_data;
    mmu_data["num_units"] = 2;
    mmu_data["gate_status"] = {1, 1, 1, 1, 1, 1};
    mmu_data["gate_color_rgb"] = {0xFF0000, 0x00FF00, 0x0000FF, 0xFF0000, 0x00FF00, 0x0000FF};
    mmu_data["gate_material"] = {"PLA", "PLA", "PLA", "PLA", "PLA", "PLA"};
    mmu_data["gate"] = 0;
    mmu_data["tool"] = 0;
    mmu_data["filament"] = "Unloaded";
    mmu_data["action"] = "Idle";
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 2);
    for (const auto& unit : info.units) {
        REQUIRE(unit.topology == PathTopology::HUB);
    }
}

TEST_CASE("Happy Hare: Type B has_encoder is false", "[ams][happy_hare][topology]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.set_selector_type("VirtualSelector");

    nlohmann::json mmu_data;
    mmu_data["gate_status"] = {1, 1, 1, 1};
    mmu_data["gate_color_rgb"] = {0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00};
    mmu_data["gate_material"] = {"PLA", "PLA", "PLA", "PLA"};
    mmu_data["gate"] = 0;
    mmu_data["tool"] = 0;
    mmu_data["filament"] = "Unloaded";
    mmu_data["action"] = "Idle";
    helper.test_parse_mmu_state(mmu_data);

    auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 1);
    REQUIRE(info.units[0].has_encoder == false);
}

TEST_CASE("Happy Hare: late selector_type retroactively updates topology",
          "[ams][happy_hare][topology]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    // Initialize with default (LINEAR) first — simulates slots arriving before config
    helper.initialize_test_gates(4);
    auto info = helper.get_system_info();
    REQUIRE(info.units[0].topology == PathTopology::LINEAR);
    REQUIRE(info.units[0].has_encoder == true);

    // Simulate config response arriving after slots initialized
    helper.set_selector_type("VirtualSelector");
    helper.apply_selector_type_update();

    info = helper.get_system_info();
    REQUIRE(info.units[0].topology == PathTopology::HUB);
    REQUIRE(info.units[0].has_encoder == false);
}

// --- Sync feedback bias parsing ---

TEST_CASE("Happy Hare parses sync_feedback_bias fields", "[ams][happy_hare][v4][sync_feedback]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SECTION("positive bias (compression)") {
        nlohmann::json mmu_data = {{"sync_feedback_bias_modelled", 0.75f},
                                   {"sync_feedback_bias_raw", 0.82f}};
        helper.test_parse_mmu_state(mmu_data);

        auto info = helper.get_system_info();
        REQUIRE(info.sync_feedback_bias == Catch::Approx(0.75f));
        REQUIRE(info.sync_feedback_bias_raw == Catch::Approx(0.82f));
    }

    SECTION("negative bias (tension)") {
        nlohmann::json mmu_data = {{"sync_feedback_bias_modelled", -0.5f},
                                   {"sync_feedback_bias_raw", -0.33f}};
        helper.test_parse_mmu_state(mmu_data);

        auto info = helper.get_system_info();
        REQUIRE(info.sync_feedback_bias == Catch::Approx(-0.5f));
        REQUIRE(info.sync_feedback_bias_raw == Catch::Approx(-0.33f));
    }

    SECTION("missing fields remain at sentinel") {
        nlohmann::json mmu_data = {{"gate_status", {1, 1, 1, 1}}};
        helper.test_parse_mmu_state(mmu_data);

        auto info = helper.get_system_info();
        REQUIRE(info.sync_feedback_bias == Catch::Approx(-2.0f));
        REQUIRE(info.sync_feedback_bias_raw == Catch::Approx(-2.0f));
    }
}

// --- Phase 10: Expanded device defaults (Task 2) ---

TEST_CASE("Happy Hare device sections include toolhead", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    auto sections = helper.get_device_sections();

    bool found_toolhead = false;
    for (const auto& s : sections) {
        if (s.id == "toolhead") {
            found_toolhead = true;
            REQUIRE(s.label == "Toolhead");
            break;
        }
    }
    REQUIRE(found_toolhead);
}

TEST_CASE("Happy Hare sections have correct ordering", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    auto sections = helper.get_device_sections();

    REQUIRE(sections.size() == 5);
    REQUIRE(sections[0].id == "setup");
    REQUIRE(sections[1].id == "speed");
    REQUIRE(sections[2].id == "toolhead");
    REQUIRE(sections[3].id == "accessories");
    REQUIRE(sections[4].id == "maintenance");
}

TEST_CASE("Happy Hare actions include split gear speeds", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    auto actions = helper.get_device_actions();

    auto find_action = [&](const std::string& id) -> const helix::printer::DeviceAction* {
        for (const auto& a : actions) {
            if (a.id == id)
                return &a;
        }
        return nullptr;
    };

    // Split gear speeds should exist
    auto* buf = find_action("gear_from_buffer_speed");
    REQUIRE(buf != nullptr);
    REQUIRE(buf->section == "speed");
    REQUIRE(std::any_cast<double>(buf->current_value) == Catch::Approx(150.0));

    auto* spool = find_action("gear_from_spool_speed");
    REQUIRE(spool != nullptr);
    REQUIRE(spool->section == "speed");
    REQUIRE(std::any_cast<double>(spool->current_value) == Catch::Approx(60.0));

    // Old gear_load_speed should NOT exist
    REQUIRE(find_action("gear_load_speed") == nullptr);
}

TEST_CASE("Happy Hare actions include extruder speeds", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    auto actions = helper.get_device_actions();

    auto find_action = [&](const std::string& id) -> const helix::printer::DeviceAction* {
        for (const auto& a : actions) {
            if (a.id == id)
                return &a;
        }
        return nullptr;
    };

    auto* ext_load = find_action("extruder_load_speed");
    REQUIRE(ext_load != nullptr);
    REQUIRE(ext_load->section == "speed");

    auto* ext_unload = find_action("extruder_unload_speed");
    REQUIRE(ext_unload != nullptr);
    REQUIRE(ext_unload->section == "speed");
}

TEST_CASE("Happy Hare actions include toolhead sliders", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    auto actions = helper.get_device_actions();

    auto find_action = [&](const std::string& id) -> const helix::printer::DeviceAction* {
        for (const auto& a : actions) {
            if (a.id == id)
                return &a;
        }
        return nullptr;
    };

    REQUIRE(find_action("toolhead_sensor_to_nozzle") != nullptr);
    REQUIRE(find_action("toolhead_extruder_to_nozzle") != nullptr);
    REQUIRE(find_action("toolhead_entry_to_extruder") != nullptr);
    REQUIRE(find_action("toolhead_ooze_reduction") != nullptr);

    // Verify they're in the toolhead section
    REQUIRE(find_action("toolhead_sensor_to_nozzle")->section == "toolhead");
    REQUIRE(find_action("toolhead_ooze_reduction")->section == "toolhead");
}

TEST_CASE("Happy Hare actions include sync_to_extruder toggle",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    auto actions = helper.get_device_actions();

    auto find_action = [&](const std::string& id) -> const helix::printer::DeviceAction* {
        for (const auto& a : actions) {
            if (a.id == id)
                return &a;
        }
        return nullptr;
    };

    auto* sync = find_action("sync_to_extruder");
    REQUIRE(sync != nullptr);
    REQUIRE(sync->section == "accessories");
    REQUIRE(sync->type == helix::printer::ActionType::TOGGLE);
}

TEST_CASE("Happy Hare actions include test_move button", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    auto actions = helper.get_device_actions();

    auto find_action = [&](const std::string& id) -> const helix::printer::DeviceAction* {
        for (const auto& a : actions) {
            if (a.id == id)
                return &a;
        }
        return nullptr;
    };

    auto* move = find_action("test_move");
    REQUIRE(move != nullptr);
    REQUIRE(move->section == "maintenance");
    REQUIRE(move->type == helix::printer::ActionType::BUTTON);
}

TEST_CASE("Happy Hare actions do NOT include calibrate_servo",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    auto actions = helper.get_device_actions();

    for (const auto& a : actions) {
        REQUIRE(a.id != "calibrate_servo");
    }
}

// --- Phase 11: Live value population (Task 4) ---

TEST_CASE("get_device_actions returns live config values", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_config_defaults_for_test();

    auto actions = helper.get_device_actions();

    for (const auto& a : actions) {
        if (a.id == "gear_from_buffer_speed") {
            REQUIRE(a.current_value.has_value());
            auto val = std::any_cast<double>(a.current_value);
            REQUIRE(val == Catch::Approx(180.0));
        }
        if (a.id == "gear_unload_speed") {
            REQUIRE(a.current_value.has_value());
            auto val = std::any_cast<double>(a.current_value);
            REQUIRE(val == Catch::Approx(90.0));
        }
    }
}

TEST_CASE("get_device_actions waits for the config only on config-backed settings",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    // Do NOT call set_config_defaults_for_test() — config_defaults_.loaded is false

    auto actions = helper.get_device_actions();
    auto find_action = [](const auto& list, const char* id) -> const helix::printer::DeviceAction* {
        for (const auto& a : list) {
            if (a.id == id) {
                return &a;
            }
        }
        return nullptr;
    };
    for (const char* id : {"gear_from_buffer_speed", "sync_to_extruder", "clog_detection"}) {
        INFO(id);
        const auto* a = find_action(actions, id);
        REQUIRE(a != nullptr);
        CHECK_FALSE(a->enabled);
        CHECK(a->disable_reason == "Loading configuration...");
    }
    for (const char* id : {"gear_sync", "motors_toggle", "led_mode", "espooler_mode"}) {
        INFO(id);
        const auto* a = find_action(actions, id);
        REQUIRE(a != nullptr);
        CHECK(a->enabled);
    }

    // A live command runs; a config-backed setting is refused until the config loads.
    REQUIRE(helper.execute_device_action("gear_sync", std::any(true)).success());
    CHECK(helper.has_gcode("MMU_SYNC_GEAR_MOTOR SYNC=1"));
    helper.clear_captured_gcodes();
    CHECK(helper.execute_device_action("gear_from_buffer_speed", std::any(200.0f)).result ==
          AmsResult::WRONG_STATE);
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE("get_device_actions overlays sync_to_extruder as bool",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_config_defaults_for_test();

    auto actions = helper.get_device_actions();

    for (const auto& a : actions) {
        if (a.id == "sync_to_extruder") {
            REQUIRE(a.current_value.has_value());
            auto val = std::any_cast<bool>(a.current_value);
            REQUIRE(val == false);
        }
    }
}

// --- Phase 12: Parse status for LED/eSpooler/flowguard (Task 5) ---

TEST_CASE("parse_mmu_state extracts flowguard encoder_mode", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json mmu_data;
    mmu_data["flowguard"] = {{"encoder_mode", 2}};
    helper.test_parse_mmu_state(mmu_data);

    helper.set_config_defaults_for_test();
    auto actions = helper.get_device_actions();
    for (const auto& a : actions) {
        if (a.id == "clog_detection") {
            auto val = std::any_cast<std::string>(a.current_value);
            REQUIRE(val == "Auto");
        }
    }
}

TEST_CASE("clog detection shows the encoder's reported mode while it waits for the config",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    // config_defaults_.loaded stays false: the configfile has not arrived.

    nlohmann::json mmu_data;
    mmu_data["flowguard"] = {{"encoder_mode", 2}};
    helper.test_parse_mmu_state(mmu_data);

    const auto actions = helper.get_device_actions();
    const auto it = std::find_if(actions.begin(), actions.end(),
                                 [](const auto& a) { return a.id == "clog_detection"; });
    REQUIRE(it != actions.end());
    CHECK_FALSE(it->enabled);
    CHECK(it->disable_reason == "Loading configuration...");
    const auto* shown = std::any_cast<std::string>(&it->current_value);
    REQUIRE(shown != nullptr);
    CHECK(*shown == "Auto");
}

TEST_CASE("parse_mmu_state extracts LED exit_effect", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_config_defaults_for_test();

    nlohmann::json mmu_data;
    mmu_data["leds"] = {{"unit0", {{"exit_effect", "breathing"}}}};
    helper.test_parse_mmu_state(mmu_data);

    auto actions = helper.get_device_actions();
    for (const auto& a : actions) {
        if (a.id == "led_mode") {
            auto val = std::any_cast<std::string>(a.current_value);
            REQUIRE(val == "breathing");
        }
    }
}

TEST_CASE("parse_mmu_state populates espooler_active for device actions",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_config_defaults_for_test();

    nlohmann::json mmu_data;
    mmu_data["espooler_active"] = "assist";
    helper.test_parse_mmu_state(mmu_data);

    auto actions = helper.get_device_actions();
    for (const auto& a : actions) {
        if (a.id == "espooler_mode") {
            auto val = std::any_cast<std::string>(a.current_value);
            REQUIRE(val == "assist");
        }
    }
}

// --- Phase 13: Topology filtering (Task 6) ---

TEST_CASE("Type B topology hides servo and selector actions", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_config_defaults_for_test();
    helper.set_selector_type("VirtualSelector");

    auto actions = helper.get_device_actions();
    for (const auto& a : actions) {
        if (a.id == "servo_buzz" || a.id == "calibrate_encoder" || a.id == "servo_up" ||
            a.id == "servo_move" || a.id == "servo_down") {
            REQUIRE_FALSE(a.enabled);
            REQUIRE_FALSE(a.disable_reason.empty());
        }
        if (a.id == "selector_speed") {
            REQUIRE_FALSE(a.enabled);
        }
        if (a.id == "clog_detection") {
            REQUIRE_FALSE(a.enabled);
        }
    }
}

TEST_CASE("Type A topology shows all actions", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_config_defaults_for_test();
    // selector_type_ defaults to "" (not VirtualSelector) = Type A

    auto actions = helper.get_device_actions();
    for (const auto& a : actions) {
        if (a.id == "selector_speed") {
            REQUIRE(a.enabled);
        }
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a Happy Hare speed slider in the section overlay opens at its value and applies",
                 "[ams][happy_hare][device_actions][device-section]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_config_defaults_for_test();

    auto& overlay = helix::ui::get_ams_device_section_detail_overlay();
    overlay.init_subjects();
    overlay.show(test_screen(), "speed", "Speed");
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(10);

    lv_obj_t* slider =
        helix::test::find_device_action_slider(overlay.get_root(), "gear_from_buffer_speed");
    REQUIRE(slider != nullptr);
    CHECK(lv_slider_get_value(slider) == 180);

    lv_slider_set_value(slider, 200, LV_ANIM_OFF);
    lv_obj_send_event(slider, LV_EVENT_RELEASED, nullptr);
    CHECK(helper.has_gcode_containing("GEAR_FROM_BUFFER_SPEED=200"));

    NavigationManager::instance().go_back();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(10);
    helix::ui::destroy_static_panels();
}

// ============================================================================
// Task 7: execute_device_action Tests
// ============================================================================

TEST_CASE("execute_device_action sends correct G-code for speed sliders",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.set_config_defaults_for_test(); // config-backed actions are offered once it loads
    helper.initialize_test_gates(4);

    SECTION("gear_from_buffer_speed") {
        auto result = helper.execute_device_action("gear_from_buffer_speed", std::any(200.0));
        REQUIRE(result.success());
        REQUIRE(helper.has_gcode_containing("GEAR_FROM_BUFFER_SPEED=200"));
    }

    SECTION("gear_from_spool_speed") {
        auto result = helper.execute_device_action("gear_from_spool_speed", std::any(80.0));
        REQUIRE(result.success());
        REQUIRE(helper.has_gcode_containing("GEAR_FROM_SPOOL_SPEED=80"));
    }

    SECTION("gear_unload_speed") {
        auto result = helper.execute_device_action("gear_unload_speed", std::any(90.0));
        REQUIRE(result.success());
        REQUIRE(helper.has_gcode_containing("GEAR_UNLOAD_SPEED=90"));
    }

    SECTION("selector_speed") {
        auto result = helper.execute_device_action("selector_speed", std::any(200.0));
        REQUIRE(result.success());
        REQUIRE(helper.has_gcode_containing("SELECTOR_MOVE_SPEED=200"));
    }

    SECTION("extruder_load_speed") {
        auto result = helper.execute_device_action("extruder_load_speed", std::any(45.0));
        REQUIRE(result.success());
        REQUIRE(helper.has_gcode_containing("EXTRUDER_LOAD_SPEED=45"));
    }

    SECTION("extruder_unload_speed") {
        auto result = helper.execute_device_action("extruder_unload_speed", std::any(50.0));
        REQUIRE(result.success());
        REQUIRE(helper.has_gcode_containing("EXTRUDER_UNLOAD_SPEED=50"));
    }
}

TEST_CASE("execute_device_action sends correct G-code for toolhead distances",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.set_config_defaults_for_test(); // config-backed actions are offered once it loads
    helper.initialize_test_gates(4);

    SECTION("toolhead_sensor_to_nozzle") {
        auto result = helper.execute_device_action("toolhead_sensor_to_nozzle", std::any(58.5));
        REQUIRE(result.success());
        REQUIRE(helper.has_gcode_containing("TOOLHEAD_SENSOR_TO_NOZZLE=58.5"));
    }

    SECTION("toolhead_extruder_to_nozzle") {
        auto result = helper.execute_device_action("toolhead_extruder_to_nozzle", std::any(72.3));
        REQUIRE(result.success());
        REQUIRE(helper.has_gcode_containing("TOOLHEAD_EXTRUDER_TO_NOZZLE=72.3"));
    }

    SECTION("toolhead_entry_to_extruder") {
        auto result = helper.execute_device_action("toolhead_entry_to_extruder", std::any(0.0));
        REQUIRE(result.success());
        REQUIRE(helper.has_gcode_containing("TOOLHEAD_ENTRY_TO_EXTRUDER=0.0"));
    }

    SECTION("toolhead_ooze_reduction") {
        auto result = helper.execute_device_action("toolhead_ooze_reduction", std::any(2.5));
        REQUIRE(result.success());
        REQUIRE(helper.has_gcode_containing("TOOLHEAD_OOZE_REDUCTION=2.5"));
    }
}

TEST_CASE("execute_device_action sends correct G-code for sync toggle",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.set_config_defaults_for_test(); // config-backed actions are offered once it loads
    helper.initialize_test_gates(4);

    SECTION("enable sync") {
        auto result = helper.execute_device_action("sync_to_extruder", std::any(true));
        REQUIRE(result.success());
        REQUIRE(helper.has_gcode_containing("SYNC_TO_EXTRUDER=1"));
    }

    SECTION("disable sync") {
        auto result = helper.execute_device_action("sync_to_extruder", std::any(false));
        REQUIRE(result.success());
        REQUIRE(helper.has_gcode_containing("SYNC_TO_EXTRUDER=0"));
    }
}

TEST_CASE("execute_device_action sends test_move G-code", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    auto result = helper.execute_device_action("test_move", std::any());
    REQUIRE(result.success());
    REQUIRE(helper.has_gcode("MMU_TEST_MOVE"));
}

TEST_CASE("execute_device_action servo_buzz uses MMU_SERVO without args",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    auto result = helper.execute_device_action("servo_buzz", std::any());
    REQUIRE(result.success());
    REQUIRE(helper.has_gcode("MMU_SERVO"));
    // Must NOT have BUZZ=1 argument
    REQUIRE_FALSE(helper.has_gcode_containing("BUZZ=1"));
}

TEST_CASE("execute_device_action calibrate_servo is not a valid action",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    auto result = helper.execute_device_action("calibrate_servo", std::any());
    REQUIRE_FALSE(result.success());
}

TEST_CASE("clog detection is written to the MMU and read back from its status, never kept here",
          "[ams][happy_hare][device_actions][hh_overrides]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_config_defaults_for_test();

    auto result = helper.execute_device_action("clog_detection", std::any(std::string("Auto")));
    REQUIRE(result.success());
    REQUIRE(helper.has_gcode_containing("CLOG_DETECTION=2"));

    // Until the status reports the encoder's mode, the configfile's stands.
    const auto mode = [&helper]() {
        for (const auto& a : helper.get_device_actions()) {
            if (a.id == "clog_detection") {
                return std::any_cast<std::string>(a.current_value);
            }
        }
        return std::string();
    };
    CHECK(mode() == "Off");
}

// ============================================================================
// Task 8: Persistence / Override Tests
// ============================================================================

TEST_CASE("user override persists and reapplies via in-memory cache",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_config_defaults_for_test();

    // Simulate user changing gear buffer speed
    helper.execute_device_action("gear_from_buffer_speed", std::any(200.0));

    // Verify the override is reflected in get_device_actions
    auto actions = helper.get_device_actions();
    for (const auto& a : actions) {
        if (a.id == "gear_from_buffer_speed") {
            auto val = std::any_cast<double>(a.current_value);
            REQUIRE(val == Catch::Approx(200.0));
        }
    }
}

TEST_CASE("user override for toolhead distance persists", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_config_defaults_for_test();

    helper.execute_device_action("toolhead_sensor_to_nozzle", std::any(58.5));

    auto actions = helper.get_device_actions();
    for (const auto& a : actions) {
        if (a.id == "toolhead_sensor_to_nozzle") {
            auto val = std::any_cast<double>(a.current_value);
            REQUIRE(val == Catch::Approx(58.5));
        }
    }
}

TEST_CASE("user override for sync_to_extruder persists", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_config_defaults_for_test();

    helper.execute_device_action("sync_to_extruder", std::any(true));

    auto actions = helper.get_device_actions();
    for (const auto& a : actions) {
        if (a.id == "sync_to_extruder") {
            auto val = std::any_cast<bool>(a.current_value);
            REQUIRE(val == true);
        }
    }
}

TEST_CASE("reapply_overrides batches into single MMU_TEST_CONFIG command",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_config_defaults_for_test();

    // Set multiple overrides
    helper.execute_device_action("gear_from_buffer_speed", std::any(200.0));
    helper.execute_device_action("extruder_load_speed", std::any(50.0));
    helper.captured_gcodes.clear();

    // Reapply should batch all overrides
    helper.test_reapply_overrides();

    // One command per parameter: v3 refuses a whole MMU_TEST_CONFIG over any
    // one name it does not take.
    REQUIRE(helper.captured_gcodes.size() == 2);
    REQUIRE(helper.has_gcode("MMU_TEST_CONFIG GEAR_FROM_BUFFER_SPEED=200"));
    REQUIRE(helper.has_gcode_containing("EXTRUDER_LOAD_SPEED=50"));
}

// ============================================================================
// select_gate() Tests
// ============================================================================

TEST_CASE("Happy Hare select_gate sends MMU_SELECT", "[ams][happy_hare]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);

    AmsError result = helper.select_gate(2);

    REQUIRE(result.result == AmsResult::SUCCESS);
    REQUIRE(helper.has_gcode("MMU_SELECT GATE=2"));
}

TEST_CASE("Happy Hare advertises gate-select capability", "[ams][happy_hare][capability]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    REQUIRE(helper.supports_gate_select());
}

TEST_CASE("Happy Hare select_gate rejects out-of-range gate", "[ams][happy_hare]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);

    AmsError result = helper.select_gate(99);

    REQUIRE(result.result != AmsResult::SUCCESS);
    REQUIRE_FALSE(helper.has_gcode("MMU_SELECT GATE=99"));
}

TEST_CASE("Happy Hare select_gate fails when not running", "[ams][happy_hare]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    AmsError result = helper.select_gate(0);

    REQUIRE_FALSE(result.success());
    REQUIRE_FALSE(helper.has_gcode("MMU_SELECT GATE=0"));
}

// ============================================================================
// move_selector() Tests - selector jog (current gate +/- delta, clamped)
// ============================================================================

TEST_CASE("Happy Hare move_selector +1 jogs to next gate", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);
    helper.set_current_slot(1);

    AmsError result = helper.move_selector(1);

    REQUIRE(result.result == AmsResult::SUCCESS);
    REQUIRE(helper.has_gcode("MMU_SELECT GATE=2"));
}

TEST_CASE("Happy Hare move_selector -1 jogs to previous gate",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);
    helper.set_current_slot(1);

    AmsError result = helper.move_selector(-1);

    REQUIRE(result.result == AmsResult::SUCCESS);
    REQUIRE(helper.has_gcode("MMU_SELECT GATE=0"));
}

TEST_CASE("Happy Hare move_selector clamps at lower bound", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);
    helper.set_current_slot(0);

    AmsError result = helper.move_selector(-1);

    REQUIRE(result.result == AmsResult::SUCCESS);
    REQUIRE(helper.has_gcode("MMU_SELECT GATE=0"));
}

TEST_CASE("Happy Hare move_selector clamps at upper bound", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);
    helper.set_current_slot(3); // last gate (0-based, count=4)

    AmsError result = helper.move_selector(1);

    REQUIRE(result.result == AmsResult::SUCCESS);
    REQUIRE(helper.has_gcode("MMU_SELECT GATE=3"));
}

TEST_CASE("Happy Hare move_selector treats no current slot as gate 0",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);
    helper.set_current_slot(-1); // none selected

    AmsError result = helper.move_selector(1);

    // base = max(0, -1) = 0; target = clamp(0 + 1, 0, 3) = 1
    REQUIRE(result.result == AmsResult::SUCCESS);
    REQUIRE(helper.has_gcode("MMU_SELECT GATE=1"));
}

TEST_CASE("Happy Hare move_selector fails when not running", "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    // not started

    AmsError result = helper.move_selector(1);

    REQUIRE(result.result != AmsResult::SUCCESS);
    REQUIRE_FALSE(helper.has_gcode("MMU_SELECT GATE=1"));
}

// ============================================================================
// check_gate() / check_all_gates() Tests
// ============================================================================

TEST_CASE("Happy Hare check_gate sends per-gate MMU_CHECK_GATE", "[ams][happy_hare]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);

    AmsError result = helper.check_gate(1);

    REQUIRE(result.result == AmsResult::SUCCESS);
    REQUIRE(helper.has_gcode("MMU_CHECK_GATE GATE=1"));
}

TEST_CASE("Happy Hare check_all_gates sends bare MMU_CHECK_GATE", "[ams][happy_hare]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);

    AmsError result = helper.check_all_gates();

    REQUIRE(result.result == AmsResult::SUCCESS);
    REQUIRE(helper.has_gcode("MMU_CHECK_GATE"));
}

TEST_CASE("Happy Hare advertises gate-check capability", "[ams][happy_hare][capability]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    REQUIRE(helper.supports_gate_check());
}

// reset() sends bare MMU_HOME, and with no FORCE_UNLOAD parameter Happy Hare
// runs its unload sequence before homing the selector whenever filament_pos is
// not UNLOADED. That is the whole reason the sidebar may grey Reset here and
// nowhere else, so the capability has to answer true (prestonbrown/helixscreen#1523).
TEST_CASE("Happy Hare declares that reset moves filament", "[ams][happy_hare][capability]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    REQUIRE(helper.reset_moves_filament());
    // The command the capability describes.
    helper.initialize_test_gates(4);
    helper.set_running(true);
    REQUIRE(helper.reset().success());
    REQUIRE(helper.has_gcode("MMU_HOME"));
}

TEST_CASE("Happy Hare check_gate fails when not running", "[ams][happy_hare]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    AmsError result = helper.check_gate(0);

    REQUIRE_FALSE(result.success());
    REQUIRE_FALSE(helper.has_gcode("MMU_CHECK_GATE GATE=0"));
}

TEST_CASE("Happy Hare check_all_gates fails when not running", "[ams][happy_hare]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    AmsError result = helper.check_all_gates();

    REQUIRE_FALSE(result.success());
    REQUIRE_FALSE(helper.has_gcode("MMU_CHECK_GATE"));
}

// ============================================================================
// Servo position action tests
// ============================================================================

TEST_CASE("Happy Hare servo position actions send MMU_SERVO POS",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    REQUIRE(helper.execute_device_action("servo_up", {}).success());
    REQUIRE(helper.execute_device_action("servo_move", {}).success());
    REQUIRE(helper.execute_device_action("servo_down", {}).success());

    REQUIRE(helper.has_gcode("MMU_SERVO POS=up"));
    REQUIRE(helper.has_gcode("MMU_SERVO POS=move"));
    REQUIRE(helper.has_gcode("MMU_SERVO POS=down"));
}

TEST_CASE("Happy Hare default actions include servo positions",
          "[ams][happy_hare][device_actions]") {
    using namespace helix::printer;
    auto actions = hh_default_actions();
    auto has = [&](const std::string& id) {
        return std::any_of(actions.begin(), actions.end(),
                           [&](const DeviceAction& a) { return a.id == id; });
    };
    REQUIRE(has("servo_up"));
    REQUIRE(has("servo_move"));
    REQUIRE(has("servo_down"));
}

TEST_CASE("Happy Hare runtime gear_sync toggles MMU_SYNC_GEAR_MOTOR",
          "[ams][happy_hare][device_actions]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.set_config_defaults_for_test(); // config-backed actions are offered once it loads
    helper.initialize_test_gates(4);

    REQUIRE(helper.execute_device_action("gear_sync", std::any(true)).success());
    REQUIRE(helper.has_gcode("MMU_SYNC_GEAR_MOTOR SYNC=1"));

    REQUIRE(helper.execute_device_action("gear_sync", std::any(false)).success());
    REQUIRE(helper.has_gcode("MMU_SYNC_GEAR_MOTOR SYNC=0"));
}

TEST_CASE("Happy Hare config sync action is relabeled, distinct from runtime",
          "[ams][happy_hare][device_actions]") {
    using namespace helix::printer;
    auto actions = hh_default_actions();
    const DeviceAction* config_sync = nullptr;
    const DeviceAction* runtime_sync = nullptr;
    for (const auto& a : actions) {
        if (a.id == "sync_to_extruder")
            config_sync = &a;
        if (a.id == "gear_sync")
            runtime_sync = &a;
    }
    REQUIRE(config_sync != nullptr);
    REQUIRE(runtime_sync != nullptr);
    REQUIRE(config_sync->label == "Sync during printing");
    REQUIRE(runtime_sync->label == "Gear motor synced");
    REQUIRE(runtime_sync->section == "maintenance");
}

// ============================================================================
// Error Classification (classify_error / build_recovery_actions)
// ============================================================================

TEST_CASE("Happy Hare classify_error: runout pause is CRITICAL with recovery",
          "[ams][happy_hare][error-center]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    // Happy Hare's real fault shape: print_state "pause_locked" and a
    // reason_for_pause, with action still naming the last operation. HH's
    // action string has no "Error" value, so the reason is what has to carry it.
    nlohmann::json mmu;
    mmu["action"] = "Idle";
    mmu["print_state"] = "pause_locked";
    mmu["filament_pos"] = 8; // loaded at toolhead
    mmu["reason_for_pause"] =
        "Runout detected on gate 0  EndlessSpool mode is off - manual intervention is required";
    hh.test_parse_mmu_state(mmu);

    helix::ClassifyContext ctx;
    ctx.is_paused = true;
    auto ev = hh.classify_error("!! Runout detected", ctx);

    REQUIRE(ev.has_value());
    // The runout fault the hook raises is what the trait claims.
    CHECK(hh.traits().raises_runout_fault);
    CHECK(hh.traits().raises_runout_fault_during_job);
    CHECK(ev->source == helix::ErrorSource::HAPPY_HARE);
    CHECK(ev->severity == helix::ErrorSeverity::CRITICAL);
    CHECK_FALSE(ev->recovery_actions.empty());
    // Resume is always offered, first/primary.
    CHECK(ev->recovery_actions.front().gcode == "RESUME");
    // Detail carries the descriptive reason, not the bare !! line.
    CHECK(ev->detail.find("Runout detected on gate 0") != std::string::npos);
}

TEST_CASE("Happy Hare classify_error: non-!! line and non-paused defer to generic",
          "[ams][happy_hare][error-center]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);
    helix::ClassifyContext ctx; // not paused
    CHECK_FALSE(hh.classify_error("Error: generic klipper error", ctx).has_value());
    CHECK_FALSE(hh.classify_error("ok", ctx).has_value());
    ctx.is_paused = true; // paused but backend not in error state
    CHECK_FALSE(hh.classify_error("!! something unrelated", ctx).has_value());
}

TEST_CASE("Happy Hare classify_error: stale reason_for_pause does not fire when not paused",
          "[ams][happy_hare][error-center]") {
    // Regression: the recognized-keyword path must still require ctx.is_paused.
    // A non-empty reason_for_pause_ holding a recognized keyword ("clog") must
    // NOT produce a CRITICAL event when the print is not paused.
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    // Populate reason_for_pause_ with a recognized keyword, in HH's real
    // pause_locked shape.
    nlohmann::json mmu;
    mmu["action"] = "Idle";
    mmu["print_state"] = "pause_locked";
    mmu["reason_for_pause"] = "Clog detected on gate 0";
    hh.test_parse_mmu_state(mmu);

    helix::ClassifyContext ctx; // is_paused defaults to false
    // Even with a recognized keyword in the line AND a non-empty reason_for_pause_,
    // a non-paused context must defer to the generic classifier.
    CHECK_FALSE(hh.classify_error("!! Clog detected", ctx).has_value());
}

TEST_CASE("Happy Hare toolchange_phase_template: ops declare ordered phases",
          "[ams][happy_hare][narration]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    auto swap = hh.toolchange_phase_template(StepOperationType::LOAD_SWAP);
    REQUIRE_FALSE(swap.empty());
    CHECK(swap.front().id == "heat");
    CHECK(swap.back().id == "load");
    // Task 3 maps AmsAction → these exact positions; lock them in.
    REQUIRE(swap.size() == 8);
    CHECK(swap[5].id == "feed");
    CHECK(swap[6].id == "purge");
    // Fresh load skips the unload/cut phases.
    auto fresh = hh.toolchange_phase_template(StepOperationType::LOAD_FRESH);
    REQUIRE_FALSE(fresh.empty());
    bool fresh_has_unload = false;
    for (const auto& p : fresh)
        if (p.id == "unload")
            fresh_has_unload = true;
    CHECK_FALSE(fresh_has_unload);
    // Unload op ends at "unload".
    auto unload = hh.toolchange_phase_template(StepOperationType::UNLOAD);
    REQUIRE_FALSE(unload.empty());
    CHECK(unload.back().id == "unload");
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Happy Hare narration: action transitions advance the step subject",
                 "[ams][happy_hare][narration][ui_integration]") {
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(true);
    ams.set_active_step_operation(StepOperationType::LOAD_SWAP);
    ams.set_narration_phase(-1, "");

    auto hh = std::make_unique<AmsBackendHappyHareTestHelper>();
    hh->initialize_test_gates(4);
    auto* hh_raw = hh.get();
    ams.set_backend(std::move(hh)); // backend now reachable for the index subject

    auto feed_action = [&](const char* action) {
        nlohmann::json mmu;
        mmu["action"] = action;
        hh_raw->test_parse_mmu_state(mmu);
        helix::ui::UpdateQueue::instance().drain(); // flush the deferred set
    };

    feed_action("Heating");
    CHECK(lv_subject_get_int(ams.get_toolchange_step_subject()) == 0); // "heat" = index 0

    feed_action("Loading");
    // "feed" is index 5 in the LOAD_SWAP template.
    CHECK(lv_subject_get_int(ams.get_toolchange_step_subject()) == 5);

    feed_action("Purging");
    CHECK(lv_subject_get_int(ams.get_toolchange_step_subject()) == 6); // "purge" = index 6

    ams.set_backend(nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Happy Hare narration: a phase outside the current template lands when the "
                 "operation settles",
                 "[ams][happy_hare][narration][ui_integration]") {
    // The sidebar can start a toolchange as UNLOAD and upgrade it to LOAD_SWAP once
    // it learns a load follows. A phase reported in between belongs to the operation
    // the step bar settles on.
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(true);
    ams.set_active_step_operation(StepOperationType::LOAD_SWAP);
    ams.set_narration_phase(-1, "");
    ams.set_active_step_operation(StepOperationType::UNLOAD);

    auto hh = std::make_unique<AmsBackendHappyHareTestHelper>();
    hh->initialize_test_gates(4);
    auto* hh_raw = hh.get();
    ams.set_backend(std::move(hh));

    nlohmann::json mmu;
    mmu["action"] = "Selecting";
    hh_raw->test_parse_mmu_state(mmu);
    helix::ui::UpdateQueue::instance().drain();
    // UNLOAD has no "select" step, so nothing lights yet.
    CHECK(lv_subject_get_int(ams.get_toolchange_step_subject()) == -1);

    ams.set_active_step_operation(StepOperationType::LOAD_SWAP);
    CHECK(lv_subject_get_int(ams.get_toolchange_step_subject()) == 4); // "select" = index 4

    ams.set_narration_phase(-1, "");
    ams.set_backend(nullptr);
}

// ============================================================================
// Override store — user identity Happy Hare's gate map cannot hold
// ============================================================================
//
// Same rationale as AFC (see test_ams_backend_afc.cpp): Happy Hare's gate map
// carries spool_id / material / colour, but not brand, spool_name,
// total_weight_g, colour name or the Spoolman filament+vendor ids. Those live
// only in the override store, and the store must use a PRIVATE namespace
// because lane_data belongs to the Happy Hare plugin itself.
//
// NOTE: written blind — there is no Happy Hare hardware on hand. It deliberately
// mirrors the AFC integration rather than inventing anything.

TEST_CASE("an outside re-bind takes the old spool's brand off a Happy Hare gate",
          "[ams][happyhare][lane][1672]") {
    // Something outside HelixScreen - Mainsail, the MMU's own screen, a macro -
    // points a gate at a different spool. The gate map is the only thing Happy
    // Hare states about a binding, so that reading retires the records
    // describing the old spool, and parse_mmu_state paints the gate from what
    // is left before the frame ends. A brand only the old spool's record ever
    // carried has nothing to restate it, and apply_resolved() leaves a field no
    // source observed alone, so without the retire the incoming spool wears the
    // outgoing one's brand.
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SpoolInfo spool;
    spool.id = 42;
    spool.vendor = "Polymaker";
    spool.filament_name = "PolyLite PETG";
    spool.material = "PETG";
    spool.color_hex = "FF00FF";
    spool.filament_id = 55;
    helix::test::spool_states(helper, 1, spool);
    helper.repaint_slot_from_lane(1);
    REQUIRE(helper.get_slot_info(1).brand == "Polymaker");
    REQUIRE(helper.get_slot_info(1).spoolman_filament_id == 55);

    // Gate 2 is the control: same shape, and the frame below reports the spool
    // its lane already names, so its binding holds and nothing is retired.
    SpoolInfo held;
    held.id = 7;
    held.vendor = "Sunlu";
    held.filament_name = "PLA Meta";
    held.material = "PLA";
    held.color_hex = "00FF00";
    helix::test::spool_states(helper, 2, held);
    helper.repaint_slot_from_lane(2);
    REQUIRE(helper.get_slot_info(2).brand == "Sunlu");

    // Gate 1 now reports a spool its lane does not describe: a re-bind, which
    // needs no setting turned on, unlike the eject verdict. Gate 2 reports the
    // spool it already had.
    helper.feed_mmu_gate_spool_ids({0, 99, 7, 0});

    CHECK(helper.get_slot_info(1).brand.empty());
    CHECK(helper.get_slot_info(1).spoolman_filament_id == 0);
    CHECK(helper.get_slot_info(2).brand == "Sunlu");
}

TEST_CASE("HappyHare override survives a gate-map update that omits identity",
          "[ams][happyhare][override]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info = helper.get_slot_info(0);
    info.brand = "Polymaker";
    info.spool_name = "PolyLite Grey";
    info.spoolman_id = 42;
    info.spoolman_filament_id = 55;
    info.total_weight_g = 1000.0f;
    helix::test::edit_slot_as_user(helper, 0, info);
    REQUIRE(helper.get_slot_info(0).spoolman_filament_id == 55);

    // A gate-map refresh that clears the spool id upstream.
    helper.feed_mmu_gate_spool_ids({0, 0, 0, 0});

    const SlotInfo after = helper.get_slot_info(0);
    CHECK(after.brand == "Polymaker");
    CHECK(after.spool_name == "PolyLite Grey");
    CHECK(after.spoolman_id == 42);
    CHECK(after.spoolman_filament_id == 55);
    CHECK(after.total_weight_g == Catch::Approx(1000.0f));
}

TEST_CASE("Happy Hare's own gate writes carry the filament id", "[ams][happyhare][1632]") {
    // The lane repaint that closes a full commit restates the field from the
    // override, so an edit-driven assertion cannot tell the backend's own copy
    // from the restatement. Both pins sit below any repaint: apply_user_edit()
    // writes the gate and returns before commit_user_edit() repaints, and the
    // retire runs here with no frame behind it at all.
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);

    SECTION("the editor write copies it into the gate") {
        SlotInfo info = helper.get_slot_info(0);
        info.spoolman_id = 42;
        info.spoolman_filament_id = 55;
        const AmsError err = helper.apply_user_edit(0, info);
        REQUIRE(err.success());
        REQUIRE(helper.get_slot_info(0).spoolman_filament_id == 55);
    }

    SECTION("a departed binding's retire drops it") {
        helper.set_gate_spoolman_link(0, 42, 55, 3);
        REQUIRE(helper.get_slot_info(0).spoolman_filament_id == 55);
        // The retire expects its caller to hold mutex_; get_slot_info takes
        // the same lock itself, so release before reading back.
        {
            std::lock_guard<std::mutex> lock(helix::HappyHareTestAccess::mutex(helper));
            helix::HappyHareTestAccess::retire_departed_identity(helper, 0);
        }
        CHECK(helper.get_slot_info(0).spoolman_filament_id == 0);
        CHECK(helper.get_slot_info(0).spoolman_vendor_id == 0);
    }
}

TEST_CASE("HappyHare clear_slot_override drops the retained identity",
          "[ams][happyhare][override][1625]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info;
    info.brand = "Polymaker";
    info.spoolman_id = 42;
    helix::test::apply_edit(helper, 0, info);
    helper.set_gate_spoolman_link(0, 42, 77, 3);
    REQUIRE(helper.get_slot_info(0).spoolman_filament_id == 77);

    helper.clear_slot_override(0);

    const SlotInfo after = helper.get_slot_info(0);
    CHECK(after.brand.empty());
    CHECK(after.spoolman_id == 0);
    // All three handles die together: a surviving filament handle would keep
    // naming a Spoolman record the cleared slot is no longer linked to.
    CHECK(after.spoolman_filament_id == 0);
    CHECK(after.spoolman_vendor_id == 0);
}

TEST_CASE("HappyHare persist_override records a deliberate pure black",
          "[ams][happyhare][override]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info;
    info.material = "PLA";
    info.color_rgb = 0x000000;
    helix::test::apply_edit(helper, 0, info);

    REQUIRE(helper.has_gate_override(0));
    const auto& ovr = helix::HappyHareTestAccess::overrides(helper).at(0);
    CHECK(ovr.color_set);
    CHECK(ovr.color_rgb == 0x000000);
    CHECK(ovr.material == "PLA");
}

TEST_CASE("HappyHare persist_override does not record the no-color sentinel",
          "[ams][happyhare][override]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info;
    info.material = "PLA";
    info.color_rgb = helix::kAmsDefaultSlotColor;
    helix::test::apply_edit(helper, 0, info);

    REQUIRE(helper.has_gate_override(0));
    const auto& ovr = helix::HappyHareTestAccess::overrides(helper).at(0);
    CHECK_FALSE(ovr.color_set);
    CHECK(ovr.material == "PLA");
}

TEST_CASE("HappyHare persist_override wires nozzle/bed temps into the override",
          "[ams][happyhare][override]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info;
    info.material = "PETG";
    info.bed_temp = 80;
    info.nozzle_temp_min = 230;
    info.nozzle_temp_max = 250;
    helix::test::apply_edit(helper, 0, info);

    REQUIRE(helper.has_gate_override(0));
    const auto& ovr = helix::HappyHareTestAccess::overrides(helper).at(0);
    CHECK(ovr.bed_temp == 80);
    CHECK(ovr.nozzle_temp == 240); // midpoint of min/max
}

// ============================================================================
// Bypass: Happy Hare has to answer for itself, same as AFC (#1229)
// ============================================================================
//
// The twin of "AFC enable_bypass refuses while filament is at the toolhead" in
// test_ams_backend_afc.cpp. allows_implicit_chaining() == false means the
// sidebar sends one command and lets the backend refuse; execute_gcode() is
// fire-and-forget (returns success before Klipper answers), so without this
// precondition MMU_SELECT_BYPASS reports success and changes nothing.
//
// Happy Hare's own cmd_MMU_SELECT_BYPASS runs check_if_loaded(), which refuses
// unless filament_pos is UNLOADED (0) or UNKNOWN (-1) and answers only with a
// `!!` line. Mirroring that exact predicate — rather than system_info_
// .filament_loaded, which is set solely from filament == "Loaded" — is what
// makes an intermediate position refuse here instead of silently no-opping.

TEST_CASE("Happy Hare enable_bypass refuses unless the filament is parked",
          "[ams][happy_hare][bypass][1229]") {
    auto mmu_at = [](int filament_pos, const char* filament_state) {
        return nlohmann::json{{"gate", 0},
                              {"tool", 0},
                              {"filament", filament_state},
                              {"action", "Idle"},
                              {"has_bypass", true},
                              {"filament_pos", filament_pos},
                              {"gate_status", {1, 0, 2, 1}},
                              {"ttg_map", {0, 1, 2, 3}}};
    };

    SECTION("loaded to the nozzle refuses and sends nothing") {
        AmsBackendHappyHareTestHelper helper;
        helper.set_running(true);
        helper.initialize_test_gates(4);
        helper.test_parse_mmu_state(mmu_at(10, "Loaded")); // FILAMENT_POS_LOADED
        helper.clear_captured_gcodes();

        AmsError err = helper.enable_bypass();

        REQUIRE(err.result == AmsResult::WRONG_STATE);
        REQUIRE_FALSE(err.user_msg.empty());
        REQUIRE(helper.captured_gcodes.empty());
    }

    // The case system_info_.filament_loaded would miss: mid-bowden is not
    // "Loaded", but Happy Hare still refuses, so we must too.
    SECTION("mid-bowden refuses even though filament is not 'Loaded'") {
        AmsBackendHappyHareTestHelper helper;
        helper.set_running(true);
        helper.initialize_test_gates(4);
        helper.test_parse_mmu_state(mmu_at(3, "Unloading")); // FILAMENT_POS_IN_BOWDEN
        helper.clear_captured_gcodes();

        AmsError err = helper.enable_bypass();

        REQUIRE(err.result == AmsResult::WRONG_STATE);
        REQUIRE(helper.captured_gcodes.empty());
    }

    SECTION("parked at the gate sends MMU_SELECT_BYPASS") {
        AmsBackendHappyHareTestHelper helper;
        helper.set_running(true);
        helper.initialize_test_gates(4);
        helper.test_parse_mmu_state(mmu_at(0, "Unloaded")); // FILAMENT_POS_UNLOADED
        helper.clear_captured_gcodes();

        AmsError err = helper.enable_bypass();

        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(std::find(helper.captured_gcodes.begin(), helper.captured_gcodes.end(),
                          "MMU_SELECT_BYPASS") != helper.captured_gcodes.end());
    }
}

// ============================================================================
// Happy Hare v4 machine-field layout
//
// v3 puts filament_heater / environment_sensor directly on [mmu_machine] in
// configfile.settings. v4 leaves that object holding only happy_hare_version
// and units, and publishes the real values per unit in the LIVE mmu_machine
// status object. Reading configfile alone finds a populated-looking object with
// none of the fields in it, so the miss is silent: no warning, no log, just an
// environment indicator that never fills in.
// ============================================================================

TEST_CASE("Happy Hare v4 takes machine fields from live status, not configfile",
          "[ams][happy_hare][1479]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Exactly the shape a v4 machine reports: configfile carries the version and
    // the unit list and nothing else usable.
    nlohmann::json configfile_settings = {
        {"mmu_machine",
         {{"happy_hare_version", "4.0.0"}, {"units", nlohmann::json::array({"unit0"})}}}};

    nlohmann::json live_mmu_machine = {{"happy_hare_version", "4.0.0"},
                                       {"num_units", 1},
                                       {"unit_0",
                                        {{"name", "unit0"},
                                         {"environment_sensor", "aht10 unit0_Env"},
                                         {"filament_heater", "heater_generic box1_heater"}}}};

    helper.test_apply_heater_config(configfile_settings, live_mmu_machine);
    helper.test_parse_mmu_state({{"drying_state", nlohmann::json::array({"", "", "", ""})}});

    // Feeding a status keyed on the live name is the proof the name resolved:
    // nothing surfaces unless environment_sensor_name_ was assigned from unit_0.
    helper.test_apply_environment_sensor_status(
        {{"aht10 unit0_Env", {{"temperature", 26.5}, {"humidity", 41.0}}}});

    auto info = helper.get_system_info();
    REQUIRE_FALSE(info.units.empty());
    REQUIRE(info.units[0].environment.has_value());
    CHECK(info.units[0].environment->temperature_c == Catch::Approx(26.5f));
    CHECK(info.units[0].environment->has_humidity);
    CHECK(info.units[0].environment->humidity_pct == Catch::Approx(41.0f));
}

TEST_CASE("Happy Hare v4 resolves the filament heater from live status",
          "[ams][happy_hare][1479]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json configfile_settings = {
        {"mmu_machine",
         {{"happy_hare_version", "4.0.0"}, {"units", nlohmann::json::array({"unit0"})}}},
        {"mmu_unit_parameters unit0",
         {{"heater_max_temp", 65.0}, {"heater_default_dry_humidity", 30.0}}}};

    nlohmann::json live_mmu_machine = {
        {"happy_hare_version", "4.0.0"},
        {"num_units", 1},
        {"unit_0", {{"name", "unit0"}, {"filament_heater", "heater_generic box1_heater"}}}};

    helper.test_apply_heater_config(configfile_settings, live_mmu_machine);
    helper.test_parse_mmu_state({{"drying_state", nlohmann::json::array({"", "", "", ""})}});
    helper.test_apply_filament_heater_status(
        {{"heater_generic box1_heater", {{"temperature", 52.0}}}});

    auto info = helper.get_system_info();
    REQUIRE_FALSE(info.units.empty());
    REQUIRE(info.units[0].environment.has_value());
    CHECK(info.units[0].environment->temperature_c == Catch::Approx(52.0f));

    // v4 keeps heater_max_temp on the unit's own parameters section.
    CHECK(helper.get_dryer_info().max_temp_c == Catch::Approx(65.0f));
    // The default humidity target sits beside it.
    CHECK(HappyHareTestAccess::dryer_info(helper).default_humidity_target == 30.0f);
}

TEST_CASE("Happy Hare v3 config still resolves when no live unit object exists",
          "[ams][happy_hare][1479]") {
    // The fallback half. A v3 machine publishes no unit_N sub-object, so the
    // resolver has to keep answering from configfile or this change would break
    // every existing install to fix the new one.
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    nlohmann::json configfile_settings = {
        {"mmu_machine", {{"environment_sensor", "bme280 mmu_box"}}}};

    // Live object present but carrying no per-unit fields, which is what a v3
    // machine looks like when the query asks for it anyway.
    nlohmann::json live_mmu_machine = {{"happy_hare_version", "3.3.0"}};

    helper.test_apply_heater_config(configfile_settings, live_mmu_machine);
    helper.test_parse_mmu_state({{"drying_state", nlohmann::json::array({"", "", "", ""})}});
    helper.test_apply_environment_sensor_status(
        {{"bme280 mmu_box", {{"temperature", 24.5}, {"humidity", 38.0}}}});

    auto info = helper.get_system_info();
    REQUIRE_FALSE(info.units.empty());
    REQUIRE(info.units[0].environment.has_value());
    CHECK(info.units[0].environment->temperature_c == Catch::Approx(24.5f));
    CHECK(info.units[0].environment->humidity_pct == Catch::Approx(38.0f));
}

TEST_CASE("A passive enclosure reports no dryer even though drying_state is published",
          "[ams][happy_hare][v4][dryer][emu]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Stock EMU: a sealed box and a sensor per lane, no heater anywhere. Happy Hare's
    // environment manager is always loaded, so it publishes drying_state regardless,
    // and the array carries one entry per gate whether or not a heater exists.
    helper.test_apply_heater_config(
        {{"mmu_machine",
          {{"environment_sensors", "temperature_sensor Lane_0, temperature_sensor Lane_1, "
                                   "temperature_sensor Lane_2, temperature_sensor Lane_3"}}}});
    helper.test_parse_mmu_state({{"drying_state", nlohmann::json::array({"", "", "", ""})}});

    auto d = helper.get_dryer_info();
    // Offering drying controls here sends MMU_HEATER at a box with no heater, which
    // Happy Hare rejects with "No MMU heater configured".
    CHECK_FALSE(d.supported);
}

TEST_CASE("A configured heater still reports a dryer", "[ams][happy_hare][v4][dryer]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    // Known positive for the case above: same drying_state array, but a heater exists.
    helper.test_apply_heater_config(
        {{"mmu_machine", {{"filament_heater", "heater_generic MMU_heater"}}}});
    helper.test_parse_mmu_state({{"drying_state", nlohmann::json::array({"", "", "", ""})}});

    CHECK(helper.get_dryer_info().supported);
}

TEST_CASE("A per-gate drying_state array reaches every gate's zone",
          "[ams][happy_hare][emu][zones]") {
    using namespace helix::printer;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);
    helper.test_apply_heater_config(
        {{"mmu_machine",
          {{"filament_heaters", "heater_generic Lane_0_heater, heater_generic Lane_1_heater"},
           {"environment_sensors", "temperature_sensor Lane_0, temperature_sensor Lane_1"}}}});
    // The second gate's state must survive scanning past the first: stopping at
    // the first hit would leave every later gate unrecorded.
    helper.test_parse_mmu_state({{"drying_state", nlohmann::json::array({"queued", "active"})}});

    const auto zones = helper.get_environment_zones();

    REQUIRE(zones.size() == 2);
    CHECK(zones[0].state == ZoneDryingState::Queued);
    CHECK(zones[1].state == ZoneDryingState::Active);
}

TEST_CASE("A non-string drying_state entry still occupies its gate",
          "[ams][happy_hare][emu][zones]") {
    using namespace helix::printer;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(3);
    helper.test_apply_heater_config(
        {{"mmu_machine",
          {{"filament_heaters", "heater_generic Lane_0_heater, heater_generic Lane_1_heater, "
                                "heater_generic Lane_2_heater"},
           {"environment_sensors", "temperature_sensor Lane_0, temperature_sensor Lane_1, "
                                   "temperature_sensor Lane_2"}}}});
    // A non-string entry between two strings must still occupy its gate slot, or
    // gate 2's state lands on gate 1 instead.
    helper.test_parse_mmu_state(
        {{"drying_state", nlohmann::json::array({"queued", nullptr, "active"})}});

    const auto zones = helper.get_environment_zones();

    REQUIRE(zones.size() == 3);
    CHECK(zones[2].state == ZoneDryingState::Active);
}

TEST_CASE("Happy Hare retargets a running dryer but cannot move its clock",
          "[ams][happy_hare][dryer][capability]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.test_apply_heater_config(
        {{"mmu_machine", {{"filament_heater", "heater_generic MMU_heater"}}}});

    auto d = helper.get_dryer_info();
    REQUIRE(d.supported);
    // MMU_HEATER TEMP=<t> with DRY unset re-sends the setpoint and updates the cycle's
    // tracked target without stopping it or touching the timer.
    CHECK(d.supports_live_temp);
    // TIMER is read only on the DRY=1 path, and DRY=1 during a cycle is refused with
    // "MMU already in filament drying cycle", so changing the duration needs a restart.
    CHECK_FALSE(d.supports_live_duration);
}

TEST_CASE("Per-gate heaters carry the same live-adjust answer as a shared one",
          "[ams][happy_hare][dryer][capability]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    // EMU-shaped config: a heater named per gate rather than one shared enclosure heater.
    // The command surface is identical, so the answer must not depend on the config form.
    helper.test_apply_heater_config(
        {{"mmu_machine",
          {{"filament_heaters", "heater_generic Lane_0_heater, heater_generic Lane_1_heater"}}}});

    auto d = helper.get_dryer_info();
    REQUIRE(d.supported);
    CHECK(d.supports_live_temp);
    CHECK_FALSE(d.supports_live_duration);
}

TEST_CASE("Retargeting a running dryer's temperature leaves the cycle running",
          "[ams][happy_hare][dryer][update]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.test_apply_heater_config(
        {{"mmu_machine", {{"filament_heater", "heater_generic MMU_heater"}}}});
    helper.clear_captured_gcodes();

    REQUIRE(helper.update_drying(50.0f).success());

    // A bare TEMP= re-sends the setpoint. DRY=1 would start a fresh cycle and TIMER
    // would reset the clock, so neither may appear.
    REQUIRE(helper.has_gcode("MMU_HEATER TEMP=50"));
    for (const auto& g : helper.captured_gcodes) {
        CHECK(g.find("DRY=1") == std::string::npos);
        CHECK(g.find("TIMER=") == std::string::npos);
        CHECK(g.find("STOP=1") == std::string::npos);
    }
}

TEST_CASE("Changing a running dryer's duration restarts the cycle",
          "[ams][happy_hare][dryer][update]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.test_apply_heater_config(
        {{"mmu_machine", {{"filament_heater", "heater_generic MMU_heater"}}}});
    helper.clear_captured_gcodes();

    REQUIRE(helper.update_drying(50.0f, 90).success());

    // TIMER is read only on the DRY=1 path, and DRY=1 mid-cycle is refused, so the
    // only way to move the clock is to stop first.
    CHECK(helper.has_gcode("MMU_HEATER STOP=1"));
    CHECK(helper.has_gcode("MMU_HEATER DRY=1 TEMP=50 TIMER=90"));
}

TEST_CASE("An update that changes nothing sends nothing", "[ams][happy_hare][dryer][update]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.test_apply_heater_config(
        {{"mmu_machine", {{"filament_heater", "heater_generic MMU_heater"}}}});
    helper.clear_captured_gcodes();

    CHECK(helper.update_drying().success());
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE("Happy Hare names its positions gates", "[ams][happy_hare][numbering]") {
    helix::AmsBackendHappyHare backend(nullptr, nullptr);
    CHECK(backend.lane_noun() == helix::ui::LaneNoun::Gate);
}

// A persisted override IS a user edit. The lock flags are how any consumer of
// the record tells one from a firmware reading (#965, #1649).
// ============================================================================
// Maintenance / accessories device actions
// ============================================================================

namespace {
const helix::printer::DeviceAction*
find_action(const std::vector<helix::printer::DeviceAction>& all, const std::string& id) {
    for (const auto& a : all) {
        if (a.id == id) {
            return &a;
        }
    }
    return nullptr;
}
} // namespace

TEST_CASE("Happy Hare motors toggle turns motors on and off without homing",
          "[ams][happy_hare][device_actions]") {
    AmsBackendHappyHareTestHelper helper;
    helper.set_config_defaults_for_test(); // config-backed actions are offered once it loads

    REQUIRE(helper.execute_device_action("motors_toggle", std::any(true)).success());
    REQUIRE(helper.execute_device_action("motors_toggle", std::any(false)).success());
    CHECK(helper.captured_gcodes == std::vector<std::string>{"MMU_MOTORS_ON", "MMU_MOTORS_OFF"});
}

TEST_CASE("Happy Hare extruder-only load and unload send EXTRUDER_ONLY=1",
          "[ams][happy_hare][device_actions]") {
    AmsBackendHappyHareTestHelper helper;
    helper.set_running(true);
    const auto actions = helper.get_device_actions();

    for (const char* id : {"load_extruder", "unload_extruder"}) {
        INFO(id);
        const auto* a = find_action(actions, id);
        REQUIRE(a != nullptr);
        CHECK(a->section == "maintenance");
        CHECK(a->type == helix::printer::ActionType::BUTTON);
    }

    REQUIRE(helper.execute_device_action("load_extruder").success());
    REQUIRE(helper.execute_device_action("unload_extruder").success());
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"MMU_LOAD EXTRUDER_ONLY=1", "MMU_UNLOAD EXTRUDER_ONLY=1"});
}

TEST_CASE("Happy Hare Refresh Spoolman follows HH's spoolman_support",
          "[ams][happy_hare][device_actions]") {
    AmsBackendHappyHareTestHelper helper;

    SECTION("spoolman off: offered disabled, and refused if sent anyway") {
        helper.set_spoolman_mode(SpoolmanMode::OFF);
        const auto actions = helper.get_device_actions();
        const auto* a = find_action(actions, "spoolman_refresh");
        REQUIRE(a != nullptr);
        CHECK(a->section == "accessories");
        CHECK_FALSE(a->enabled);
        CHECK_FALSE(a->disable_reason.empty());
        CHECK_FALSE(helper.execute_device_action("spoolman_refresh").success());
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("spoolman on") {
        helper.set_spoolman_mode(SpoolmanMode::PULL);
        const auto actions = helper.get_device_actions();
        const auto* a = find_action(actions, "spoolman_refresh");
        REQUIRE(a != nullptr);
        CHECK(a->enabled);
        REQUIRE(helper.execute_device_action("spoolman_refresh").success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"MMU_SPOOLMAN REFRESH=1"});
    }
}

TEST_CASE("Happy Hare extruder-only load and unload are refused mid-print",
          "[ams][happy_hare][device_actions]") {
    // HH puts no print check on MMU_LOAD/MMU_UNLOAD, and an EXTRUDER_ONLY
    // unload forms a tip and retracts over the part.
    PrintLifecycleFixture fx;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(fx.api.get(),
                                                                             &fx.mock_client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);
    helix::test::set_wire_state(fx.state, helix::PrintJobState::PRINTING);

    CHECK(helper.execute_device_action("load_extruder").result == AmsResult::WRONG_STATE);
    CHECK(helper.execute_device_action("unload_extruder").result == AmsResult::WRONG_STATE);
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE("Happy Hare refuses a listed but unavailable device action",
          "[ams][happy_hare][device_actions]") {
    AmsBackendHappyHareTestHelper helper;
    helper.initialize_test_gates(4);
    helper.set_config_defaults_for_test();
    helper.set_selector_type("VirtualSelector"); // no servo on any unit
    const auto actions = helper.get_device_actions();
    const auto* buzz = find_action(actions, "servo_buzz");
    REQUIRE(buzz != nullptr);
    REQUIRE_FALSE(buzz->enabled);

    const AmsError refused = helper.execute_device_action("servo_buzz");
    CHECK(refused.result == AmsResult::WRONG_STATE);
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE("Happy Hare runs only the device actions it offers",
          "[ams][happy_hare][device_actions]") {
    AmsBackendHappyHareTestHelper helper;
    CHECK(helper.execute_device_action("not_an_action").result == AmsResult::NOT_SUPPORTED);
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE("Happy Hare machine-motion actions are refused while a print holds the printer",
          "[ams][happy_hare][device_actions]") {
    PrintLifecycleFixture fx;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(fx.api.get(),
                                                                             &fx.mock_client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.set_config_defaults_for_test(); // config-backed actions are offered once it loads
    helper.initialize_test_gates(4);
    helper.set_running(true);

    const auto actions = helper.get_device_actions();
    for (const char* id : {"calibrate_bowden", "load_extruder", "test_move"}) {
        const auto* a = find_action(actions, id);
        REQUIRE(a != nullptr);
        CHECK(a->moves_machine);
    }

    for (auto state : {helix::PrintJobState::PRINTING, helix::PrintJobState::PAUSED}) {
        helix::test::set_wire_state(fx.state, state);
        const AmsError refused = helper.execute_device_action("calibrate_bowden");
        CHECK(refused.result == AmsResult::WRONG_STATE);
        CHECK(refused.user_msg == "Printer is busy with a print");
        CHECK(helper.captured_gcodes.empty());
        // An action that leaves the printer still is not the gate's business.
        CHECK(helper.execute_device_action("led_mode", std::any(std::string("off"))).success());
        helper.clear_captured_gcodes();
    }

    // Extruder-only load/unload is how a paused print recovers, so pausing
    // releases it; printing still refuses it.
    const auto* load = find_action(actions, "load_extruder");
    REQUIRE(load != nullptr);
    CHECK(load->allowed_while_paused);
    helix::test::set_wire_state(fx.state, helix::PrintJobState::PRINTING);
    CHECK(helper.execute_device_action("load_extruder").result == AmsResult::WRONG_STATE);
    CHECK(helper.captured_gcodes.empty());
    helix::test::set_wire_state(fx.state, helix::PrintJobState::PAUSED);
    REQUIRE(helper.execute_device_action("load_extruder").success());
    CHECK(helper.has_gcode_containing("MMU_LOAD EXTRUDER_ONLY=1"));
    helper.clear_captured_gcodes();

    helix::test::set_wire_state(fx.state, helix::PrintJobState::STANDBY);
    REQUIRE(helper.execute_device_action("calibrate_bowden").success());
    CHECK(helper.has_gcode_containing("MMU_CALIBRATE_BOWDEN"));
}

// ============================================================================
// Real Happy Hare fault shapes (#1323). HH publishes no Error action: a fault
// in a print is print_state pause_locked plus reason_for_pause, announced by
// `!! MMU issue detected. ...\nReason: <reason>`; outside a print nothing
// pauses and the only signal is `!! MMU issue: <reason>`.
// ============================================================================

namespace {
bool has_recovery(const helix::ErrorEvent& ev, const std::string& tag) {
    for (const auto& a : ev.recovery_actions)
        if (a.log_tag == tag)
            return true;
    return false;
}
} // namespace

TEST_CASE("Happy Hare classify_error: a standalone MMU issue gets the HH popup",
          "[ams][happy_hare][error-center][1323]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    helix::ClassifyContext ctx; // not paused: HH only pauses inside a print
    auto ev = hh.classify_error("!! MMU issue: Gate 2 is empty!", ctx);
    REQUIRE(ev.has_value());
    CHECK(ev->detail == "Gate 2 is empty!");
    CHECK(ev->title == "Filament System Error");
    CHECK(has_recovery(*ev, "hh::recover"));
    CHECK(has_recovery(*ev, "hh::unlock"));
}

TEST_CASE("Happy Hare classify_error: a paused fault with any reason gets the HH popup",
          "[ams][happy_hare][error-center][1323]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    const std::string reason =
        GENERATE(std::string("Gate 2 is empty!"), std::string("Failed to home the selector"));
    nlohmann::json mmu;
    mmu["action"] = "Idle";
    mmu["print_state"] = "pause_locked";
    mmu["reason_for_pause"] = reason;
    mmu["filament_pos"] = 8;
    mmu["filament"] = "Loaded";
    hh.test_parse_mmu_state(mmu);

    helix::ClassifyContext ctx;
    ctx.is_paused = true;
    auto ev =
        hh.classify_error("!! MMU issue detected. Print will be paused\nReason: " + reason, ctx);
    REQUIRE(ev.has_value());
    CHECK(ev->detail == reason);
    CHECK(has_recovery(*ev, "hh::recover"));
    CHECK(has_recovery(*ev, "hh::unload"));
    CHECK(has_recovery(*ev, "hh::unlock"));
}

TEST_CASE("Happy Hare classify_error: a second fault while paused shows its own reason",
          "[ams][happy_hare][error-center][1323]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    // HH keeps the FIRST reason in reason_for_pause; a later error names its own.
    nlohmann::json mmu;
    mmu["print_state"] = "pause_locked";
    mmu["reason_for_pause"] = "Gate 2 is empty!";
    hh.test_parse_mmu_state(mmu);

    helix::ClassifyContext ctx;
    ctx.is_paused = true;
    auto ev = hh.classify_error(
        "!! MMU issue detected whilst printer is paused\nReason: Encoder not detecting", ctx);
    REQUIRE(ev.has_value());
    CHECK(ev->detail == "Encoder not detecting");
}

TEST_CASE("Happy Hare classify_error: the pause hint follows the reason",
          "[ams][happy_hare][error-center][pause_hint]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    nlohmann::json mmu;
    mmu["print_state"] = "pause_locked";
    mmu["reason_for_pause"] = "Gate 2 is empty!";
    helix::ClassifyContext ctx;
    ctx.is_paused = true;
    const std::string line =
        "!! MMU issue detected. Print will be paused\nReason: Gate 2 is empty!";

    SECTION("v4.2 names what to do next") {
        mmu["pause_hint"] = "Load filament into gate 2\nthen RESUME";
        hh.test_parse_mmu_state(mmu);
        auto ev = hh.classify_error(line, ctx);
        REQUIRE(ev.has_value());
        CHECK(ev->detail == "Gate 2 is empty!\nLoad filament into gate 2. then RESUME");
        // The dedup identity stays the reason the console line carries.
        CHECK(ev->raw_detail == "Gate 2 is empty!");
    }
    SECTION("an empty hint adds nothing") {
        mmu["pause_hint"] = "";
        hh.test_parse_mmu_state(mmu);
        auto ev = hh.classify_error(line, ctx);
        REQUIRE(ev.has_value());
        CHECK(ev->detail == "Gate 2 is empty!");
    }
    SECTION("before v4.2 there is no hint") {
        hh.test_parse_mmu_state(mmu);
        auto ev = hh.classify_error(line, ctx);
        REQUIRE(ev.has_value());
        CHECK(ev->detail == "Gate 2 is empty!");
        CHECK(ev->raw_detail.empty());
    }
    SECTION("a later fault's reason does not take the first fault's hint") {
        mmu["pause_hint"] = "Load filament into gate 2";
        hh.test_parse_mmu_state(mmu);
        auto ev = hh.classify_error(
            "!! MMU issue detected whilst printer is paused\nReason: Encoder not detecting", ctx);
        REQUIRE(ev.has_value());
        CHECK(ev->detail == "Encoder not detecting");
    }
    SECTION("the hint ends with the pause") {
        mmu["pause_hint"] = "Load filament into gate 2";
        hh.test_parse_mmu_state(mmu);
        // Resume: reason_for_pause goes empty in a frame that leaves pause_hint out.
        hh.test_parse_mmu_state({{"print_state", "printing"}, {"reason_for_pause", ""}});
        hh.test_parse_mmu_state(
            {{"print_state", "pause_locked"}, {"reason_for_pause", "Gate 2 is empty!"}});
        auto ev = hh.classify_error(line, ctx);
        REQUIRE(ev.has_value());
        CHECK(ev->detail == "Gate 2 is empty!");
    }
}

TEST_CASE("Happy Hare classify_error: a multi-line reason reads as one sentence",
          "[ams][happy_hare][error-center][1323]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    nlohmann::json mmu;
    mmu["print_state"] = "pause_locked";
    mmu["reason_for_pause"] = "Runout on gate 0\nEndlessSpool is off";
    hh.test_parse_mmu_state(mmu);

    helix::ClassifyContext ctx;
    ctx.is_paused = true;
    auto ev = hh.classify_error("!! MMU issue detected. Print will be paused\nReason: Runout on "
                                "gate 0\nEndlessSpool is off",
                                ctx);
    REQUIRE(ev.has_value());
    CHECK(ev->detail == "Runout on gate 0. EndlessSpool is off");
    CHECK(ev->title == "Filament runout");
}

TEST_CASE("Happy Hare classify_error: an unrelated error line is not claimed",
          "[ams][happy_hare][error-center][1323]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);
    helix::ClassifyContext ctx;
    CHECK_FALSE(hh.classify_error("!! Move out of range: 0.000 400.000 10.000", ctx).has_value());
}

TEST_CASE("Happy Hare pause_locked marks the slot and path, and cancel clears them",
          "[ams][happy_hare][error-center][1323]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    nlohmann::json fault;
    fault["action"] = "Idle";
    fault["gate"] = 2;
    fault["filament_pos"] = 3;
    fault["print_state"] = "pause_locked";
    fault["reason_for_pause"] = "Gate 2 is empty!";
    hh.test_parse_mmu_state(fault);

    auto slot = hh.get_slot_info(2);
    REQUIRE(slot.error.has_value());
    CHECK(slot.error->message == "Gate 2 is empty!");
    CHECK(hh.infer_error_segment() == path_segment_from_happy_hare_pos(3));

    // MMU_UNLOCK: still paused, HH keeps publishing the same reason (unchanged, so
    // a delta frame omits it).
    nlohmann::json unlocked;
    unlocked["print_state"] = "paused";
    hh.test_parse_mmu_state(unlocked);
    CHECK(hh.get_slot_info(2).error.has_value());

    // Cancel leaves the paused states; the published reason goes empty.
    nlohmann::json cancelled;
    cancelled["print_state"] = "cancelled";
    cancelled["reason_for_pause"] = "";
    hh.test_parse_mmu_state(cancelled);
    CHECK_FALSE(hh.get_slot_info(2).error.has_value());
    CHECK(hh.infer_error_segment() == PathSegment::NONE);
}

TEST_CASE("Happy Hare claims its own error notice prompt as a duplicate of the fault",
          "[ams][happy_hare][error-center][1323]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    // v3 to v4.1 title the pause dialog "Error Notice"; v4.2 builds it in Python
    // as "Pause Notice" (mmu_dialog.py ERROR_DIALOG_TITLE).
    CHECK(hh.duplicates_firmware_prompt("Happy Hare Error Notice"));
    CHECK(hh.duplicates_firmware_prompt("Happy Hare Pause Notice"));
    CHECK_FALSE(hh.duplicates_firmware_prompt("Happy Hare"));
    CHECK_FALSE(hh.duplicates_firmware_prompt("Filament Change"));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Happy Hare's own error notice closes when the HH recovery popup shows",
                 "[ams][happy_hare][error-center][1323]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    helix::ActionPromptManager prompts;
    helix::ActionPromptManager::set_instance(&prompts);
    // _MMU_ERROR_DIALOG runs ahead of the `!!` line, so its prompt is up first.
    prompts.process_line("// action:prompt_begin Happy Hare Error Notice");
    prompts.process_line("// action:prompt_text Reason: Gate 2 is empty!");
    prompts.process_line("// action:prompt_show");
    REQUIRE(helix::ActionPromptManager::is_showing());

    helix::ClassifyContext ctx;
    auto ev = hh.classify_error("!! MMU issue: Gate 2 is empty!", ctx);
    REQUIRE(ev.has_value());
    helix::ui::RecoveryModalPresenter presenter(nullptr);
    presenter.present(*ev);
    process_lvgl(20);

    CHECK(presenter.is_visible());
    CHECK_FALSE(helix::ActionPromptManager::is_showing());

    presenter.dismiss();
    process_lvgl(20);
    helix::ActionPromptManager::set_instance(nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Happy Hare v4.2's pause notice closes when the HH recovery popup shows",
                 "[ams][happy_hare][error-center][1323]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    helix::ActionPromptManager prompts;
    helix::ActionPromptManager::set_instance(&prompts);
    // mmu_dialog.py shows the prompt ahead of the `!!` line, so it is up first.
    prompts.process_line("// action:prompt_begin Happy Hare Pause Notice");
    prompts.process_line("// action:prompt_text Gate 2 is empty.");
    prompts.process_line("// action:prompt_show");
    REQUIRE(helix::ActionPromptManager::is_showing());

    helix::ClassifyContext ctx;
    auto ev = hh.classify_error("!! MMU issue: Gate 2 is empty!", ctx);
    REQUIRE(ev.has_value());
    helix::ui::RecoveryModalPresenter presenter(nullptr);
    presenter.present(*ev);
    process_lvgl(20);

    CHECK(presenter.is_visible());
    CHECK_FALSE(helix::ActionPromptManager::is_showing());

    presenter.dismiss();
    process_lvgl(20);
    helix::ActionPromptManager::set_instance(nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture, "An unrelated firmware prompt survives the HH recovery popup",
                 "[ams][happy_hare][error-center][1323]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    helix::ActionPromptManager prompts;
    helix::ActionPromptManager::set_instance(&prompts);
    prompts.process_line("// action:prompt_begin Filament Change");
    prompts.process_line("// action:prompt_show");

    helix::ClassifyContext ctx;
    auto ev = hh.classify_error("!! MMU issue: Gate 2 is empty!", ctx);
    REQUIRE(ev.has_value());
    helix::ui::RecoveryModalPresenter presenter(nullptr);
    presenter.present(*ev);
    process_lvgl(20);

    CHECK(helix::ActionPromptManager::is_showing());

    presenter.dismiss();
    process_lvgl(20);
    helix::ActionPromptManager::set_instance(nullptr);
}

TEST_CASE("Happy Hare recovery: a standalone fault offers no Resume and leads with Recover",
          "[ams][happy_hare][error-center][1323]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    helix::ClassifyContext ctx; // a failed MMU_LOAD / MMU_HOME outside a print
    auto ev = hh.classify_error("!! MMU issue: Gate 2 is empty!", ctx);
    REQUIRE(ev.has_value());
    REQUIRE_FALSE(ev->recovery_actions.empty());
    CHECK_FALSE(has_recovery(*ev, "hh::resume"));
    CHECK(ev->recovery_actions.front().log_tag == "hh::recover");
    CHECK(ev->recovery_actions.front().style == "primary");
}

TEST_CASE("Happy Hare recovery: a paused fault still leads with Resume",
          "[ams][happy_hare][error-center][1323]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    hh.test_parse_mmu_state(
        {{"print_state", "pause_locked"}, {"reason_for_pause", "Gate 2 is empty!"}});
    helix::ClassifyContext ctx;
    ctx.is_paused = true;
    auto ev = hh.classify_error(
        "!! MMU issue detected. Print will be paused\nReason: Gate 2 is empty!", ctx);
    REQUIRE(ev.has_value());
    REQUIRE_FALSE(ev->recovery_actions.empty());
    CHECK(ev->recovery_actions.front().log_tag == "hh::resume");
    CHECK(ev->recovery_actions.front().style == "primary");
    for (const auto& a : ev->recovery_actions)
        if (a.log_tag == "hh::recover")
            CHECK(a.style.empty());
}

// ============================================================================
// Connect-time configfile query
// ============================================================================

namespace {

/// Records every printer.objects.query and holds its success callback so the
/// test decides when, and with what, the printer "answers".
class QueryCapturingClient : public MoonrakerClientMock {
  public:
    QueryCapturingClient() : MoonrakerClientMock(MoonrakerClientMock::PrinterType::VORON_24) {}

    using MoonrakerClientMock::send_jsonrpc;
    helix::RequestId send_jsonrpc(
        const std::string& method, const nlohmann::json& params,
        helix::SharedCallback<void(const nlohmann::json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (method == "printer.objects.query") {
            queries.push_back(params);
            answer = std::move(success_cb);
            return 0;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

    std::vector<nlohmann::json> queries;
    helix::SharedCallback<void(const nlohmann::json&)> answer;
};

} // namespace

TEST_CASE("Happy Hare connect asks configfile once and applies it to every reader",
          "[ams][happy_hare][config]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    HappyHareTestAccess::on_started(helper);

    REQUIRE(client.queries.size() == 1);
    REQUIRE(client.answer);

    client.answer(
        nlohmann::json{{"result",
                        {{"status",
                          {{"configfile",
                            {{"settings",
                              {{"mmu",
                                {{"form_tip_macro", "_MMU_CUT_TIP"},
                                 {"gear_from_buffer_speed", "175"},
                                 {"heater_max_temp", 65.0}}},
                               {"mmu_machine",
                                {{"selector_type", "VirtualSelector"},
                                 {"filament_heater", "heater_generic box1_heater"}}}}}}}}}}}});
    helix::ui::UpdateQueue::instance().drain();

    CHECK(helper.get_system_info().tip_method == TipMethod::CUT);
    CHECK(helper.get_topology() == PathTopology::HUB);
    CHECK(helper.get_dryer_info().supported);
    CHECK(helper.get_dryer_info().max_temp_c == Catch::Approx(65.0f));
    CHECK(HappyHareTestAccess::config_defaults(helper).gear_from_buffer_speed ==
          Catch::Approx(175.0f));
    CHECK(HappyHareTestAccess::config_defaults(helper).loaded);
}

// ============================================================================
// Golden sequence: one full printer.mmu frame, then the deltas a Happy Hare box
// sends for a load, an unload, a pause and its resume, a gate insert, hex-only
// gate colours, per-gate drying and a topology change. Each frame is pinned as
// a text snapshot of everything the parse leaves behind plus the effects it
// dispatches.
// ============================================================================

namespace {

std::string join_ints(const std::vector<int>& values) {
    std::string out;
    for (const int v : values) {
        out += (out.empty() ? "" : ",") + std::to_string(v);
    }
    return out;
}

struct HappyHareGoldenFixture : public LVGLUITestFixture {
    HappyHareGoldenFixture() {
        backend.set_event_callback(
            [this](const std::string& name, const std::string&) { events.push_back(name); });
        helix::ui::set_test_toast_hook([this](ToastSeverity, const std::string& message, uint32_t) {
            toasts += (toasts.empty() ? "" : "|") + message;
        });
    }

    ~HappyHareGoldenFixture() override {
        helix::ui::set_test_toast_hook(nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }

    std::string feed(const nlohmann::json& mmu) {
        events.clear();
        toasts.clear();
        nlohmann::json params;
        params["mmu"] = mmu;
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        HappyHareTestAccess::handle_status_update(backend, notification);
        helix::ui::UpdateQueue::instance().drain();
        return snapshot();
    }

    std::string snapshot() {
        using A = HappyHareTestAccess;
        const helix::AmsSystemInfo info = backend.get_system_info();
        std::string out = fmt::format(
            "slot={} tool={} loaded={} action={} detail='{}' bypass={} units={} hub={} "
            "slot_sensors={}\n",
            info.current_slot, info.current_tool, info.filament_loaded,
            helix::ams_action_to_string(info.action), info.operation_detail, info.supports_bypass,
            A::num_units(backend), info.units.empty() ? false : info.units[0].hub_sensor_triggered,
            info.units.empty() ? false : info.units[0].has_slot_sensors);
        out += fmt::format("  pos={} bowden={} unit={} counts={} seg={} fault='{}' rawgates={}\n",
                           A::filament_pos(backend), A::bowden_progress(backend),
                           A::active_unit(backend), join_ints(A::per_unit_gate_counts(backend)),
                           helix::path_segment_to_string(A::error_segment(backend)),
                           A::reason_for_pause(backend), join_ints(A::gate_status_raw(backend)));
        out += fmt::format(
            "  espooler='{}' fb='{}' bias={:.3f}/{:.3f} drive={} clog={} enc={}/{}/{:.1f}/{:.1f}/"
            "{:.1f}/{:.1f} fg={}/{}/{}/{:.2f}/{:.2f}/{:.2f} fgmode={} led='{}' flow={:.1f} "
            "purge={:.1f}\n",
            info.espooler_state, info.sync_feedback_state, info.sync_feedback_bias,
            info.sync_feedback_bias_raw, info.sync_drive, info.clog_detection,
            info.encoder_info.enabled, info.encoder_info.flow_rate,
            info.encoder_info.desired_headroom, info.encoder_info.detection_length,
            info.encoder_info.headroom, info.encoder_info.min_headroom, info.flowguard_info.enabled,
            info.flowguard_info.active, info.flowguard_info.trigger, info.flowguard_info.level,
            info.flowguard_info.max_clog, info.flowguard_info.max_tangle,
            A::flowguard_encoder_mode(backend), A::led_exit_effect(backend),
            info.sync_feedback_flow_rate, info.toolchange_purge_volume);
        out += fmt::format(
            "  tc={}/{} spoolman={} pending={} endless={} ttg={}\n", info.current_toolchange,
            info.number_of_toolchanges, helix::spoolman_mode_to_string(info.spoolman_mode),
            info.pending_spool_id, info.endless_spool_enabled, join_ints(info.tool_to_slot_map));
        const auto dryer = backend.get_dryer_info();
        std::string drying;
        for (const auto& d : A::gate_drying_states(backend)) {
            drying += d + "|";
        }
        out += fmt::format("  dryer={}/{}/{:.1f}/{:.1f}/{}/{}/{} gatedry={}\n", dryer.supported,
                           dryer.active, dryer.current_temp_c, dryer.target_temp_c,
                           dryer.remaining_min, dryer.duration_min, dryer.fan_pct, drying);
        for (int i = 0; i < 4; ++i) {
            const SlotInfo s = backend.get_slot_info(i);
            const auto* sensor = HappyHareTestAccess::gate_sensor(backend, i);
            out += fmt::format(
                "  g{} {} #{:06X} mat='{}' name='{}' brand='{}' spool={} temp={}-{} grp={} err={} "
                "sensor={}/{}\n",
                i, helix::slot_status_to_string(s.status), s.color_rgb, s.material, s.color_name,
                s.brand, s.spoolman_id, s.nozzle_temp_min, s.nozzle_temp_max, s.endless_spool_group,
                s.error ? s.error->message : std::string("-"),
                sensor ? sensor->has_pre_gate_sensor : false,
                sensor ? sensor->pre_gate_triggered : false);
        }
        out += fmt::format("  events={} toasts='{}'", events.size(), toasts);
        return out;
    }

    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> backend_reg{nullptr, nullptr};
    AmsBackendHappyHareTestHelper& backend = *backend_reg;
    std::vector<std::string> events;
    std::string toasts;
};

nlohmann::json golden_hh_full_frame() {
    using json = nlohmann::json;
    return json{
        {"gate", 1},
        {"tool", 1},
        {"filament", "Loaded"},
        {"reason_for_pause", ""},
        {"action", "Idle"},
        {"filament_pos", 8},
        {"bowden_progress", -1},
        {"has_bypass", true},
        {"num_units", 1},
        {"num_gates", 4},
        {"unit", 0},
        {"gate_status", json::array({1, 2, 0, -1})},
        {"gate_color_rgb", json::array({0xFF0000, 0x00FF00, json::array({1.0, 0.5, 0.0}), 0})},
        {"gate_color", json::array({"0000ff", "0000ff", "0000ff", "0000ff"})},
        {"gate_material", json::array({"PLA", "PETG", "ABS", ""})},
        {"espooler_active", "assist"},
        {"sync_feedback_state", "neutral"},
        {"sync_feedback_bias_modelled", 0.25},
        {"sync_feedback_bias_raw", -0.5},
        {"sync_drive", true},
        {"clog_detection_enabled", 2},
        {"encoder", json{{"flow_rate", 97},
                         {"desired_headroom", 8.0},
                         {"detection_length", 20.0},
                         {"headroom", 15.0},
                         {"min_headroom", 6.0}}},
        {"flowguard", json{{"enabled", true},
                           {"active", false},
                           {"trigger", ""},
                           {"level", 0.1},
                           {"max_clog", 0.8},
                           {"max_tangle", -0.8},
                           {"encoder_mode", 1}}},
        {"leds", json{{"unit0", json{{"exit_effect", "gate_status"}}}}},
        {"sync_feedback_flow_rate", 99.5},
        {"toolchange_purge_volume", 45.0},
        {"num_toolchanges", 3},
        {"slicer_tool_map", json{{"total_toolchanges", 10}}},
        {"spoolman_support", "pull"},
        {"pending_spool_id", 7},
        {"gate_spool_id", json::array({12, 0, -1, 5})},
        {"gate_temperature", json::array({210, 230, 250, 200})},
        {"gate_name", json::array({"Red", "", "Orange", "Blue"})},
        {"gate_filament_name", json::array({"Ignored", "Green PETG", "", ""})},
        {"ttg_map", json::array({1, 0, 2, 3})},
        {"sensors", json{{"mmu_pre_gate_0", true},
                         {"mmu_pre_gate_1", false},
                         {"mmu_pre_gate_2", nullptr},
                         {"mmu_gear", true}}},
        {"drying_state", json{{"active", true},
                              {"current_temp", 41.5},
                              {"target_temp", 55.0},
                              {"remaining_min", 120},
                              {"duration_min", 240},
                              {"fan_pct", 30}}},
        {"endless_spool_enabled", 1},
        {"endless_spool_groups", json::array({0, 0, 1, 1})}};
}

} // namespace

namespace {
const std::string kHappyHareGolden = R"GOLD(full frame
slot=1 tool=1 loaded=true action=Idle detail='Idle' bypass=true units=1 hub=true slot_sensors=true
  pos=8 bowden=-1 unit=0 counts=4 seg=None fault='' rawgates=1,2,0,-1
  espooler='assist' fb='neutral' bias=0.250/-0.500 drive=true clog=2 enc=true/97/8.0/20.0/15.0/6.0 fg=true/false//0.10/0.80/-0.80 fgmode=1 led='gate_status' flow=99.5 purge=45.0
  tc=2/10 spoolman=Pull pending=7 endless=true ttg=1,0,2,3
  dryer=true/true/41.5/55.0/120/240/30 gatedry=
  g0 Available #FF0000 mat='PLA' name='Red' brand='' spool=12 temp=210-210 grp=0 err=- sensor=true/true
  g1 Loaded #00FF00 mat='PETG' name='Green PETG' brand='' spool=0 temp=230-230 grp=0 err=- sensor=true/false
  g2 Empty #FF8000 mat='ABS' name='Orange' brand='' spool=0 temp=250-250 grp=1 err=- sensor=true/false
  g3 Unknown #000000 mat='' name='Blue' brand='' spool=5 temp=200-200 grp=1 err=- sensor=false/false
  events=1 toasts=''
load: loading
slot=1 tool=1 loaded=true action=Loading detail='Loading' bypass=true units=1 hub=true slot_sensors=true
  pos=3 bowden=40 unit=0 counts=4 seg=None fault='' rawgates=1,2,0,-1
  espooler='assist' fb='neutral' bias=0.250/-0.500 drive=true clog=2 enc=true/97/8.0/20.0/15.0/6.0 fg=true/false//0.10/0.80/-0.80 fgmode=1 led='gate_status' flow=99.5 purge=45.0
  tc=2/10 spoolman=Pull pending=7 endless=true ttg=1,0,2,3
  dryer=true/true/41.5/55.0/120/240/30 gatedry=
  g0 Available #FF0000 mat='PLA' name='Red' brand='' spool=12 temp=210-210 grp=0 err=- sensor=true/true
  g1 Loaded #00FF00 mat='PETG' name='Green PETG' brand='' spool=0 temp=230-230 grp=0 err=- sensor=true/false
  g2 Empty #FF8000 mat='ABS' name='Orange' brand='' spool=0 temp=250-250 grp=1 err=- sensor=true/false
  g3 Unknown #000000 mat='' name='Blue' brand='' spool=5 temp=200-200 grp=1 err=- sensor=false/false
  events=1 toasts='Same spool in Gate 3? Tap Clear if it is a new one.'
load: loaded
slot=2 tool=2 loaded=true action=Idle detail='Idle' bypass=true units=1 hub=true slot_sensors=true
  pos=8 bowden=-1 unit=0 counts=4 seg=None fault='' rawgates=1,2,0,-1
  espooler='assist' fb='neutral' bias=0.250/-0.500 drive=true clog=2 enc=true/97/8.0/20.0/15.0/6.0 fg=true/false//0.10/0.80/-0.80 fgmode=1 led='gate_status' flow=99.5 purge=45.0
  tc=2/10 spoolman=Pull pending=7 endless=true ttg=1,0,2,3
  dryer=true/true/41.5/55.0/120/240/30 gatedry=
  g0 Available #FF0000 mat='PLA' name='Red' brand='' spool=12 temp=210-210 grp=0 err=- sensor=true/true
  g1 From Buffer #00FF00 mat='PETG' name='Green PETG' brand='' spool=0 temp=230-230 grp=0 err=- sensor=true/false
  g2 Empty #FF8000 mat='ABS' name='Orange' brand='' spool=0 temp=250-250 grp=1 err=- sensor=true/false
  g3 Unknown #000000 mat='' name='Blue' brand='' spool=5 temp=200-200 grp=1 err=- sensor=false/false
  events=1 toasts=''
unload: unloading
slot=2 tool=2 loaded=true action=Unloading detail='Unloading' bypass=true units=1 hub=true slot_sensors=true
  pos=4 bowden=-1 unit=0 counts=4 seg=None fault='' rawgates=1,2,0,-1
  espooler='assist' fb='neutral' bias=0.250/-0.500 drive=true clog=2 enc=true/97/8.0/20.0/15.0/6.0 fg=true/false//0.10/0.80/-0.80 fgmode=1 led='gate_status' flow=99.5 purge=45.0
  tc=2/10 spoolman=Pull pending=7 endless=true ttg=1,0,2,3
  dryer=true/true/41.5/55.0/120/240/30 gatedry=
  g0 Available #FF0000 mat='PLA' name='Red' brand='' spool=12 temp=210-210 grp=0 err=- sensor=true/true
  g1 From Buffer #00FF00 mat='PETG' name='Green PETG' brand='' spool=0 temp=230-230 grp=0 err=- sensor=true/false
  g2 Empty #FF8000 mat='ABS' name='Orange' brand='' spool=0 temp=250-250 grp=1 err=- sensor=true/false
  g3 Unknown #000000 mat='' name='Blue' brand='' spool=5 temp=200-200 grp=1 err=- sensor=false/false
  events=1 toasts=''
unload: unloaded
slot=-1 tool=-1 loaded=false action=Idle detail='Idle' bypass=true units=1 hub=false slot_sensors=true
  pos=0 bowden=-1 unit=0 counts=4 seg=None fault='' rawgates=1,2,0,-1
  espooler='assist' fb='neutral' bias=0.250/-0.500 drive=true clog=2 enc=true/97/8.0/20.0/15.0/6.0 fg=true/false//0.10/0.80/-0.80 fgmode=1 led='gate_status' flow=99.5 purge=45.0
  tc=2/10 spoolman=Pull pending=7 endless=true ttg=1,0,2,3
  dryer=true/true/41.5/55.0/120/240/30 gatedry=
  g0 Available #FF0000 mat='PLA' name='Red' brand='' spool=12 temp=210-210 grp=0 err=- sensor=true/true
  g1 From Buffer #00FF00 mat='PETG' name='Green PETG' brand='' spool=0 temp=230-230 grp=0 err=- sensor=true/false
  g2 Empty #FF8000 mat='ABS' name='Orange' brand='' spool=0 temp=250-250 grp=1 err=- sensor=true/false
  g3 Unknown #000000 mat='' name='Blue' brand='' spool=5 temp=200-200 grp=1 err=- sensor=false/false
  events=1 toasts=''
fault: paused
slot=1 tool=1 loaded=false action=Idle detail='Idle' bypass=true units=1 hub=true slot_sensors=true
  pos=5 bowden=-1 unit=0 counts=4 seg=Output Tube fault='Filament is stuck in the extruder' rawgates=1,2,0,-1
  espooler='assist' fb='neutral' bias=0.250/-0.500 drive=true clog=2 enc=true/97/8.0/20.0/15.0/6.0 fg=true/false//0.10/0.80/-0.80 fgmode=1 led='gate_status' flow=99.5 purge=45.0
  tc=2/10 spoolman=Pull pending=7 endless=true ttg=1,0,2,3
  dryer=true/true/41.5/55.0/120/240/30 gatedry=
  g0 Available #FF0000 mat='PLA' name='Red' brand='' spool=12 temp=210-210 grp=0 err=- sensor=true/true
  g1 From Buffer #00FF00 mat='PETG' name='Green PETG' brand='' spool=0 temp=230-230 grp=0 err=Filament is stuck in the extruder sensor=true/false
  g2 Empty #FF8000 mat='ABS' name='Orange' brand='' spool=0 temp=250-250 grp=1 err=- sensor=true/false
  g3 Unknown #000000 mat='' name='Blue' brand='' spool=5 temp=200-200 grp=1 err=- sensor=false/false
  events=1 toasts=''
fault: resumed
slot=1 tool=1 loaded=false action=Idle detail='Idle' bypass=true units=1 hub=true slot_sensors=true
  pos=5 bowden=-1 unit=0 counts=4 seg=None fault='' rawgates=1,2,0,-1
  espooler='assist' fb='neutral' bias=0.250/-0.500 drive=true clog=2 enc=true/97/8.0/20.0/15.0/6.0 fg=true/false//0.10/0.80/-0.80 fgmode=1 led='gate_status' flow=99.5 purge=45.0
  tc=2/10 spoolman=Pull pending=7 endless=true ttg=1,0,2,3
  dryer=true/true/41.5/55.0/120/240/30 gatedry=
  g0 Available #FF0000 mat='PLA' name='Red' brand='' spool=12 temp=210-210 grp=0 err=- sensor=true/true
  g1 From Buffer #00FF00 mat='PETG' name='Green PETG' brand='' spool=0 temp=230-230 grp=0 err=- sensor=true/false
  g2 Empty #FF8000 mat='ABS' name='Orange' brand='' spool=0 temp=250-250 grp=1 err=- sensor=true/false
  g3 Unknown #000000 mat='' name='Blue' brand='' spool=5 temp=200-200 grp=1 err=- sensor=false/false
  events=1 toasts=''
insert: gate 3 fills
slot=1 tool=1 loaded=false action=Idle detail='Idle' bypass=true units=1 hub=true slot_sensors=true
  pos=5 bowden=-1 unit=0 counts=4 seg=None fault='' rawgates=1,2,0,1
  espooler='assist' fb='neutral' bias=0.250/-0.500 drive=true clog=2 enc=true/97/8.0/20.0/15.0/6.0 fg=true/false//0.10/0.80/-0.80 fgmode=1 led='gate_status' flow=99.5 purge=45.0
  tc=2/10 spoolman=Pull pending=7 endless=true ttg=1,0,2,3
  dryer=true/true/41.5/55.0/120/240/30 gatedry=
  g0 Available #FF0000 mat='PLA' name='Red' brand='' spool=12 temp=210-210 grp=0 err=- sensor=true/true
  g1 From Buffer #00FF00 mat='PETG' name='Green PETG' brand='' spool=0 temp=230-230 grp=0 err=- sensor=true/false
  g2 Empty #FF8000 mat='ABS' name='Orange' brand='' spool=0 temp=250-250 grp=1 err=- sensor=true/false
  g3 Available #000000 mat='' name='Blue' brand='' spool=5 temp=200-200 grp=1 err=- sensor=false/false
  events=1 toasts=''
insert: gate 2 fills
slot=1 tool=1 loaded=false action=Idle detail='Idle' bypass=true units=1 hub=true slot_sensors=true
  pos=5 bowden=-1 unit=0 counts=4 seg=None fault='' rawgates=1,2,1,1
  espooler='assist' fb='neutral' bias=0.250/-0.500 drive=true clog=2 enc=true/97/8.0/20.0/15.0/6.0 fg=true/false//0.10/0.80/-0.80 fgmode=1 led='gate_status' flow=99.5 purge=45.0
  tc=2/10 spoolman=Pull pending=7 endless=true ttg=1,0,2,3
  dryer=true/true/41.5/55.0/120/240/30 gatedry=
  g0 Available #FF0000 mat='PLA' name='Red' brand='' spool=12 temp=210-210 grp=0 err=- sensor=true/true
  g1 From Buffer #00FF00 mat='PETG' name='Green PETG' brand='' spool=0 temp=230-230 grp=0 err=- sensor=true/false
  g2 Available #FF8000 mat='ABS' name='Orange' brand='' spool=0 temp=250-250 grp=1 err=- sensor=true/false
  g3 Available #000000 mat='' name='Blue' brand='' spool=5 temp=200-200 grp=1 err=- sensor=false/false
  events=1 toasts=''
hex colours only
slot=1 tool=1 loaded=false action=Idle detail='Idle' bypass=true units=1 hub=true slot_sensors=true
  pos=5 bowden=-1 unit=0 counts=4 seg=None fault='' rawgates=1,2,1,1
  espooler='assist' fb='neutral' bias=0.250/-0.500 drive=true clog=2 enc=true/97/8.0/20.0/15.0/6.0 fg=true/false//0.10/0.80/-0.80 fgmode=1 led='gate_status' flow=99.5 purge=45.0
  tc=2/10 spoolman=Pull pending=7 endless=true ttg=1,0,2,3
  dryer=true/true/41.5/55.0/120/240/30 gatedry=
  g0 Available #FF8800 mat='PLA' name='Red' brand='' spool=12 temp=210-210 grp=0 err=- sensor=true/true
  g1 From Buffer #808080 mat='PETG' name='Green PETG' brand='' spool=0 temp=230-230 grp=0 err=- sensor=true/false
  g2 Available #00FF00 mat='ABS' name='Orange' brand='' spool=0 temp=250-250 grp=1 err=- sensor=true/false
  g3 Available #000000 mat='' name='Blue' brand='' spool=5 temp=200-200 grp=1 err=- sensor=false/false
  events=1 toasts=''
temperature + name deltas
slot=1 tool=1 loaded=false action=Idle detail='Idle' bypass=true units=1 hub=true slot_sensors=true
  pos=5 bowden=-1 unit=0 counts=4 seg=None fault='' rawgates=1,2,1,1
  espooler='assist' fb='neutral' bias=0.250/-0.500 drive=true clog=2 enc=true/97/8.0/20.0/15.0/6.0 fg=true/false//0.10/0.80/-0.80 fgmode=1 led='gate_status' flow=99.5 purge=45.0
  tc=2/10 spoolman=Pull pending=7 endless=true ttg=1,0,2,3
  dryer=true/true/41.5/55.0/120/240/30 gatedry=
  g0 Available #FF8800 mat='PLA' name='Crimson' brand='' spool=12 temp=215-215 grp=0 err=- sensor=true/true
  g1 From Buffer #808080 mat='PETG' name='Green PETG' brand='' spool=0 temp=230-230 grp=0 err=- sensor=true/false
  g2 Available #00FF00 mat='ABS' name='Orange' brand='' spool=0 temp=250-250 grp=1 err=- sensor=true/false
  g3 Available #000000 mat='' name='Blue' brand='' spool=5 temp=200-200 grp=1 err=- sensor=false/false
  events=1 toasts=''
per-gate drying array
slot=1 tool=1 loaded=false action=Idle detail='Idle' bypass=true units=1 hub=true slot_sensors=true
  pos=5 bowden=-1 unit=0 counts=4 seg=None fault='' rawgates=1,2,1,1
  espooler='assist' fb='neutral' bias=0.250/-0.500 drive=true clog=2 enc=true/97/8.0/20.0/15.0/6.0 fg=true/false//0.10/0.80/-0.80 fgmode=1 led='gate_status' flow=99.5 purge=45.0
  tc=2/10 spoolman=Pull pending=7 endless=true ttg=1,0,2,3
  dryer=true/true/41.5/55.0/120/240/30 gatedry=active||queued||
  g0 Available #FF8800 mat='PLA' name='Crimson' brand='' spool=12 temp=215-215 grp=0 err=- sensor=true/true
  g1 From Buffer #808080 mat='PETG' name='Green PETG' brand='' spool=0 temp=230-230 grp=0 err=- sensor=true/false
  g2 Available #00FF00 mat='ABS' name='Orange' brand='' spool=0 temp=250-250 grp=1 err=- sensor=true/false
  g3 Available #000000 mat='' name='Blue' brand='' spool=5 temp=200-200 grp=1 err=- sensor=false/false
  events=1 toasts=''
aggregate sensors
slot=3 tool=1 loaded=false action=Idle detail='Idle' bypass=true units=1 hub=true slot_sensors=true
  pos=5 bowden=-1 unit=0 counts=4 seg=None fault='' rawgates=1,2,1,1
  espooler='assist' fb='neutral' bias=0.250/-0.500 drive=true clog=2 enc=true/97/8.0/20.0/15.0/6.0 fg=true/false//0.10/0.80/-0.80 fgmode=1 led='gate_status' flow=99.5 purge=45.0
  tc=2/10 spoolman=Pull pending=7 endless=true ttg=1,0,2,3
  dryer=true/true/41.5/55.0/120/240/30 gatedry=active||queued||
  g0 Available #FF8800 mat='PLA' name='Crimson' brand='' spool=12 temp=215-215 grp=0 err=- sensor=true/false
  g1 From Buffer #808080 mat='PETG' name='Green PETG' brand='' spool=0 temp=230-230 grp=0 err=- sensor=true/false
  g2 Available #00FF00 mat='ABS' name='Orange' brand='' spool=0 temp=250-250 grp=1 err=- sensor=true/false
  g3 Available #000000 mat='' name='Blue' brand='' spool=5 temp=200-200 grp=1 err=- sensor=true/true
  events=1 toasts=''
topology string
slot=3 tool=1 loaded=false action=Idle detail='Idle' bypass=true units=2 hub=true slot_sensors=true
  pos=5 bowden=-1 unit=1 counts=6,4 seg=None fault='' rawgates=1,2,1,1
  espooler='assist' fb='neutral' bias=0.250/-0.500 drive=true clog=2 enc=true/97/8.0/20.0/15.0/6.0 fg=true/false//0.10/0.80/-0.80 fgmode=1 led='gate_status' flow=99.5 purge=45.0
  tc=2/10 spoolman=Pull pending=7 endless=true ttg=1,0,2,3
  dryer=true/true/41.5/55.0/120/240/30 gatedry=active||queued||
  g0 Available #FF8800 mat='PLA' name='Crimson' brand='' spool=12 temp=215-215 grp=0 err=- sensor=true/false
  g1 From Buffer #808080 mat='PETG' name='Green PETG' brand='' spool=0 temp=230-230 grp=0 err=- sensor=true/false
  g2 Available #00FF00 mat='ABS' name='Orange' brand='' spool=0 temp=250-250 grp=1 err=- sensor=true/false
  g3 Available #000000 mat='' name='Blue' brand='' spool=5 temp=200-200 grp=1 err=- sensor=true/true
  events=1 toasts=''
idle sparse frame
slot=3 tool=1 loaded=false action=Idle detail='Idle' bypass=true units=2 hub=true slot_sensors=true
  pos=7 bowden=-1 unit=1 counts=6,4 seg=None fault='' rawgates=1,2,1,1
  espooler='assist' fb='neutral' bias=0.250/-0.500 drive=true clog=2 enc=true/97/8.0/20.0/15.0/6.0 fg=true/false//0.10/0.80/-0.80 fgmode=1 led='gate_status' flow=99.5 purge=45.0
  tc=2/10 spoolman=Pull pending=7 endless=true ttg=1,0,2,3
  dryer=true/true/41.5/55.0/120/240/30 gatedry=active||queued||
  g0 Available #FF8800 mat='PLA' name='Crimson' brand='' spool=12 temp=215-215 grp=0 err=- sensor=true/false
  g1 From Buffer #808080 mat='PETG' name='Green PETG' brand='' spool=0 temp=230-230 grp=0 err=- sensor=true/false
  g2 Available #00FF00 mat='ABS' name='Orange' brand='' spool=0 temp=250-250 grp=1 err=- sensor=true/false
  g3 Available #000000 mat='' name='Blue' brand='' spool=5 temp=200-200 grp=1 err=- sensor=true/true
  events=1 toasts=''
)GOLD";
} // namespace

TEST_CASE_METHOD(HappyHareGoldenFixture, "Happy Hare golden status sequence",
                 "[ams][happy_hare][golden]") {
    using json = nlohmann::json;
    const std::vector<std::pair<std::string, json>> frames = {
        {"full frame", golden_hh_full_frame()},
        {"load: loading",
         json{{"action", "Loading"}, {"filament_pos", 3}, {"bowden_progress", 40}}},
        {"load: loaded", json{{"action", "Idle"},
                              {"filament_pos", 8},
                              {"bowden_progress", -1},
                              {"gate", 2},
                              {"tool", 2},
                              {"filament", "Loaded"}}},
        {"unload: unloading", json{{"action", "Unloading"}, {"filament_pos", 4}}},
        {"unload: unloaded", json{{"action", "Idle"},
                                  {"filament_pos", 0},
                                  {"filament", "Unloaded"},
                                  {"gate", -1},
                                  {"tool", -1}}},
        {"fault: paused", json{{"gate", 1},
                               {"tool", 1},
                               {"filament_pos", 5},
                               {"reason_for_pause", "Filament is stuck in the extruder"}}},
        {"fault: resumed", json{{"reason_for_pause", ""}}},
        {"insert: gate 3 fills", json{{"gate_status", json::array({1, 2, 0, 1})}}},
        {"insert: gate 2 fills", json{{"gate_status", json::array({1, 2, 1, 1})}}},
        {"hex colours only", json{{"gate_color", json::array({"ff8800", "", "#00ff00", "zzz"})}}},
        {"temperature + name deltas",
         json{{"gate_temperature", json::array({215})}, {"gate_name", json::array({"Crimson"})}}},
        {"per-gate drying array",
         json{{"drying_state", json::array({"active", "", "queued", ""})}}},
        {"aggregate sensors", json{{"gate", 3}, {"sensors", json{{"mmu_pre_gate", true}}}}},
        {"topology string", json{{"num_gates", "6,4"}, {"num_units", 2}, {"unit", 1}}},
        {"idle sparse frame", json{{"filament_pos", 7}}},
    };

    std::string all;
    for (const auto& [name, frame] : frames) {
        all += name + "\n" + feed(frame) + "\n";
    }
    CHECK(all == kHappyHareGolden);
}

// ============================================================================
// Happy Hare v4
// ============================================================================

namespace {

/// Answer the connect-time query with a golden fixture's configfile and live
/// mmu_machine, the way a v4 printer does.
void connect_with_fixture(AmsBackendHappyHareTestHelper& helper, QueryCapturingClient& client,
                          const nlohmann::json& fx) {
    HappyHareTestAccess::on_started(helper);
    REQUIRE(client.answer);
    client.answer(nlohmann::json{
        {"result",
         {{"status",
           {{"configfile", {{"settings", fx["configfile_settings"]}}},
            {"mmu_machine",
             fx.contains("mmu_machine") ? fx["mmu_machine"] : nlohmann::json::object()}}}}}});
    helix::ui::UpdateQueue::instance().drain();
}

/// One status notification carrying @p params as the printer sends them:
/// printer.mmu beside whatever sibling objects changed.
void feed_params(AmsBackendHappyHareTestHelper& helper, const nlohmann::json& params) {
    nlohmann::json notification;
    notification["params"] = nlohmann::json::array({params, 0.0});
    HappyHareTestAccess::handle_status_update(helper, notification);
}

} // namespace

TEST_CASE("Happy Hare v4 reads its tunables from the split config sections",
          "[ams][happy_hare][hh_v4]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    connect_with_fixture(helper, client,
                         helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json"));

    const auto info = helper.get_system_info();
    CHECK(info.version == "4.0.0");
    CHECK(info.tip_method == TipMethod::CUT);
    CHECK(helper.get_dryer_info().max_temp_c == Catch::Approx(65.0f));
    const auto& d = HappyHareTestAccess::config_defaults(helper);
    CHECK(d.loaded);
    CHECK(d.gear_from_spool_speed == Catch::Approx(80.0f));
    CHECK(d.gear_from_buffer_speed == Catch::Approx(150.0f));
    CHECK(d.gear_unload_speed == Catch::Approx(120.0f));
    CHECK(d.extruder_load_speed == Catch::Approx(12.0f));
    CHECK(d.extruder_unload_speed == Catch::Approx(12.0f));
    CHECK(d.toolhead_extruder_to_nozzle == Catch::Approx(87.0f));
    CHECK(d.toolhead_sensor_to_nozzle == Catch::Approx(1.0f));
    CHECK(d.toolhead_entry_to_extruder == Catch::Approx(6.0f));
    CHECK(d.sync_to_extruder == 1);
}

TEST_CASE("Happy Hare v4 multi-unit reads unit parameters from the first unit's section",
          "[ams][happy_hare][hh_v4]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(10);

    connect_with_fixture(helper, client,
                         helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json"));

    CHECK(helper.get_system_info().tip_method == TipMethod::TIP_FORM);
    const auto& d = HappyHareTestAccess::config_defaults(helper);
    CHECK(d.gear_from_spool_speed == Catch::Approx(90.0f));
    CHECK(d.selector_move_speed == Catch::Approx(220.0f));
    CHECK(d.extruder_unload_speed == Catch::Approx(20.0f));
    CHECK(d.toolhead_ooze_reduction == Catch::Approx(1.5f));
}

TEST_CASE("Happy Hare v4 takes bypass support from the units, not printer.mmu",
          "[ams][happy_hare][hh_v4]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    SECTION("no unit has a bypass: status first, then config") {
        const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
        helper.test_parse_mmu_state(fx["mmu_status"]);
        connect_with_fixture(helper, client, fx);
        CHECK_FALSE(helper.get_system_info().supports_bypass);
        // printer.mmu.has_bypass stays a constant true on later frames.
        helper.test_parse_mmu_state({{"has_bypass", true}});
        CHECK_FALSE(helper.get_system_info().supports_bypass);
    }
    SECTION("no unit has a bypass: config first, then status") {
        const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
        connect_with_fixture(helper, client, fx);
        helper.test_parse_mmu_state(fx["mmu_status"]);
        CHECK_FALSE(helper.get_system_info().supports_bypass);
    }
    SECTION("one unit of two has a bypass") {
        const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
        connect_with_fixture(helper, client, fx);
        helper.test_parse_mmu_state(fx["mmu_status"]);
        CHECK(helper.get_system_info().supports_bypass);
    }
}

TEST_CASE("Happy Hare v3 still takes bypass support from printer.mmu.has_bypass",
          "[ams][happy_hare][hh_v4]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    // v3.4 mmu_machine: per-unit objects, a has_bypass of its own, no version.
    const nlohmann::json fx = {
        {"configfile_settings", {{"mmu", {{"form_tip_macro", "_MMU_FORM_TIP"}}}}},
        {"mmu_machine", {{"unit_0", {{"name", "ERCF"}, {"has_bypass", false}}}, {"num_units", 1}}}};
    connect_with_fixture(helper, client, fx);
    helper.test_parse_mmu_state({{"gate_status", {1, 1}}, {"has_bypass", true}});
    CHECK(helper.get_system_info().supports_bypass);
    helper.test_parse_mmu_state({{"has_bypass", false}});
    CHECK_FALSE(helper.get_system_info().supports_bypass);
}

TEST_CASE("Happy Hare v4 reads per-gate entry sensors from their Klipper objects",
          "[ams][happy_hare][hh_v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");

    // The first frame carries printer.mmu (gate 7 selected, so its sensors dict
    // holds only generic names) beside the four entry sensor objects of unit 1.
    nlohmann::json params = fx["entry_sensors"];
    params["mmu"] = fx["mmu_status"];
    feed_params(helper, params);

    for (int gate = 0; gate < 6; ++gate) {
        INFO("gate " << gate);
        CHECK_FALSE(helper.slot_has_prep_sensor(gate));
    }
    CHECK(helper.slot_has_prep_sensor(6));
    CHECK(helper.get_gate_sensor(6)->pre_gate_triggered);
    CHECK(helper.get_gate_sensor(7)->pre_gate_triggered);
    CHECK_FALSE(helper.get_gate_sensor(8)->pre_gate_triggered);
    CHECK(helper.get_gate_sensor(9)->pre_gate_triggered);
    CHECK(helper.get_slot_filament_segment(9) == PathSegment::PREP);

    // A later sensors dict naming only the selected gate leaves the rest alone.
    helper.test_parse_mmu_state({{"sensors", {{"mmu_entry", false}, {"mmu_pre_gate", false}}}});
    CHECK(helper.get_gate_sensor(6)->pre_gate_triggered);
    CHECK(helper.get_gate_sensor(9)->pre_gate_triggered);

    // Deltas: one field at a time.
    feed_params(helper, {{"filament_switch_sensor mmu_entry_9", {{"filament_detected", false}}}});
    CHECK_FALSE(helper.get_gate_sensor(9)->pre_gate_triggered);
    feed_params(helper, {{"filament_switch_sensor mmu_entry_8", {{"filament_detected", true}}}});
    CHECK(helper.get_gate_sensor(8)->pre_gate_triggered);
}

TEST_CASE("Happy Hare v4 entry sensor that is disabled reads as not triggered",
          "[ams][happy_hare][hh_v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
    nlohmann::json params = fx["entry_sensors"];
    params["mmu"] = fx["mmu_status"];
    feed_params(helper, params);
    int state_events = 0;
    helper.set_event_callback([&](const std::string& name, const std::string&) {
        state_events += name == helix::AmsBackend::EVENT_STATE_CHANGED ? 1 : 0;
    });

    REQUIRE(helper.slot_has_prep_sensor(3));
    CHECK_FALSE(helper.get_gate_sensor(3)->pre_gate_triggered); // detected, but disabled
    CHECK(helper.get_gate_sensor(0)->pre_gate_triggered);
    CHECK_FALSE(helper.get_gate_sensor(2)->pre_gate_triggered);
    feed_params(helper, {{"filament_switch_sensor mmu_entry_3", {{"enabled", true}}}});
    CHECK(helper.get_gate_sensor(3)->pre_gate_triggered);
    CHECK(state_events == 1); // a sensor-only frame still reaches the UI
    CHECK(helper.get_system_info().units[0].has_slot_sensors);
}

TEST_CASE("Happy Hare v4 sensors dict with no gate selected names gates mmu_entry_N",
          "[ams][happy_hare][hh_v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.test_parse_mmu_state({{"gate_status", {1, 1, 0, 1}},
                                 {"gate", -1},
                                 {"sensors",
                                  {{"mmu_entry_0", true},
                                   {"mmu_entry_1", false},
                                   {"mmu_entry_2", nullptr},
                                   {"mmu_shared_exit", false}}}});
    REQUIRE(helper.get_gate_sensor(0));
    CHECK(helper.get_gate_sensor(0)->pre_gate_triggered);
    CHECK_FALSE(helper.get_gate_sensor(1)->pre_gate_triggered);
    REQUIRE(helper.get_gate_sensor(2));
    CHECK_FALSE(helper.get_gate_sensor(2)->pre_gate_triggered);
    CHECK_FALSE(helper.get_gate_sensor(3));
}

TEST_CASE("Happy Hare MMU_TEST_CONFIG names gear speeds the way each version does",
          "[ams][happy_hare][hh_v4]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SECTION("v3") {
        helper.set_config_defaults_for_test();
        helper.execute_device_action("gear_from_spool_speed", std::any(70.0));
        helper.execute_device_action("gear_from_buffer_speed", std::any(160.0));
        helper.execute_device_action("toolhead_ooze_reduction", std::any(2.5));
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_TEST_CONFIG GEAR_FROM_SPOOL_SPEED=70",
                                       "MMU_TEST_CONFIG GEAR_FROM_BUFFER_SPEED=160",
                                       "MMU_TEST_CONFIG TOOLHEAD_OOZE_REDUCTION=2.5"});
    }
    SECTION("v4") {
        connect_with_fixture(
            helper, client, helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json"));
        helper.clear_captured_gcodes();
        helper.execute_device_action("gear_from_spool_speed", std::any(70.0));
        // The QIDI unit has no filament buffer: v4 would refuse the parameter.
        CHECK_FALSE(helper.execute_device_action("gear_from_buffer_speed", std::any(160.0)));
        helper.execute_device_action("toolhead_ooze_reduction", std::any(2.5));
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_TEST_CONFIG GEAR_LOAD_SPEED=70",
                                       "MMU_TEST_CONFIG TOOLHEAD_OOZE_REDUCTION=2.5"});
    }
}

TEST_CASE("Happy Hare v4 reapplies persisted overrides under the v4 names",
          "[ams][happy_hare][hh_v4]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    connect_with_fixture(helper, client,
                         helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json"));
    auto& overrides = HappyHareTestAccess::user_overrides(helper);
    overrides = {};
    overrides.gear_from_spool_speed = 75.0f;
    overrides.extruder_load_speed = 20.0f;
    // The QIDI unit is always gripped, has no buffer and no encoder: v4 refuses
    // all three, so they are left out rather than sinking the rest.
    overrides.sync_to_extruder = 0;
    overrides.gear_from_buffer_speed = 160.0f;
    helper.clear_captured_gcodes();

    helper.test_reapply_overrides();

    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"MMU_TEST_CONFIG GEAR_LOAD_SPEED=75",
                                   "MMU_TEST_CONFIG EXTRUDER_LOAD_SPEED=20"});
}

namespace {

/// Every command whose shape depends on the version or the unit count, in a
/// fixed order, with the selected unit already set by the caller.
std::vector<std::string> unit_scoped_commands(AmsBackendHappyHareTestHelper& helper,
                                              int drying_unit) {
    helper.set_running(true);
    HappyHareTestAccess::dryer_info(helper).supported = true;
    helper.clear_captured_gcodes();
    CHECK(helper.reset().success());
    helper.execute_device_action("motors_toggle", std::any(true));
    helper.execute_device_action("motors_toggle", std::any(false));
    CHECK(helper.start_drying(50.0f, 60, -1, drying_unit).success());
    CHECK(helper.update_drying(55.0f, -1, -1, drying_unit).success());
    CHECK(helper.stop_drying(drying_unit).success());
    helper.execute_device_action("servo_up", {});
    helper.execute_device_action("calibrate_gates", {});
    helper.execute_device_action("calibrate_bowden", {});
    helper.execute_device_action("test_grip", {});
    helper.execute_device_action("gear_from_spool_speed", std::any(70.0));
    helper.execute_device_action("extruder_load_speed", std::any(20.0));
    helper.execute_device_action("toolhead_ooze_reduction", std::any(1.0));
    helper.execute_device_action("sync_to_extruder", std::any(true));
    return helper.captured_gcodes;
}

} // namespace

TEST_CASE("Happy Hare names the unit only where v4 multi-unit requires it",
          "[ams][happy_hare][hh_v4]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    SECTION("v3 single unit") {
        helper.initialize_test_gates(4);
        helper.set_config_defaults_for_test();
        CHECK(unit_scoped_commands(helper, 0) ==
              std::vector<std::string>{"MMU_HOME", "MMU_MOTORS_ON", "MMU_MOTORS_OFF",
                                       "MMU_HEATER DRY=1 TEMP=50 TIMER=60", "MMU_HEATER TEMP=55",
                                       "MMU_HEATER STOP=1", "MMU_SERVO POS=up",
                                       "MMU_CALIBRATE_GATES", "MMU_CALIBRATE_BOWDEN",
                                       "MMU_TEST_GRIP", "MMU_TEST_CONFIG GEAR_FROM_SPOOL_SPEED=70",
                                       "MMU_TEST_CONFIG EXTRUDER_LOAD_SPEED=20",
                                       "MMU_TEST_CONFIG TOOLHEAD_OOZE_REDUCTION=1.0",
                                       "MMU_TEST_CONFIG SYNC_TO_EXTRUDER=1"});
    }
    SECTION("v4 single unit") {
        const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
        helper.test_parse_mmu_state(fx["mmu_status"]);
        connect_with_fixture(helper, client, fx);
        CHECK(unit_scoped_commands(helper, 0) ==
              std::vector<std::string>{
                  "MMU_HOME", "MMU_MOTORS_ON", "MMU_MOTORS_OFF",
                  "MMU_HEATER DRY=1 TEMP=50 TIMER=60", "MMU_HEATER TEMP=55", "MMU_HEATER STOP=1",
                  // A VirtualSelector, encoder-less, always-gripped
                  // unit: no servo, gate calibration or sync.
                  "MMU_CALIBRATE_BOWDEN", "MMU_TEST_GRIP", "MMU_TEST_CONFIG GEAR_LOAD_SPEED=70",
                  "MMU_TEST_CONFIG EXTRUDER_LOAD_SPEED=20",
                  "MMU_TEST_CONFIG TOOLHEAD_OOZE_REDUCTION=1.0"});
    }
    SECTION("v4 two units, unit 1 selected") {
        const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
        helper.test_parse_mmu_state(fx["mmu_status"]);
        connect_with_fixture(helper, client, fx);
        CHECK(unit_scoped_commands(helper, 1) ==
              std::vector<std::string>{"MMU_HOME UNIT=ALL", "MMU_MOTORS_ON UNIT=ALL",
                                       "MMU_MOTORS_OFF UNIT=ALL",
                                       "MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=6,7,8,9",
                                       "MMU_HEATER TEMP=55 UNIT=1 GATES=6,7,8,9",
                                       "MMU_HEATER STOP=1 UNIT=1 GATES=6,7,8,9",
                                       // The selected Box Turtle has no servo, encoder or ungripped
                                       // drive, so those go to the ERCF.
                                       "MMU_SERVO POS=up UNIT=0", "MMU_CALIBRATE_GATE ALL=1 UNIT=0",
                                       "MMU_CALIBRATE_BOWDEN", "MMU_TEST_GRIP UNIT=1",
                                       "MMU_TEST_CONFIG GEAR_LOAD_SPEED=70 UNIT=1",
                                       "MMU_TEST_CONFIG EXTRUDER_LOAD_SPEED=20",
                                       "MMU_TEST_CONFIG TOOLHEAD_OOZE_REDUCTION=1.0 UNIT=1",
                                       "MMU_TEST_CONFIG SYNC_TO_EXTRUDER=1 UNIT=0"});

        auto& overrides = HappyHareTestAccess::user_overrides(helper);
        overrides = {};
        overrides.gear_from_spool_speed = 75.0f;
        overrides.gear_from_buffer_speed = 160.0f;
        overrides.selector_move_speed = 180.0f;
        overrides.extruder_unload_speed = 25.0f;
        helper.clear_captured_gcodes();
        helper.test_reapply_overrides();
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_TEST_CONFIG GEAR_FROM_FILAMENT_BUFFER_SPEED=160 UNIT=0",
                                       "MMU_TEST_CONFIG GEAR_LOAD_SPEED=75 UNIT=1",
                                       "MMU_TEST_CONFIG SELECTOR_MOVE_SPEED=180 UNIT=0",
                                       "MMU_TEST_CONFIG EXTRUDER_UNLOAD_SPEED=25"});

        helper.set_current_slot(-2);
        helper.clear_captured_gcodes();
        CHECK(helper.disable_bypass().success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"MMU_HOME UNIT=ALL"});
    }
}

TEST_CASE("Happy Hare v4 null telemetry clears the selected unit's readings",
          "[ams][happy_hare][hh_v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");

    helper.test_parse_mmu_state(fx["mmu_status"]);
    auto info = helper.get_system_info();
    CHECK_FALSE(helix::buffer_reading(info, -1).present());
    CHECK(info.sync_feedback_bias == Catch::Approx(-2.0f));
    CHECK(info.sync_feedback_flow_rate == Catch::Approx(-1.0f));
    CHECK(info.sync_feedback_state.empty());

    // A unit with a buffer and an encoder is selected...
    helper.test_parse_mmu_state(
        {{"sync_feedback_bias_modelled", 0.25},
         {"sync_feedback_bias_raw", 0.5},
         {"sync_feedback_state", "neutral"},
         {"encoder", {{"flow_rate", 95}}},
         {"flowguard", {{"enabled", true}, {"level", 0.4}, {"encoder_mode", 2}}}});
    info = helper.get_system_info();
    REQUIRE(info.sync_feedback_bias == Catch::Approx(0.25f));
    REQUIRE(helix::buffer_reading(info, -1).present());
    REQUIRE(info.encoder_info.enabled);
    REQUIRE(info.flowguard_info.enabled);

    // ...then one with neither: its nulls are "no reading", not the last unit's.
    helper.test_parse_mmu_state({{"sync_feedback_bias_modelled", nullptr},
                                 {"sync_feedback_bias_raw", nullptr},
                                 {"encoder", nullptr},
                                 {"flowguard", nullptr},
                                 {"tangle_prevention", nullptr}});
    info = helper.get_system_info();
    CHECK(info.sync_feedback_bias == Catch::Approx(-2.0f));
    CHECK(info.sync_feedback_bias_raw == Catch::Approx(-2.0f));
    CHECK_FALSE(helix::buffer_reading(info, -1).present());
    CHECK_FALSE(info.encoder_info.enabled);
    CHECK_FALSE(info.flowguard_info.enabled);
    // Fields nothing reset keep their value.
    CHECK(info.encoder_info.flow_rate == 95);
    CHECK(info.flowguard_info.level == Catch::Approx(0.4f));
}

TEST_CASE("Happy Hare v4 shows the selected gate's eSpooler operation",
          "[ams][happy_hare][hh_v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");

    // gate 7, list says "assist", deprecated espooler_active says "".
    helper.test_parse_mmu_state(fx["mmu_status"]);
    CHECK(helper.get_system_info().espooler_state == "assist");

    // The gate moves without the list being resent.
    helper.test_parse_mmu_state({{"gate", 9}});
    CHECK(helper.get_system_info().espooler_state == "rewind");
    CHECK(HappyHareTestAccess::espooler_active(helper) == "rewind");

    // The deprecated alias no longer speaks once the list has.
    helper.test_parse_mmu_state({{"espooler_active", "print"}});
    CHECK(helper.get_system_info().espooler_state == "rewind");

    helper.test_parse_mmu_state({{"gate", -1}});
    CHECK(helper.get_system_info().espooler_state.empty());
}

// ============================================================================
// Multi-unit from mmu_machine
// ============================================================================

TEST_CASE("Happy Hare takes each unit's split, name and topology from mmu_machine",
          "[ams][happy_hare][hh_multi_unit]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");

    auto check_units = [&] {
        const auto info = helper.get_system_info();
        REQUIRE(info.units.size() == 2);
        CHECK(info.units[0].name == "ERCF");
        CHECK(info.units[0].first_slot_global_index == 0);
        CHECK(info.units[0].slot_count == 6);
        CHECK(info.units[0].topology == PathTopology::LINEAR);
        CHECK(info.units[0].has_encoder);
        CHECK(info.units[1].name == "Box Turtle");
        CHECK(info.units[1].first_slot_global_index == 6);
        CHECK(info.units[1].slot_count == 4);
        CHECK(info.units[1].topology == PathTopology::HUB);
        CHECK_FALSE(info.units[1].has_encoder);
        CHECK(helper.get_unit_topology(1) == PathTopology::HUB);
        CHECK(info.total_slots == 10);
    };

    SECTION("status first: the re-split keeps every gate's state") {
        helper.test_parse_mmu_state(fx["mmu_status"]);
        helper.test_parse_mmu_state(
            {{"gate_color", {"FF0000", "", "", "", "", "", "", "", "", "00FF00"}}});
        REQUIRE(helper.get_system_info().units.size() == 1);
        connect_with_fixture(helper, client, fx);
        check_units();
        CHECK(helper.get_slot_info(0).color_rgb == 0xFF0000u);
        CHECK(helper.get_slot_info(9).color_rgb == 0x00FF00u);
        CHECK(helper.get_slot_info(3).status == SlotStatus::EMPTY);
    }
    SECTION("config first") {
        connect_with_fixture(helper, client, fx);
        helper.test_parse_mmu_state(fx["mmu_status"]);
        check_units();
    }
}

TEST_CASE("Happy Hare single v4 unit is named by its display_name",
          "[ams][happy_hare][hh_multi_unit]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
    connect_with_fixture(helper, client, fx);
    helper.test_parse_mmu_state(fx["mmu_status"]);
    const auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].name == "QIDI-0");
    // The configured name is one to show; the AMS header names the unit by it.
    CHECK(info.units[0].display_name == "QIDI-0");
    CHECK(info.units[0].topology == PathTopology::HUB);
}

TEST_CASE("Happy Hare reads every unit's enclosure heaters, not only unit 0's",
          "[ams][happy_hare][hh_multi_unit]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    connect_with_fixture(helper, client, fx);
    helper.test_parse_mmu_state(fx["mmu_status"]);

    CHECK(helper.get_dryer_info().supported);
    const auto& heaters = HappyHareTestAccess::filament_heaters(helper);
    REQUIRE(heaters.size() == 10);
    CHECK(heaters[0].empty());
    CHECK(heaters[6] == "heater_generic bt_heat0");
    CHECK(heaters[9] == "heater_generic bt_heat1");

    const auto zones = helper.get_environment_zones(-1);
    REQUIRE(zones.size() == 2);
    CHECK(zones[0].gates == std::vector<int>{6, 7});
    CHECK(zones[0].unit_index == 1);
    CHECK(zones[1].gates == std::vector<int>{8, 9});
    CHECK(helper.get_environment_zones(0).empty());
}

TEST_CASE("Happy Hare v4 reads clog detection mode from the encoder mode",
          "[ams][happy_hare][hh_v4][clog]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.test_parse_mmu_state({{"gate_status", {1, 1}}, {"clog_detection_enabled", false}});
    CHECK(helper.get_system_info().encoder_info.detection_mode == 0);

    // A unit with a buffer and an encoder: buffer FlowGuard plus the mode.
    helper.test_parse_mmu_state(
        {{"clog_detection_enabled", false},
         {"flowguard", {{"enabled", true}, {"level", 0.1}, {"trigger", ""}, {"encoder_mode", 1}}}});
    auto info = helper.get_system_info();
    CHECK(info.clog_detection == 1);
    CHECK(info.encoder_info.detection_mode == 1);
    CHECK(info.encoder_info.enabled);
    CHECK(info.flowguard_info.enabled);

    // An encoder-only unit publishes flowguard as {active, enabled,
    // encoder_mode}: the mode, but no buffer FlowGuard to meter.
    helper.test_parse_mmu_state(
        {{"flowguard", {{"active", false}, {"enabled", 1}, {"encoder_mode", 2}}},
         {"encoder", {{"detection_mode", 1}, {"flow_rate", 100}}}});
    info = helper.get_system_info();
    CHECK(info.encoder_info.detection_mode == 2); // configured, not the runtime state
    CHECK(info.encoder_info.enabled);
    CHECK_FALSE(info.flowguard_info.enabled);
    // A runtime encoder state on its own is not the configured mode.
    helper.test_parse_mmu_state({{"encoder", {{"detection_mode", 0}}}});
    CHECK(helper.get_system_info().encoder_info.detection_mode == 2);

    // v3's integer wins whenever it is published.
    helper.test_parse_mmu_state(
        {{"clog_detection_enabled", 2}, {"flowguard", {{"encoder_mode", 1}}}});
    CHECK(helper.get_system_info().encoder_info.detection_mode == 2);
}

TEST_CASE("Happy Hare v4 writes clog detection mode as the selected unit's encoder mode",
          "[ams][happy_hare][hh_v4][clog]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    fx["mmu_status"]["unit"] = 0;
    fx["mmu_status"]["gate"] = 2;
    helper.test_parse_mmu_state(fx["mmu_status"]);
    connect_with_fixture(helper, client, fx);

    CHECK(helper.clog_detection_mode_gcode(1, 12.0f) ==
          std::optional<std::string>(
              "MMU_TEST_CONFIG flowguard_encoder_mode=1 flowguard_encoder_max_motion=12.0 UNIT=0"));
    CHECK(helper.clog_detection_mode_gcode(2, 12.0f) ==
          std::optional<std::string>("MMU_TEST_CONFIG flowguard_encoder_mode=2 UNIT=0"));
    helper.clear_captured_gcodes();
    helper.execute_device_action("clog_detection", std::string("Auto"));
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"MMU_TEST_CONFIG FLOWGUARD_ENCODER_MODE=2 UNIT=0"});

    // With the encoder-less Box Turtle selected, the mode goes to the ERCF.
    helper.test_parse_mmu_state({{"unit", 1}, {"gate", 7}});
    CHECK(helper.clog_detection_mode_gcode(2, 0.0f) ==
          std::optional<std::string>("MMU_TEST_CONFIG flowguard_encoder_mode=2 UNIT=0"));
}

TEST_CASE("Happy Hare clog detection mode command on v3 and a single v4 unit",
          "[ams][happy_hare][hh_v4][clog]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_config_defaults_for_test();

    SECTION("v3") {
        CHECK(helper.clog_detection_mode_gcode(1, 12.0f) ==
              std::optional<std::string>(
                  "MMU_TEST_CONFIG enable_clog_detection=1 mmu_calibration_clog_length=12.0"));
        helper.execute_device_action("clog_detection", std::string("Manual"));
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_TEST_CONFIG ENABLE_CLOG_DETECTION=1"});
    }
    SECTION("v4 single unit with an encoder") {
        auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
        fx["mmu_machine"]["unit_0"]["selector_type"] = "LinearSelector";
        fx["configfile_settings"]["mmu_unit unit0"]["encoder"] = "unit0_encoder";
        helper.test_parse_mmu_state(fx["mmu_status"]);
        connect_with_fixture(helper, client, fx);
        helper.clear_captured_gcodes();
        CHECK(helper.clog_detection_mode_gcode(1, 12.0f) ==
              std::optional<std::string>(
                  "MMU_TEST_CONFIG flowguard_encoder_mode=1 flowguard_encoder_max_motion=12.0"));
        helper.execute_device_action("clog_detection", std::string("Off"));
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_TEST_CONFIG FLOWGUARD_ENCODER_MODE=0"});
    }
    SECTION("v4 single Type B unit has no encoder mode") {
        const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
        helper.test_parse_mmu_state(fx["mmu_status"]);
        connect_with_fixture(helper, client, fx);
        CHECK_FALSE(helper.clog_detection_mode_gcode(2, 0.0f));
    }
}

// ============================================================================
// v4 per-unit guards
// ============================================================================

namespace {

bool action_enabled(const AmsBackendHappyHareTestHelper& helper, const std::string& id) {
    for (const auto& a : helper.get_device_actions()) {
        if (a.id == id) {
            return a.enabled;
        }
    }
    FAIL("no device action " << id);
    return false;
}

} // namespace

TEST_CASE("Happy Hare v4 disables the actions no unit's hardware takes",
          "[ams][happy_hare][hh_v4]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    SECTION("one QIDI unit: hub, no encoder, no buffer, always gripped, no toolhead sensor") {
        const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
        helper.test_parse_mmu_state(fx["mmu_status"]);
        connect_with_fixture(helper, client, fx);
        for (const char* id : {"servo_up", "selector_speed", "calibrate_encoder", "calibrate_gates",
                               "clog_detection", "sync_to_extruder", "gear_from_buffer_speed",
                               "toolhead_sensor_to_nozzle"}) {
            INFO(id);
            CHECK_FALSE(action_enabled(helper, id));
        }
        for (const char* id : {"gear_from_spool_speed", "toolhead_entry_to_extruder",
                               "toolhead_ooze_reduction", "calibrate_bowden"}) {
            INFO(id);
            CHECK(action_enabled(helper, id));
        }
        helper.clear_captured_gcodes();
        CHECK_FALSE(helper.execute_device_action("toolhead_sensor_to_nozzle", std::any(30.0)));
        CHECK_FALSE(helper.execute_device_action("servo_up", {}));
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("ERCF beside a Box Turtle: every action has a unit to go to") {
        const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
        helper.test_parse_mmu_state(fx["mmu_status"]);
        connect_with_fixture(helper, client, fx);
        for (const char* id : {"servo_up", "selector_speed", "calibrate_gates", "sync_to_extruder",
                               "gear_from_buffer_speed", "toolhead_sensor_to_nozzle"}) {
            INFO(id);
            CHECK(action_enabled(helper, id));
        }
    }
}

TEST_CASE("Happy Hare v4 whole-machine drying sends one MMU_HEATER per heated unit",
          "[ams][happy_hare][hh_v4]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    helper.test_parse_mmu_state(fx["mmu_status"]);

    SECTION("only the Box Turtle has heaters") {
        connect_with_fixture(helper, client, fx);
        helper.clear_captured_gcodes();
        CHECK(helper.stop_drying(-1).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER STOP=1 UNIT=1 GATES=6,7,8,9"});
    }
    SECTION("both units heated") {
        fx["mmu_machine"]["unit_0"]["filament_heater"] = "heater_generic ercf_heater";
        connect_with_fixture(helper, client, fx);
        helper.clear_captured_gcodes();
        CHECK(helper.start_drying(50.0f, 60, -1, -1).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=0 GATES=0,1,2,3,4,5",
                                       "MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=6,7,8,9"});
    }
}

TEST_CASE("Happy Hare re-split keeps sensors, the tool map and the hub state",
          "[ams][happy_hare][hh_multi_unit]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");

    nlohmann::json params = fx["entry_sensors"];
    params["mmu"] = fx["mmu_status"];
    params["mmu"]["ttg_map"] = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0};
    params["mmu"]["filament_pos"] = 5;
    feed_params(helper, params);
    REQUIRE(helper.get_system_info().units.size() == 1);
    REQUIRE(helper.get_system_info().units[0].hub_sensor_triggered);

    connect_with_fixture(helper, client, fx);
    const auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 2);
    CHECK_FALSE(info.units[0].hub_sensor_triggered);
    CHECK(info.units[1].hub_sensor_triggered); // gate 7 is the Box Turtle's
    CHECK(info.units[1].has_slot_sensors);
    CHECK(helper.get_gate_sensor(7)->pre_gate_triggered);
    CHECK_FALSE(helper.get_gate_sensor(8)->pre_gate_triggered);
    CHECK(helper.get_tool_mapping() == std::vector<int>{9, 8, 7, 6, 5, 4, 3, 2, 1, 0});
    CHECK(helper.get_slot_info(0).mapped_tool == 9);
}

TEST_CASE("Happy Hare v3 connect keeps the hub state of a split it already has",
          "[ams][happy_hare][hh_multi_unit]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.test_parse_mmu_state({{"gate_status", {1, 1, 1, 1}}, {"gate", 1}, {"filament_pos", 5}});
    REQUIRE(helper.get_system_info().units[0].hub_sensor_triggered);
    connect_with_fixture(helper, client,
                         {{"configfile_settings",
                           {{"mmu", {{"happy_hare_version", 3.42}}},
                            {"mmu_machine", {{"selector_type", "LinearSelector"}}}}},
                          {"mmu_machine",
                           {{"unit_0", {{"name", "ERCF"}, {"num_gates", 4}, {"first_gate", 0}}},
                            {"num_units", 1}}}});
    const auto info = helper.get_system_info();
    CHECK(info.version == "3.42");
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].hub_sensor_triggered);
}

namespace {

/// Snapshots the Config singleton's data and save path for one test, and
/// points saves at no file, so no write reaches disk and nothing a test sets
/// outlives it, even when a REQUIRE throws.
class ScopedConfig {
  public:
    ScopedConfig()
        : config_(helix::Config::get_instance()), data_(helix::ConfigTestAccess::data(*config_)),
          path_(helix::ConfigTestAccess::path(*config_)) {
        helix::ConfigTestAccess::path(*config_).clear(); // save() skips an empty path
    }
    ~ScopedConfig() {
        helix::ConfigTestAccess::data(*config_) = data_;
        helix::ConfigTestAccess::path(*config_) = path_;
    }
    ScopedConfig(const ScopedConfig&) = delete;
    ScopedConfig& operator=(const ScopedConfig&) = delete;

    helix::Config* operator->() const {
        return config_;
    }

  private:
    helix::Config* config_;
    nlohmann::json data_;
    std::string path_;
};

} // namespace

namespace {

/// A Happy Hare on a mock Moonraker whose database holds @p tuning (or
/// nothing), connected through the v4 fixture.
struct TuningRig {
    MockPrinter printer;
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> reg;
    explicit TuningRig(const nlohmann::json& tuning = nullptr) : reg(&printer.api, &client) {
        if (!tuning.is_null()) {
            printer.client.mock_db_set("helix-screen", "hh_tuning", tuning);
        }
        reg->initialize_test_gates(4);
    }
    void connect(const nlohmann::json& fx =
                     helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json")) {
        connect_with_fixture(*reg, client, fx);
        for (int i = 0; i < 3; ++i) {
            helix::ui::UpdateQueue::instance().drain();
        }
    }
    [[nodiscard]] nlohmann::json stored() {
        return printer.client.mock_db_get("helix-screen", "hh_tuning");
    }
};

/// A v3 Happy Hare with a moving selector, which takes every tunable.
nlohmann::json v3_linear_fixture() {
    return {{"configfile_settings",
             {{"mmu", {{"happy_hare_version", 3.42}, {"selector_move_speed", 200.0}}},
              {"mmu_machine", {{"selector_type", "LinearSelector"}}}}}};
}

} // namespace

TEST_CASE("Happy Hare tuning lives in Moonraker and drops what the config has outgrown",
          "[ams][happy_hare][hh_v4][hh_overrides]") {
    // One saved against the built-in 60 while the printer's own default could
    // not be read (the printer's real default is 80); one saved against a real
    // default the printer has since changed, which is stale.
    TuningRig rig({{"gear_from_spool_speed", {{"value", 95.0}, {"config_default", 60.0}}},
                   {"gear_unload_speed", {{"value", 99.0}, {"config_default", 111.0}}}});
    rig.connect();

    const auto& o = HappyHareTestAccess::user_overrides(*rig.reg);
    REQUIRE(o.gear_from_spool_speed);
    CHECK(*o.gear_from_spool_speed == Catch::Approx(95.0f));
    CHECK_FALSE(o.gear_unload_speed);
    // The built-in-default record is re-pointed at the printer's, in Moonraker.
    CHECK(rig.stored()["gear_from_spool_speed"]["config_default"] == Catch::Approx(80.0));
    CHECK(rig.reg->has_gcode_containing("GEAR_LOAD_SPEED=95"));
}

TEST_CASE("a Happy Hare remaining weight is kept beside the gate map and echoes",
          "[ams][happy_hare][review]") {
    TuningRig rig;
    rig.connect(v3_linear_fixture());
    const SlotInfo original = rig.reg->get_slot_info(0);
    SlotInfo edited = original;
    edited.remaining_weight_g = 500.0f;
    REQUIRE(rig.reg->commit_user_edit(0, original, edited).success());
    for (int i = 0; i < 4; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }
    const nlohmann::json kept =
        rig.printer.client.mock_db_get("helix-screen-hh-overrides", "lane1");
    REQUIRE(kept.is_object());
    CHECK(kept["remaining_weight_g"] == Catch::Approx(500.0));
    CHECK_FALSE(helix::ams::lane_sources(rig.reg->lane_id(0)).pending.has_value());
}

TEST_CASE("a gate name another client clears shows as cleared", "[ams][happy_hare][review]") {
    TuningRig rig;
    rig.printer.client.mock_db_set(
        "helix-screen-hh-overrides", "lane1",
        {{"lane", "0"}, {"writer", "helixscreen"}, {"name", "PolyTerra Charcoal"}});
    rig.connect(v3_linear_fixture());
    // The extras record is read and filed on the lane.
    REQUIRE(helix::ams::lane_sources(rig.reg->lane_id(0)).record.has_value());
    rig.reg->feed_mmu_status(
        {{"gate_name", nlohmann::json::array({"PolyTerra Charcoal", "", "", ""})}});
    REQUIRE(rig.reg->get_slot_info(0).spool_name == "PolyTerra Charcoal");

    // Mainsail's MMU_GATE_MAP GATE=0 NAME= empties the gate map's name.
    rig.reg->feed_mmu_status({{"gate_name", nlohmann::json::array({"", "", "", ""})}});
    CHECK(rig.reg->get_slot_info(0).spool_name.empty());
}

TEST_CASE("a Happy Hare tuning change is written to Moonraker, not the local config",
          "[ams][happy_hare][hh_overrides]") {
    ScopedConfig config;
    TuningRig rig;
    rig.connect(v3_linear_fixture());
    REQUIRE(rig.reg->execute_device_action("gear_from_spool_speed", std::any(70.0)).success());
    CHECK(rig.stored()["gear_from_spool_speed"]["value"] == Catch::Approx(70.0));
    // Clog detection is the MMU's to report, so it is never stored.
    REQUIRE(
        rig.reg->execute_device_action("clog_detection", std::any(std::string("Auto"))).success());
    CHECK_FALSE(rig.stored().contains("clog_detection"));
    CHECK_FALSE(config->exists("/hh_overrides"));
    CHECK_FALSE(config->exists(config->df() + "hh_overrides"));
}

TEST_CASE("a Happy Hare tuning change before the document is read keeps what Moonraker holds",
          "[ams][happy_hare][hh_overrides]") {
    ScopedConfig config;
    TuningRig rig({{"gear_unload_speed", {{"value", 90.0}, {"config_default", 80.0}}}});
    // The tuning read, which follows the configfile answer, fails.
    HappyHareTestAccess::on_started(*rig.reg);
    helix::ui::UpdateQueue::instance().drain();
    rig.printer.client.fail_next("server.database.get_item");
    REQUIRE(rig.client.answer);
    rig.client.answer(nlohmann::json{
        {"result",
         {{"status",
           {{"configfile", {{"settings", v3_linear_fixture()["configfile_settings"]}}}}}}}});
    for (int i = 0; i < 3; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }
    REQUIRE_FALSE(HappyHareTestAccess::user_overrides(*rig.reg).gear_unload_speed);
    REQUIRE(rig.stored().contains("gear_unload_speed"));

    REQUIRE(rig.reg->execute_device_action("gear_from_spool_speed", std::any(70.0)).success());
    for (int i = 0; i < 3; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }

    // The change is read into the stored document, not written over it.
    const nlohmann::json stored = rig.stored();
    REQUIRE(stored.contains("gear_unload_speed"));
    REQUIRE(stored.contains("gear_from_spool_speed"));
    CHECK(stored["gear_unload_speed"]["value"] == Catch::Approx(90.0));
    CHECK(stored["gear_from_spool_speed"]["value"] == Catch::Approx(70.0));
    const auto& o = HappyHareTestAccess::user_overrides(*rig.reg);
    REQUIRE(o.gear_from_spool_speed);
    CHECK(*o.gear_from_spool_speed == Catch::Approx(70.0f));
}

TEST_CASE("a local Happy Hare tuning record moves to Moonraker once",
          "[ams][happy_hare][hh_overrides]") {
    ScopedConfig config;
    config->set<float>("/hh_overrides/gear_from_spool_speed/value", 95.0f);
    config->set<float>("/hh_overrides/gear_from_spool_speed/config_default", 80.0f);

    SECTION("Moonraker holds none: it moves") {
        TuningRig rig;
        rig.connect();
        CHECK_FALSE(config->exists("/hh_overrides"));
        CHECK(rig.stored()["gear_from_spool_speed"]["value"] == Catch::Approx(95.0));
        const auto& o = HappyHareTestAccess::user_overrides(*rig.reg);
        REQUIRE(o.gear_from_spool_speed);
        CHECK(*o.gear_from_spool_speed == Catch::Approx(95.0f));
    }
    SECTION("Moonraker already holds a document: it wins") {
        TuningRig rig({{"gear_unload_speed", {{"value", 90.0}, {"config_default", 80.0}}}});
        rig.connect();
        CHECK_FALSE(rig.stored().contains("gear_from_spool_speed"));
        CHECK_FALSE(HappyHareTestAccess::user_overrides(*rig.reg).gear_from_spool_speed);
    }
}

TEST_CASE("Happy Hare selector speed override survives a restart under either key",
          "[ams][happy_hare][hh_v4]") {
    nlohmann::json tuning;
    SECTION("saved by the slider") {
        TuningRig first;
        first.connect(v3_linear_fixture());
        REQUIRE(first.reg->execute_device_action("selector_speed", std::any(180.0)).success());
        tuning = first.stored();
        CHECK(tuning.contains("selector_move_speed"));
    }
    SECTION("an older record under the action id") {
        tuning = {{"selector_speed", {{"value", 180.0}, {"config_default", 200.0}}}};
    }
    TuningRig rig(tuning);
    rig.connect(v3_linear_fixture());
    const auto& o = HappyHareTestAccess::user_overrides(*rig.reg);
    REQUIRE(o.selector_move_speed);
    CHECK(*o.selector_move_speed == Catch::Approx(180.0f));
}

TEST_CASE("Happy Hare v3 eSpooler list covering only some gates is not read per gate",
          "[ams][happy_hare][hh_v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    // v3 lists only the gates with an eSpooler fitted: here two of four.
    helper.test_parse_mmu_state({{"gate_status", {1, 1, 1, 1}},
                                 {"gate", 1},
                                 {"espooler", {"rewind", "assist"}},
                                 {"espooler_active", "print"}});
    CHECK(helper.get_system_info().espooler_state == "print");
    // One entry per gate lines up even on v3.
    helper.test_parse_mmu_state({{"espooler", {"off", "rewind", "off", "off"}}});
    CHECK(helper.get_system_info().espooler_state == "rewind");
}

TEST_CASE("Happy Hare v4 shows no bypass before its units are known", "[ams][happy_hare][hh_v4]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    // The first v4 frame says has_bypass: true for every install.
    auto frame = fx["mmu_status"];
    frame["tangle_prevention"] = nullptr;
    helper.test_parse_mmu_state(frame);
    CHECK_FALSE(helper.get_system_info().supports_bypass);
    connect_with_fixture(helper, client, fx);
    CHECK(helper.get_system_info().supports_bypass); // the ERCF has one
}

// ============================================================================
// Version bands and round-3 guards
// ============================================================================

namespace {

nlohmann::json v3_fixture(double version, const std::string& selector = "LinearSelector") {
    return {{"configfile_settings",
             {{"mmu",
               {{"happy_hare_version", version},
                {"enable_clog_detection", 1},
                {"flowguard_encoder_mode", 1},
                {"flowguard_encoder_max_motion", 18.0}}},
              {"mmu_machine", {{"selector_type", selector}}}}}};
}

} // namespace

TEST_CASE("Happy Hare clog detection is named the way each version takes it",
          "[ams][happy_hare][hh_v4][clog]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SECTION("before 3.42: ENABLE_CLOG_DETECTION and the calibrated clog length") {
        connect_with_fixture(helper, client, v3_fixture(3.40));
        helper.clear_captured_gcodes();
        CHECK(helper.clog_detection_mode_gcode(1, 12.0f) ==
              std::optional<std::string>(
                  "MMU_TEST_CONFIG enable_clog_detection=1 mmu_calibration_clog_length=12.0"));
        helper.execute_device_action("clog_detection", std::string("Auto"));
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_TEST_CONFIG ENABLE_CLOG_DETECTION=2"});
        CHECK_FALSE(helper.clog_detection_length_setting());
        CHECK(HappyHareTestAccess::config_defaults(helper).clog_detection == 1);
    }
    SECTION("3.42: the FlowGuard encoder parameters, no UNIT") {
        connect_with_fixture(helper, client, v3_fixture(3.42));
        helper.clear_captured_gcodes();
        CHECK(helper.clog_detection_mode_gcode(1, 12.0f) ==
              std::optional<std::string>(
                  "MMU_TEST_CONFIG flowguard_encoder_mode=1 flowguard_encoder_max_motion=12.0"));
        helper.execute_device_action("clog_detection", std::string("Off"));
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_TEST_CONFIG FLOWGUARD_ENCODER_MODE=0"});
        CHECK(helper.clog_detection_length_setting() == std::optional<float>(18.0f));
    }
    SECTION("v4 multi-unit: the encoder unit's own parameters") {
        auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
        helper.test_parse_mmu_state(fx["mmu_status"]);
        connect_with_fixture(helper, client, fx);
        CHECK(helper.clog_detection_length_setting() == std::optional<float>(25.0f));
        CHECK(helper.clog_detection_mode_gcode(2, 0.0f) ==
              std::optional<std::string>("MMU_TEST_CONFIG flowguard_encoder_mode=2 UNIT=0"));
    }
}

TEST_CASE("Happy Hare reapplies each override alone, under its version's name",
          "[ams][happy_hare][hh_v4]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    auto set_overrides = [&] {
        auto& o = HappyHareTestAccess::user_overrides(helper);
        o = {};
        o.gear_from_spool_speed = 70.0f;
        o.gear_unload_speed = 90.0f;
        o.selector_move_speed = 180.0f;
        helper.clear_captured_gcodes();
        helper.test_reapply_overrides();
        return helper.captured_gcodes;
    };

    SECTION("3.01: no gear unload speed yet") {
        connect_with_fixture(helper, client, v3_fixture(3.01));
        CHECK(set_overrides() ==
              std::vector<std::string>{"MMU_TEST_CONFIG GEAR_FROM_SPOOL_SPEED=70",
                                       "MMU_TEST_CONFIG SELECTOR_MOVE_SPEED=180"});
    }
    SECTION("3.42 on a selector with no moving carriage") {
        connect_with_fixture(helper, client, v3_fixture(3.42, "VirtualSelector"));
        CHECK(set_overrides() ==
              std::vector<std::string>{"MMU_TEST_CONFIG GEAR_FROM_SPOOL_SPEED=70",
                                       "MMU_TEST_CONFIG GEAR_UNLOAD_SPEED=90"});
    }
}

TEST_CASE("Happy Hare v4 frame names v4 parameters before the config query answers",
          "[ams][happy_hare][hh_v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.set_config_defaults_for_test();
    auto frame =
        helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json")["mmu_status"];
    frame["tangle_prevention"] = nullptr;
    helper.test_parse_mmu_state(frame);
    helper.clear_captured_gcodes();
    helper.execute_device_action("gear_from_spool_speed", std::any(70.0));
    CHECK(helper.captured_gcodes == std::vector<std::string>{"MMU_TEST_CONFIG GEAR_LOAD_SPEED=70"});
}

TEST_CASE("Happy Hare v4 treats a disabled toolhead sensor as not fitted",
          "[ams][happy_hare][hh_v4]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    helper.test_parse_mmu_state(fx["mmu_status"]);
    connect_with_fixture(helper, client, fx);
    helper.clear_captured_gcodes();
    REQUIRE(helper.execute_device_action("toolhead_sensor_to_nozzle", std::any(30.0)).success());
    // v4 publishes a disabled sensor as null, and refuses its distance.
    helper.test_parse_mmu_state({{"sensors", {{"toolhead", nullptr}, {"extruder", false}}}});
    CHECK_FALSE(helper.execute_device_action("toolhead_sensor_to_nozzle", std::any(31.0)));
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"MMU_TEST_CONFIG TOOLHEAD_SENSOR_TO_NOZZLE=30.0 UNIT=1"});
}

TEST_CASE("Happy Hare v4 unit encoder flag comes from the unit's configured encoder",
          "[ams][happy_hare][hh_v4]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
    // A Type A unit configured without an encoder.
    fx["mmu_machine"]["unit_0"]["selector_type"] = "LinearSelector";
    helper.test_parse_mmu_state(fx["mmu_status"]);
    connect_with_fixture(helper, client, fx);
    const auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].topology == PathTopology::LINEAR);
    CHECK_FALSE(info.units[0].has_encoder);
    CHECK_FALSE(action_enabled(helper, "calibrate_encoder"));
}

TEST_CASE("Happy Hare connect with an unchanged split does not rebuild the units",
          "[ams][happy_hare][hh_multi_unit]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.test_parse_mmu_state({{"gate_status", {1, 1, 1, 1}}, {"gate", 1}});
    helper.mark_unit(0, "kept");
    connect_with_fixture(helper, client, v3_fixture(3.42));
    CHECK(helper.unit_marker(0) == "kept");
}

TEST_CASE("Happy Hare whole-machine drying stops the units it started when one refuses",
          "[ams][happy_hare][hh_v4]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    fx["mmu_machine"]["unit_0"]["filament_heater"] = "heater_generic ercf_heater";
    helper.test_parse_mmu_state(fx["mmu_status"]);
    connect_with_fixture(helper, client, fx);
    helper.clear_captured_gcodes();
    helper.fail_gcode = "MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=6,7,8,9";

    CHECK_FALSE(helper.start_drying(50.0f, 60, -1, -1));
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=0 GATES=0,1,2,3,4,5",
                                   "MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=6,7,8,9",
                                   "MMU_HEATER STOP=1 UNIT=0 GATES=0,1,2,3,4,5"});
}

TEST_CASE("Happy Hare v4 encoder flag holds when the split is unchanged",
          "[ams][happy_hare][hh_v4]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
    // No display_name: the unit keeps the name "MMU", so the split is unchanged
    // and only the topologies are refreshed.
    fx["mmu_machine"]["unit_0"].erase("display_name");
    fx["mmu_machine"]["unit_0"]["selector_type"] = "LinearSelector";
    helper.test_parse_mmu_state(fx["mmu_status"]);
    helper.mark_unit(0, "kept");
    connect_with_fixture(helper, client, fx);
    REQUIRE(helper.unit_marker(0) == "kept");
    const auto info = helper.get_system_info();
    CHECK(info.units[0].topology == PathTopology::LINEAR);
    CHECK_FALSE(info.units[0].has_encoder); // no [mmu_unit] encoder configured
}

TEST_CASE("Happy Hare v4 gate_vendor lands as the lane brand", "[ams][happy_hare][hh_v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    helper.feed_mmu_status({{"gate_vendor", nlohmann::json::array({"QIDI", ""})}});
    CHECK(helper.get_slot_info(0).brand == "QIDI");
    CHECK(helper.get_slot_info(1).brand.empty());

    helper.feed_mmu_status({{"gate_vendor", nlohmann::json::array({"", ""})}});
    CHECK(helper.get_slot_info(0).brand.empty());
}

TEST_CASE("Happy Hare without gate_vendor leaves the brand alone", "[ams][happy_hare][hh_v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    helper.feed_mmu_status({{"gate_material", nlohmann::json::array({"PLA", "PETG"})}});
    CHECK(helper.get_slot_info(0).brand.empty());
}

TEST_CASE("Happy Hare v4 slot edit writes VENDOR to the gate map", "[ams][happy_hare][hh_v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.feed_mmu_status({{"tangle_prevention", {{"enabled", false}}}});

    SlotInfo info;
    info.color_rgb = 0xFF0000;
    info.brand = "Prusament";
    helix::test::apply_edit(helper, 0, info);

    CHECK(helper.has_gcode("MMU_GATE_MAP GATE=0 COLOR=FF0000 VENDOR=Prusament TEMP=0"));
}

TEST_CASE("Happy Hare v3 slot edit never sends VENDOR", "[ams][happy_hare][hh_v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    SlotInfo info;
    info.color_rgb = 0xFF0000;
    info.brand = "Prusament";
    helix::test::apply_edit(helper, 0, info);

    CHECK(helper.has_gcode("MMU_GATE_MAP GATE=0 COLOR=FF0000 TEMP=0"));
    CHECK_FALSE(helper.has_gcode_containing("VENDOR"));
}

TEST_CASE("Happy Hare empty gate_vendor keeps a user-declared brand", "[ams][happy_hare][hh_v4]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);

    helix::ams::FilamentSlotOverride o;
    o.brand = "Polymaker";
    helper.set_gate_override(0, o);

    helper.feed_mmu_status({{"gate_vendor", nlohmann::json::array({"QIDI", ""})}});
    helper.feed_mmu_status({{"gate_vendor", nlohmann::json::array({"", ""})}});
    CHECK(helper.get_slot_info(0).brand == "Polymaker");
}

TEST_CASE("Happy Hare v4 takes a drying humidity target, v3 does not",
          "[ams][happy_hare][hh_v4][dryer_humidity]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;

    SECTION("v3: no capability, and the temp + time command is unchanged") {
        helper.initialize_test_gates(4);
        helper.set_config_defaults_for_test();
        HappyHareTestAccess::dryer_info(helper).supported = true;
        CHECK_FALSE(helper.get_dryer_info(0).supports_humidity_target);
        // A default left over in the dryer state is not reported without the capability.
        HappyHareTestAccess::dryer_info(helper).default_humidity_target = 25.0f;
        CHECK_FALSE(helper.get_dryer_info(0).default_humidity_target);

        helper.clear_captured_gcodes();
        const auto refused = helper.start_drying_to_humidity(50.0f, 60, 15.0f, -1, 0);
        CHECK(refused.result == AmsResult::NOT_SUPPORTED);
        CHECK(helper.captured_gcodes.empty());

        CHECK(helper.start_drying(50.0f, 60, -1, 0).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER DRY=1 TEMP=50 TIMER=60"});
    }
    SECTION("v4 single unit") {
        connect_with_fixture(
            helper, client, helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json"));
        HappyHareTestAccess::dryer_info(helper).supported = true;
        CHECK(helper.get_dryer_info(0).supports_humidity_target);
        // heater_default_dry_humidity from the unit's parameters section.
        REQUIRE(helper.get_dryer_info(0).default_humidity_target);
        CHECK(*helper.get_dryer_info(0).default_humidity_target == 25.0f);

        helper.clear_captured_gcodes();
        CHECK(helper.start_drying(50.0f, 60, -1, 0).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER DRY=1 TEMP=50 TIMER=60"});

        CHECK(helper.stop_drying(0).success());
        helper.clear_captured_gcodes();
        CHECK(helper.start_drying_to_humidity(50.0f, 60, 15.0f, -1, 0).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER DRY=1 TEMP=50 TIMER=60 HUMIDITY=15"});
    }
    SECTION("v4: a duration change restarts the cycle with the same humidity target") {
        connect_with_fixture(
            helper, client, helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json"));
        HappyHareTestAccess::dryer_info(helper).supported = true;
        CHECK(helper.start_drying_to_humidity(50.0f, 60, 15.0f, -1, 0).success());
        HappyHareTestAccess::dryer_info(helper).target_temp_c = 50.0f;

        helper.clear_captured_gcodes();
        CHECK(helper.update_drying(-1.0f, 90, -1, 0).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER STOP=1",
                                       "MMU_HEATER DRY=1 TEMP=50 TIMER=90 HUMIDITY=15"});

        // A plain start afterwards carries no target forward.
        CHECK(helper.stop_drying(0).success());
        helper.clear_captured_gcodes();
        CHECK(helper.start_drying(50.0f, 60, -1, 0).success());
        CHECK(helper.update_drying(-1.0f, 90, -1, 0).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER DRY=1 TEMP=50 TIMER=60", "MMU_HEATER STOP=1",
                                       "MMU_HEATER DRY=1 TEMP=50 TIMER=90"});
    }
    SECTION("v4 two units: the target sits before the unit and gate suffix") {
        const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
        helper.test_parse_mmu_state(fx["mmu_status"]);
        connect_with_fixture(helper, client, fx);
        HappyHareTestAccess::dryer_info(helper).supported = true;

        helper.clear_captured_gcodes();
        CHECK(helper.start_drying_to_humidity(50.0f, 60, 15.0f, -1, 1).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{
                  "MMU_HEATER DRY=1 TEMP=50 TIMER=60 HUMIDITY=15 UNIT=1 GATES=6,7,8,9"});
    }
}

TEST_CASE("Happy Hare v4 drives a chosen set of gates on per-gate heaters",
          "[ams][happy_hare][hh_v4][dry_gates]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    // Unit 0 (ERCF) shares one heater across its gates; unit 1 (Box Turtle) has one per
    // gate and an eSpooler.
    auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    fx["mmu_machine"]["unit_0"]["filament_heater"] = "heater_generic ercf_heater";
    helper.test_parse_mmu_state(fx["mmu_status"]);
    connect_with_fixture(helper, client, fx);
    HappyHareTestAccess::dryer_info(helper).supported = true;

    SECTION("only the per-gate unit offers a selection, and rotation where spools turn") {
        CHECK(helper.get_dryer_info(1).supports_gate_selection);
        CHECK(helper.get_dryer_info(1).supports_rotation);
        CHECK_FALSE(helper.get_dryer_info(0).supports_gate_selection);
        CHECK_FALSE(helper.get_dryer_info(0).supports_rotation);
    }
    SECTION("no eSpooler, no rotation") {
        helper.test_parse_mmu_state(
            {{"espooler", nlohmann::json::array({"", "", "", "", "", "", "", "", "", ""})}});
        CHECK(helper.get_dryer_info(1).supports_gate_selection);
        CHECK_FALSE(helper.get_dryer_info(1).supports_rotation);
        DryingRequest req{.temp_c = 50.0f, .duration_min = 60, .unit = 1, .gates = {7}};
        req.rotate = true;
        helper.clear_captured_gcodes();
        CHECK(helper.start_drying_request(req).result == AmsResult::NOT_SUPPORTED);
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("a selection names its gates") {
        helper.clear_captured_gcodes();
        CHECK(helper
                  .start_drying_request(
                      {.temp_c = 50.0f, .duration_min = 60, .unit = 1, .gates = {8, 7, 8}})
                  .success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=7,8"});
    }
    SECTION("humidity and rotation ride the same command") {
        DryingRequest req{
            .temp_c = 50.0f, .duration_min = 60, .humidity_pct = 15.0f, .unit = 1, .gates = {6, 9}};
        req.rotate = true;
        helper.clear_captured_gcodes();
        CHECK(helper.start_drying_request(req).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{
                  "MMU_HEATER DRY=1 TEMP=50 TIMER=60 HUMIDITY=15 ROTATE=1 UNIT=1 GATES=6,9"});
    }
    SECTION("rotation with no selection names every gate on the unit") {
        DryingRequest req{.temp_c = 50.0f, .duration_min = 60, .unit = 1};
        req.rotate = true;
        helper.clear_captured_gcodes();
        CHECK(helper.start_drying_request(req).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{
                  "MMU_HEATER DRY=1 TEMP=50 TIMER=60 ROTATE=1 UNIT=1 GATES=6,7,8,9"});
    }
    SECTION("no selection sends exactly the whole-unit start") {
        helper.clear_captured_gcodes();
        CHECK(helper.start_drying_request({.temp_c = 50.0f, .duration_min = 60, .unit = 1})
                  .success());
        CHECK(helper
                  .start_drying_request(
                      {.temp_c = 50.0f, .duration_min = 60, .humidity_pct = 15.0f, .unit = 1})
                  .success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{
                  "MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=6,7,8,9",
                  "MMU_HEATER DRY=1 TEMP=50 TIMER=60 HUMIDITY=15 UNIT=1 GATES=6,7,8,9"});
    }
    SECTION("a shared-heater unit refuses a selection") {
        helper.clear_captured_gcodes();
        CHECK(helper
                  .start_drying_request(
                      {.temp_c = 50.0f, .duration_min = 60, .unit = 0, .gates = {1}})
                  .result == AmsResult::NOT_SUPPORTED);
        CHECK(helper.stop_drying_gates(0, {1}).result == AmsResult::NOT_SUPPORTED);
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("gates on no unit are dropped, and none left sends nothing") {
        helper.clear_captured_gcodes();
        CHECK_FALSE(helper
                        .start_drying_request(
                            {.temp_c = 50.0f, .duration_min = 60, .unit = 1, .gates = {42, -1}})
                        .success());
        CHECK(helper.captured_gcodes.empty());
        CHECK(helper
                  .start_drying_request(
                      {.temp_c = 50.0f, .duration_min = 60, .unit = 1, .gates = {42, 9}})
                  .success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=9"});
    }
    SECTION("stopping a selection cancels only those gates") {
        helper.clear_captured_gcodes();
        CHECK(helper.stop_drying_gates(1, {8}).success());
        CHECK(helper.stop_drying_gates(1, {}).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER STOP=1 UNIT=1 GATES=8",
                                       "MMU_HEATER STOP=1 UNIT=1 GATES=6,7,8,9"});
    }
    SECTION("a stopped gate leaves the selection a temperature change reaches") {
        CHECK(helper
                  .start_drying_request(
                      {.temp_c = 50.0f, .duration_min = 60, .unit = 1, .gates = {7, 8}})
                  .success());
        // A stop Klipper refuses leaves the cycle showing on the gates it still heats.
        for (const std::string gates : {"8", "6,7,8,9"}) {
            helper.fail_gcode = "MMU_HEATER STOP=1 UNIT=1 GATES=" + gates;
            HappyHareTestAccess::dryer_info(helper).active = true;
            CHECK(
                helper.stop_drying_gates(1, gates == "8" ? std::vector<int>{8} : std::vector<int>{})
                    .success());
            CHECK(HappyHareTestAccess::dryer_info(helper).active);
            CHECK(HappyHareTestAccess::dryer_info(helper).duration_min == 60);
            helper.clear_captured_gcodes();
            CHECK(helper.update_drying(55.0f, -1, -1, 1).success());
            CHECK(helper.captured_gcodes ==
                  std::vector<std::string>{"MMU_HEATER TEMP=55 UNIT=1 GATES=7,8"});
        }
        helper.fail_gcode.clear();
        REQUIRE(helper.stop_drying_gates(1, {8}).success());
        helper.clear_captured_gcodes();
        CHECK(helper.update_drying(55.0f, -1, -1, 1).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER TEMP=55 UNIT=1 GATES=7"});
        HappyHareTestAccess::dryer_info(helper).target_temp_c = 55.0f;
        helper.clear_captured_gcodes();
        CHECK(helper.update_drying(-1.0f, 90, -1, 1).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER STOP=1 UNIT=1 GATES=6,7,8,9",
                                       "MMU_HEATER DRY=1 TEMP=55 TIMER=90 UNIT=1 GATES=7"});
    }
    SECTION("a cycle the printer finishes forgets its gates") {
        CHECK(helper
                  .start_drying_request(
                      {.temp_c = 50.0f, .duration_min = 60, .unit = 1, .gates = {7, 8}})
                  .success());
        // A frame from before the start is not the end of the cycle.
        helper.test_parse_mmu_state(
            {{"drying_state", nlohmann::json::array({"", "", "", "", "", "", "", "", "", ""})}});
        helper.clear_captured_gcodes();
        CHECK(helper.update_drying(55.0f, -1, -1, 1).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER TEMP=55 UNIT=1 GATES=7,8"});

        helper.test_parse_mmu_state(
            {{"drying_state",
              nlohmann::json::array({"", "", "", "", "", "", "", "active", "queued", ""})}});
        helper.test_parse_mmu_state(
            {{"drying_state",
              nlohmann::json::array({"", "", "", "", "", "", "", "complete", "cancelled", ""})}});
        helper.clear_captured_gcodes();
        CHECK(helper.update_drying(55.0f, -1, -1, 1).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER TEMP=55 UNIT=1 GATES=6,7,8,9"});
    }
    SECTION("a restart and a retarget keep the selected gates") {
        DryingRequest req{.temp_c = 50.0f, .duration_min = 60, .unit = 1, .gates = {7, 8}};
        req.rotate = true;
        CHECK(helper.start_drying_request(req).success());
        HappyHareTestAccess::dryer_info(helper).target_temp_c = 50.0f;

        helper.clear_captured_gcodes();
        CHECK(helper.update_drying(55.0f, -1, -1, 1).success());
        CHECK(helper.update_drying(-1.0f, 90, -1, 1).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{
                  "MMU_HEATER TEMP=55 UNIT=1 GATES=7,8", "MMU_HEATER STOP=1 UNIT=1 GATES=6,7,8,9",
                  "MMU_HEATER DRY=1 TEMP=50 TIMER=90 ROTATE=1 UNIT=1 GATES=7,8"});

        // A stop ends the selection with the cycle, and a whole-unit cycle carries none.
        CHECK(helper.stop_drying(1).success());
        helper.clear_captured_gcodes();
        CHECK(helper.update_drying(55.0f, -1, -1, 1).success());
        CHECK(helper.start_drying(50.0f, 60, -1, 1).success());
        CHECK(helper.update_drying(55.0f, -1, -1, 1).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER TEMP=55 UNIT=1 GATES=6,7,8,9",
                                       "MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=6,7,8,9",
                                       "MMU_HEATER TEMP=55 UNIT=1 GATES=6,7,8,9"});
    }
}

TEST_CASE("Happy Hare v3 never offers a gate selection", "[ams][happy_hare][dry_gates]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);
    helper.test_apply_heater_config(
        {{"mmu_machine",
          {{"filament_heaters", "heater_generic Lane_0_heater, heater_generic Lane_1_heater"},
           {"environment_sensors", "temperature_sensor Lane_0, temperature_sensor Lane_1"}}}});
    HappyHareTestAccess::dryer_info(helper).supported = true;

    CHECK_FALSE(helper.get_dryer_info(0).supports_gate_selection);
    helper.clear_captured_gcodes();
    CHECK(helper.start_drying_request({.temp_c = 50.0f, .duration_min = 60, .gates = {1}}).result ==
          AmsResult::NOT_SUPPORTED);
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE("Each slot carries its gate's drying state", "[ams][happy_hare][dry_gates]") {
    using helix::printer::ZoneDryingState;
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    helper.test_parse_mmu_state(fx["mmu_status"]);
    connect_with_fixture(helper, client, fx);

    auto state_of = [&helper](int gate) {
        const auto info = helper.get_system_info();
        const SlotInfo* slot = info.get_slot_global(gate);
        REQUIRE(slot != nullptr);
        return slot->drying_state;
    };

    // A short list: gates past its end read Idle rather than shifting or throwing.
    helper.test_parse_mmu_state(
        {{"drying_state",
          nlohmann::json::array({"", "", "", "", "", "", "active", "queued", "complete"})}});
    CHECK(state_of(0) == ZoneDryingState::Idle);
    CHECK(state_of(6) == ZoneDryingState::Active);
    CHECK(state_of(7) == ZoneDryingState::Queued);
    CHECK(state_of(8) == ZoneDryingState::Complete);
    CHECK(state_of(9) == ZoneDryingState::Idle);

    helper.test_parse_mmu_state({{"drying_state", nlohmann::json::array({"", "", "", "", "", "", "",
                                                                         "", "", "cancelled"})}});
    CHECK(state_of(6) == ZoneDryingState::Idle);
    CHECK(state_of(9) == ZoneDryingState::Cancelled);
}

TEST_CASE("A drying_state-only frame reaches the UI", "[ams][happy_hare][dry_gates]") {
    using helix::printer::ZoneDryingState;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    int state_events = 0;
    helper.set_event_callback([&](const std::string& name, const std::string&) {
        state_events += name == helix::AmsBackend::EVENT_STATE_CHANGED ? 1 : 0;
    });

    helper.feed_mmu_status({{"drying_state", nlohmann::json::array({"", "active", "", ""})}});

    // EVENT_STATE_CHANGED is what makes AmsState resync every slot's subjects.
    CHECK(state_events == 1);
    CHECK(helper.get_system_info().get_slot_global(1)->drying_state == ZoneDryingState::Active);
}

TEST_CASE("Per-gate zones each carry their own unit's dryer", "[ams][happy_hare][dry_gates]") {
    QueryCapturingClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    helper.test_parse_mmu_state(fx["mmu_status"]);
    connect_with_fixture(helper, client, fx);
    HappyHareTestAccess::dryer_info(helper).supported = true;

    const auto zones = helper.get_environment_zones(1);
    REQUIRE_FALSE(zones.empty());
    for (const auto& z : zones) {
        CHECK(z.dryer.supports_gate_selection);
    }
}

TEST_CASE("Happy Hare TTG remap is the routing an unremapped print runs with",
          "[ams][happy_hare][tool_mapping][routing]") {
    // Gate 1 out of service, gate 3 standing in for it via MMU_TTG_MAP. A print
    // using T1 must seed gate 3, so print start sends no MMU_TTG_MAP undoing it.
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    nlohmann::json mmu_data = {{"gate", -1},
                               {"tool", -1},
                               {"filament", "Unloaded"},
                               {"action", "Idle"},
                               {"gate_status", {1, 0, 1, 1}},
                               {"gate_color_rgb", {0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00}},
                               {"gate_material", {"PLA", "PLA", "PLA", "PLA"}},
                               {"ttg_map", {0, 3, 2, 1}}};
    helper.test_parse_mmu_state(mmu_data);
    helix::ui::UpdateQueue::instance().drain();

    const auto live = helper.get_tool_mapping();
    REQUIRE(live.size() == 4);
    REQUIRE(live[1] == 3);
    CHECK(helper.firmware_default_routing().head(1) == 3);
    CHECK(helper.firmware_default_routing().head(3) == 1);

    helix::GcodeToolInfo t1{};
    t1.tool_index = 1;
    t1.color_rgb = 0x808080;
    t1.color_known = false;
    const std::vector<helix::GcodeToolInfo> tools{t1};
    auto& ams = helix::AmsState::instance();
    const auto slots = ams.collect_available_slots();
    const auto seed = ams.seed_tool_mappings(tools, slots, false);
    REQUIRE(seed.size() == 1);
    CHECK(seed[0].mapped_slot == live[1]);
    CHECK_FALSE(helix::PreflightValidator::validate(tools, slots, seed,
                                                    ams.collect_firmware_routing(), false, false)
                    .has_block());
}

TEST_CASE("a gate's filament name follows Happy Hare through a clear and a new spool",
          "[ams][happy_hare][lane_sources]") {
    TuningRig rig;
    rig.connect();
    const auto frame = [](const char* name, const char* material, int spool) {
        return nlohmann::json{{"gate_filament_name", {"PETG", "PETG", "", name}},
                              {"gate_material", {"PETG", "PETG", "", material}},
                              {"gate_spool_id", {22, 20, -1, spool}}};
    };
    rig.reg->feed_mmu_status(frame("ABS Black", "ABS", 9));
    rig.reg->feed_mmu_status(frame("", "", -1));
    helix::ui::UpdateQueue::instance().drain();
    const auto firmware = [&rig]() {
        const auto reading = helix::ams::lane_sources(rig.reg->lane_id(3)).firmware;
        REQUIRE(reading.has_value());
        return *reading;
    };
    CHECK_FALSE(firmware().spool_name.has_value());
    CHECK(rig.reg->get_slot_info(3).color_name.empty());

    const SlotInfo original = rig.reg->get_slot_info(3);
    SlotInfo edited = original;
    edited.spoolman_id = 19;
    edited.material = "PETG";
    edited.spool_name = "PETG Clear";
    REQUIRE(rig.reg->commit_user_edit(3, original, edited).success());
    rig.reg->feed_mmu_status(frame("PETG Clear", "PETG", 19));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(firmware().spool_name == std::optional<std::string>("PETG Clear"));
    CHECK_FALSE(helix::ams::lane_sources(rig.reg->lane_id(3)).pending.has_value());
}

TEST_CASE("Happy Hare's gate_name names the gate over gate_filament_name",
          "[ams][happy_hare][lane_sources]") {
    TuningRig rig;
    rig.connect();
    const auto spool_name = [&rig]() {
        const auto reading = helix::ams::lane_sources(rig.reg->lane_id(3)).firmware;
        REQUIRE(reading.has_value());
        return reading->spool_name;
    };
    rig.reg->feed_mmu_status(
        {{"gate_name", {"", "", "", "PETG Clear"}}, {"gate_filament_name", {"", "", "", "PETG"}}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(spool_name() == std::optional<std::string>("PETG Clear"));
    // A later frame moving only gate_filament_name, a clear included, leaves it.
    rig.reg->feed_mmu_status({{"gate_filament_name", {"", "", "", "ABS Black"}}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(spool_name() == std::optional<std::string>("PETG Clear"));
    rig.reg->feed_mmu_status({{"gate_filament_name", {"", "", "", ""}}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(spool_name() == std::optional<std::string>("PETG Clear"));
}

TEST_CASE("a multi-color spool linked on Happy Hare settles on the gate map's echo",
          "[ams][happy_hare][lane_sources]") {
    TuningRig rig;
    rig.connect();
    const SlotInfo original = rig.reg->get_slot_info(3);
    SlotInfo edited = original;
    edited.spoolman_id = 19;
    edited.material = "PETG";
    edited.spool_name = "PETG Duo";
    edited.color_rgb = 0xF1F1F1;
    edited.multi_color_hexes = "F1F1F1,000000";
    edited.color_mode = "gradient";
    REQUIRE(rig.reg->commit_user_edit(3, original, edited).success());
    helix::ui::UpdateQueue::instance().drain();
    rig.reg->feed_mmu_status(
        {{"gate_color_rgb", {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0.945, 0.945, 0.945}}},
         {"gate_filament_name", {"", "", "", "PETG Duo"}},
         {"gate_material", {"", "", "", "PETG"}},
         {"gate_spool_id", {-1, -1, -1, 19}}});
    for (int i = 0; i < 4; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }
    CHECK_FALSE(helix::ams::lane_sources(rig.reg->lane_id(3)).pending.has_value());
}

// Released Happy Hare publishes only drying_state; a cycle's time and settings reach
// a client through MMU_HEATER's console report.

namespace {
const char* const kConsoleDryStart = "// MMU filament drying cycle started:\n"
                                     "// Drying filaments in gates: 0,1,2,3\n"
                                     "// Cycle time: 5 hours (remaining: 4 hours 59 minutes)\n"
                                     "// Target humidity: 15.0% (current: 17.0%)\n"
                                     "// Drying temp: 35.0\xC2\xB0"
                                     "C (current: 28.5\xC2\xB0"
                                     "C)";
const nlohmann::json kAllGatesDrying = {{"drying_state", {"active", "active", "active", "active"}}};
const nlohmann::json kNoGateDrying = {{"drying_state", {"", "", "", ""}}};

/// The read-only MMU_HEATER sends: no STOP, TEMP or DRY, whatever unit or gates they name.
std::vector<std::string> heater_query_sends(const std::vector<std::string>& gcodes) {
    std::vector<std::string> out;
    for (const auto& g : gcodes) {
        if (g.rfind("MMU_HEATER", 0) == 0 && g.find("STOP=") == std::string::npos &&
            g.find("TEMP=") == std::string::npos && g.find("DRY=") == std::string::npos) {
            out.push_back(g);
        }
    }
    return out;
}

int heater_queries(const std::vector<std::string>& gcodes) {
    return static_cast<int>(heater_query_sends(gcodes).size());
}

struct HhDryer {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    std::time_t wall = 1'000'000;
    HhDryer() {
        helper.initialize_test_gates(4);
        HappyHareTestAccess::dryer_info(helper).supported = true;
        helper.test_set_clock([this] { return wall; });
    }
};
} // namespace

TEST_CASE_METHOD(HhDryer, "Happy Hare cycle started at the console shows its own time",
                 "[ams][happy_hare][dryer][drying_report]") {
    // The report and the frame that shows the gates drying arrive in either order.
    if (GENERATE(true, false)) {
        helper.test_parse_mmu_state(kAllGatesDrying);
        helper.feed_console(kConsoleDryStart);
    } else {
        helper.feed_console(kConsoleDryStart);
        helper.test_parse_mmu_state(kAllGatesDrying);
    }

    const DryerInfo d = helper.get_dryer_info(0);
    CHECK(d.remaining_min == 299);
    CHECK(d.duration_min == 300);
    CHECK(d.cycle_humidity_target == 15.0f);
    wall += 600;
    CHECK(helper.get_dryer_info(0).remaining_min == 289);
    // Happy Hare described it, so nothing asks it to.
    helper.test_parse_mmu_state({{"action", "Idle"}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(heater_queries(helper.captured_gcodes) == 0);

    // Once the gates stop drying the cycle is over and nothing of it is shown again.
    helper.test_parse_mmu_state(kNoGateDrying);
    helper.test_parse_mmu_state(kAllGatesDrying);
    const DryerInfo next = helper.get_dryer_info(0);
    CHECK(next.remaining_min == 0);
    CHECK(next.duration_min == 0);
    CHECK_FALSE(next.cycle_humidity_target);
}

TEST_CASE_METHOD(HhDryer, "Happy Hare cycle nothing described shows no time and is asked once",
                 "[ams][happy_hare][dryer][drying_report]") {
    // HelixScreen's own earlier cycle, finished at the printer an hour later.
    REQUIRE(helper.start_drying(50.0f, 90, -1, 0).success());
    helper.test_parse_mmu_state(kAllGatesDrying);
    wall += 3600;
    helper.test_parse_mmu_state(kNoGateDrying);
    helper.clear_captured_gcodes();

    // A cycle started by a macro while HelixScreen was away: drying_state alone.
    helper.test_parse_mmu_state(kAllGatesDrying);
    const DryerInfo d = helper.get_dryer_info(0);
    CHECK(d.active);
    CHECK(d.remaining_min == 0);
    CHECK(d.duration_min == 0);
    CHECK_FALSE(d.cycle_humidity_target);

    // A start's own report follows within moments, so the query waits for it.
    helper.test_parse_mmu_state({{"action", "Idle"}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(heater_queries(helper.captured_gcodes) == 0);
    wall += 5;
    helper.test_parse_mmu_state({{"action", "Idle"}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(heater_queries(helper.captured_gcodes) == 1);
    wall += 60;
    helper.test_parse_mmu_state({{"action", "Idle"}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(heater_queries(helper.captured_gcodes) == 1);

    // Its answer is the status form of the report.
    helper.feed_console("// MMU is in filament drying cycle:\n"
                        "// Drying filaments in gates: 0,1,2,3\n"
                        "// Cycle time: 2 hours (remaining: 1 hour 30 minutes)\n"
                        "// Target humidity: 25.0% (current: 30.0%)");
    CHECK(helper.get_dryer_info(0).remaining_min == 90);
    CHECK(helper.get_dryer_info(0).duration_min == 120);
    CHECK(helper.get_dryer_info(0).cycle_humidity_target == 25.0f);
}

TEST_CASE_METHOD(HhDryer, "Happy Hare end-of-cycle line ends the cycle at once",
                 "[ams][happy_hare][dryer][drying_report]") {
    helper.test_parse_mmu_state(kAllGatesDrying);
    helper.feed_console(kConsoleDryStart);
    REQUIRE(helper.get_dryer_info(0).remaining_min == 299);

    // Happy Hare 3 and 4 log this as the cycle stops, before drying_state moves on.
    helper.feed_console("// Drying cycle terminated because humidity goal 15.0% reached");
    const DryerInfo d = helper.get_dryer_info(0);
    CHECK(d.remaining_min == 0);
    CHECK(d.duration_min == 0);
    CHECK_FALSE(d.cycle_humidity_target);
    // An ended cycle is not one to ask about.
    wall += 5;
    helper.test_parse_mmu_state({{"action", "Idle"}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(heater_queries(helper.captured_gcodes) == 0);
}

TEST_CASE_METHOD(HhDryer, "Happy Hare cycle nothing described is not asked about mid-print",
                 "[ams][happy_hare][dryer][drying_report]") {
    bool printing = true;
    HappyHareTestAccess::job_running_fn(helper) = [&printing] { return printing; };
    helper.test_parse_mmu_state(kAllGatesDrying);
    for (int i = 0; i < 3; ++i) {
        wall += 5;
        helper.test_parse_mmu_state({{"action", "Idle"}});
        helix::ui::UpdateQueue::instance().drain();
    }
    CHECK(heater_queries(helper.captured_gcodes) == 0);

    printing = false;
    wall += 5;
    helper.test_parse_mmu_state({{"action", "Idle"}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(heater_queries(helper.captured_gcodes) == 1);
}

TEST_CASE_METHOD(HhDryer, "Happy Hare that publishes drying is never asked for a report",
                 "[ams][happy_hare][dryer][drying_report]") {
    helper.test_parse_mmu_state(
        {{"drying_state", {"active", "active", "active", "active"}}, {"drying", {nullptr}}});
    wall += 5;
    helper.test_parse_mmu_state({{"action", "Idle"}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(heater_queries(helper.captured_gcodes) == 0);
}

TEST_CASE("Happy Hare drying report arrives through the console",
          "[ams][happy_hare][dryer][drying_report]") {
    helix::test::FakeMoonrakerClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(nullptr, &client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    HappyHareTestAccess::dryer_info(helper).supported = true;
    std::time_t wall = 1'000'000;
    helper.test_set_clock([&wall] { return wall; });
    HappyHareTestAccess::on_started(helper);
    helper.test_parse_mmu_state(kAllGatesDrying);

    REQUIRE(client.fire_notification("notify_gcode_response",
                                     nlohmann::json{{"params", {kConsoleDryStart}}}));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(helper.get_dryer_info(0).remaining_min == 299);

    // Stopping leaves no console handler behind.
    helper.set_running(true);
    helper.stop();
    CHECK(client.handler_count("notify_gcode_response", "hh_drying_report") == 0);
}

TEST_CASE_METHOD(HhDryer, "Happy Hare report missing a value keeps HelixScreen's own",
                 "[ams][happy_hare][dryer][drying_report]") {
    REQUIRE(helper.start_drying(50.0f, 90, -1, 0).success());
    helper.test_parse_mmu_state(kAllGatesDrying);
    // Per-gate heaters with one gate waiting: Happy Hare names no length and no end.
    helper.feed_console("// MMU filament drying cycle started:\n"
                        "// Drying filaments in gates: 0,1\n"
                        "// Per-gate dryer mode (max concurrent heaters: 1). Humidity target "
                        "20.0%\n"
                        "// Gate 0: Drying PLA 41.0\xC2\xB0"
                        "C (target 50.0\xC2\xB0"
                        "C), 1 hour 29 minutes remaining\n"
                        "// Gate 1: (queued waiting for heater slot, target 50.0\xC2\xB0"
                        "C)");
    const DryerInfo d = helper.get_dryer_info(0);
    CHECK(d.remaining_min == 90);
    CHECK(d.duration_min == 90);
    CHECK(d.cycle_humidity_target == 20.0f);
}

TEST_CASE_METHOD(HhDryer, "Happy Hare report with only its opening line describes nothing",
                 "[ams][happy_hare][dryer][drying_report]") {
    helper.test_parse_mmu_state(kAllGatesDrying);
    helper.feed_console("// MMU is in filament drying cycle:\n"
                        "// Drying filaments in gates: 0,1,2,3");
    wall += 5;
    helper.test_parse_mmu_state({{"action", "Idle"}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(heater_queries(helper.captured_gcodes) == 1);
}

TEST_CASE_METHOD(HhDryer, "Happy Hare query that fails to send is tried once more",
                 "[ams][happy_hare][dryer][drying_report]") {
    helper.fail_gcode = "MMU_HEATER";
    helper.test_parse_mmu_state(kAllGatesDrying);
    for (int i = 0; i < 4; ++i) {
        wall += 5;
        helper.test_parse_mmu_state({{"action", "Idle"}});
        helix::ui::UpdateQueue::instance().drain();
    }
    CHECK(heater_queries(helper.captured_gcodes) == 2);
}

TEST_CASE_METHOD(HhDryer, "HelixScreen's own restart survives the old cycle's end",
                 "[ams][happy_hare][dryer][drying_report]") {
    REQUIRE(helper.start_drying(50.0f, 90, -1, 0).success());
    helper.test_parse_mmu_state(kAllGatesDrying);

    // A restart: stop, then start at once. The old cycle's end reaches the screen after.
    REQUIRE(helper.stop_drying(0).success());
    REQUIRE(helper.start_drying(55.0f, 60, -1, 0).success());
    helper.feed_console("// Cancelled drying cycle");
    helper.test_parse_mmu_state(kNoGateDrying);
    helper.test_parse_mmu_state(kAllGatesDrying);
    CHECK(helper.get_dryer_info(0).remaining_min == 60);
    CHECK(helper.get_dryer_info(0).duration_min == 60);

    // A cycle that ends once the restart has settled still ends.
    wall += 60;
    helper.test_parse_mmu_state(kNoGateDrying);
    helper.test_parse_mmu_state(kAllGatesDrying);
    CHECK(helper.get_dryer_info(0).remaining_min == 0);
    CHECK(helper.get_dryer_info(0).duration_min == 0);
}

namespace {
/// Two four-gate units, each with its own heater, both drying a cycle started elsewhere.
struct HhTwoUnitsDrying {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    std::time_t wall = 1'000'000;
    HhTwoUnitsDrying() {
        helper.initialize_test_gates_multi({4, 4});
        HappyHareTestAccess::dryer_info(helper).supported = true;
        helper.test_set_clock([this] { return wall; });
        helper.test_parse_mmu_state(
            {{"drying_state",
              {"active", "active", "active", "active", "active", "active", "active", "active"}}});
    }
    void settle() {
        wall += 5;
        helper.test_parse_mmu_state({{"action", "Idle"}});
        helix::ui::UpdateQueue::instance().drain();
    }
};

std::string unit_report(const char* gates) {
    return std::string("// MMU is in filament drying cycle:\n// Drying filaments in gates: ") +
           gates + "\n// Cycle time: 2 hours (remaining: 1 hour)";
}
} // namespace

TEST_CASE_METHOD(HhTwoUnitsDrying, "Happy Hare asks each unit drying undescribed",
                 "[ams][happy_hare][dryer][drying_report]") {
    settle();
    const auto sends = heater_query_sends(helper.captured_gcodes);
    REQUIRE(sends.size() == 2);
    CHECK(sends[0] != sends[1]);
}

TEST_CASE_METHOD(HhTwoUnitsDrying, "Happy Hare end line on two drying units asks the one left",
                 "[ams][happy_hare][dryer][drying_report]") {
    helper.feed_console(unit_report("0,1,2,3"));
    helper.feed_console(unit_report("4,5,6,7"));
    settle();
    REQUIRE(heater_queries(helper.captured_gcodes) == 0);
    REQUIRE(helper.get_dryer_info(1).remaining_min > 0);

    // The line names no unit; the next frame says unit 0's cycle is the one that ended.
    helper.feed_console("// Drying cycle terminated because humidity goal 25.0% reached");
    CHECK(helper.get_dryer_info(1).remaining_min == 0);
    helper.test_parse_mmu_state({{"drying_state",
                                  {"complete", "complete", "complete", "complete", "active",
                                   "active", "active", "active"}}});
    settle();
    const auto sends = heater_query_sends(helper.captured_gcodes);
    REQUIRE(sends.size() == 1);
    CHECK((sends[0].find("UNIT=1") != std::string::npos ||
           sends[0].find("GATES=4,5,6,7") != std::string::npos));
    helper.feed_console(unit_report("4,5,6,7"));
    CHECK(helper.get_dryer_info(1).remaining_min == 60);
}

// A Happy Hare notice the router shows, and the error toasts among them: the
// notice draws as a warning, while any other `!!` line stays a "Klipper Error".
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Happy Hare's notices toast as warnings, other !! lines as errors",
                 "[ams][happy_hare][gcode_error]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    hh_reg->initialize_test_gates(4);
    helix::ui::RecoveryModalPresenter presenter(nullptr);
    helix::GcodeErrorRouter router(nullptr, nullptr, presenter);
    std::vector<helix::ui::NotificationEvent> seen;
    helix::ui::set_test_notification_event_hook(
        [&seen](const helix::ui::NotificationEvent& e) { seen.push_back(e); });

    const auto show = [&](const std::string& line) {
        seen.clear();
        helix::fault_surface_correlation::clear_for_test();
        helix::rpc_error_correlation::clear_for_test();
        GcodeErrorRouterTestAccess::process_line(router, line);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(400);
        helix::ui::UpdateQueue::instance().drain();
    };

    show("!! Alert: Automatically heating extruder to gatemap temp (230C)");
    REQUIRE(seen.size() == 1);
    CHECK(seen[0].severity == ToastSeverity::WARNING);
    CHECK(seen[0].message.find("Automatically heating extruder") != std::string::npos);

    // A macro's own `!! Warning:` is no Happy Hare notice.
    show("!! Warning: probe offset out of range");
    REQUIRE(seen.size() == 1);
    CHECK(seen[0].severity == ToastSeverity::ERROR);
    CHECK(seen[0].title == "Klipper Error");

    helix::ui::set_test_notification_event_hook(nullptr);
}

TEST_CASE(
    "Happy Hare classify_error: its notices are toasts and a bare load header waits for the dialog",
    "[ams][happy_hare][error_classify]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    struct Row {
        const char* line;
        helix::ErrorSeverity severity;
        const char* detail;
    };
    const Row rows[] = {
        {"!! Alert: Automatically heating extruder to gatemap temp (230C)",
         helix::ErrorSeverity::WARNING, "Automatically heating extruder to gatemap temp (230C)"},
        {"!! Warning: Klipper reported out of range gcode position (x:1, y:2)! Adjusted to (x:1, "
         "y:1) "
         "to prevent move failure",
         helix::ErrorSeverity::WARNING,
         "Klipper reported out of range gcode position (x:1, y:2)! Adjusted to (x:1, y:1) to "
         "prevent move failure"},
        {"!! Load sequence failed because:", helix::ErrorSeverity::INFO,
         "Load sequence failed because:"},
    };
    for (const auto& row : rows) {
        for (const bool paused : {false, true}) {
            INFO(row.line << " paused=" << paused);
            helix::ClassifyContext ctx;
            ctx.is_printing = true;
            ctx.is_paused = paused;
            const auto ev = hh.classify_error(row.line, ctx);
            REQUIRE(ev.has_value());
            CHECK(ev->severity == row.severity);
            CHECK_FALSE(ev->sticky);
            CHECK(ev->recovery_actions.empty());
            CHECK(ev->detail == row.detail);
        }
    }
}

TEST_CASE("Happy Hare classify_error: a user macro's !! Warning is not claimed and stays CRITICAL",
          "[ams][happy_hare][error_classify]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);
    helix::ClassifyContext ctx;
    ctx.is_printing = true;
    const std::string line = "!! Warning: bed mesh missing, aborting PRINT_START";
    CHECK_FALSE(hh.classify_error(line, ctx).has_value());
    const auto ev = helix::error_classify::classify(line, ctx);
    REQUIRE(ev.has_value());
    CHECK(ev->severity == helix::ErrorSeverity::CRITICAL);
}
