// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// AmsBackendHappyHare: slot edits, the tool map, endless spool and the next spool.

#include "ams_backend_happy_hare.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "lane_translation.h"
#include "print_lifecycle_state.h" // job_holds_machine
#include "printer_print_state.h"
#include "printer_state.h"      // PrinterState: mid-print clear guard
#include "translation_loader.h" // TR_NOOP

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

namespace helix {

namespace {
/// Clear Spool hands over a slot with nothing on it. An editor always carries the whole slot.
bool is_full_clear(const SlotInfo& info) {
    return !has_tracked_spool(info) && !info.has_filament_info() && info.brand.empty() &&
           info.spool_name.empty();
}

/// Spoolman pull mode refuses local gate-map writes by logging the refusal
/// only, so an edit there is refused before anything is written: the gate map
/// is Spoolman's, and HelixScreen keeps no copy of its own.
AmsError pull_mode_refusal() {
    return AmsError(AmsResult::COMMAND_FAILED, "Happy Hare Spoolman pull mode owns the gate map",
                    lv_tr("this printer fills its gates from Spoolman, so change the spool there"),
                    lv_tr("Make color, material and spool changes in Spoolman."));
}

/// A weight as the gate map's whole grams, -1 for unknown.
int gate_map_grams(float grams) {
    return grams >= 0.0F ? static_cast<int>(std::lround(grams)) : -1;
}

/// Whether @p info moves a weight the gate map holds for the gate @p old
/// describes, compared in the gate map's whole grams.
bool edits_gate_weights(const SlotInfo& old, const SlotInfo& info) {
    return gate_map_grams(info.remaining_weight_g) != gate_map_grams(old.remaining_weight_g) ||
           gate_map_grams(info.total_weight_g) != gate_map_grams(old.total_weight_g);
}

/// True when @p info moves anything the gate map holds for the gate @p old
/// describes. A tool remap is not a gate-map field, and a weight is one only
/// when @p weights (Happy Hare 4.2).
bool edits_gate_map(const SlotInfo& old, const SlotInfo& info, bool weights) {
    return info.material != old.material || info.color_rgb != old.color_rgb ||
           info.spool_name != old.spool_name || info.brand != old.brand ||
           info.spoolman_id != old.spoolman_id || (weights && edits_gate_weights(old, info));
}
} // namespace

helix::ams::EditPlan AmsBackendHappyHare::plan_edit_locked(int slot_index, const SlotInfo& before,
                                                           const SlotInfo& edited) const {
    helix::ams::EditPlan plan;
    const bool weights = gate_map_holds_weights_locked();
    if (system_info_.spoolman_mode == SpoolmanMode::PULL &&
        edits_gate_map(before, edited, weights)) {
        plan.refusal = pull_mode_refusal();
        return plan;
    }
    if (weights) {
        const auto whole = [](float grams) {
            return grams >= 0.0F ? static_cast<float>(gate_map_grams(grams)) : grams;
        };
        SlotInfo stored = edited;
        stored.remaining_weight_g = whole(edited.remaining_weight_g);
        stored.total_weight_g = whole(edited.total_weight_g);
        if (stored.remaining_weight_g != edited.remaining_weight_g ||
            stored.total_weight_g != edited.total_weight_g) {
            plan.stored = std::move(stored);
        }
    }

    if (is_full_clear(edited) && !is_full_clear(before)) {
        // The UI refuses a clear while a job holds the machine; this is the backstop that keeps
        // the gate map from changing under a running print.
        if (api_ && slot_index == system_info_.current_slot &&
            job_holds_machine(api_->printer_state().print_state().get_print_lifecycle())) {
            spdlog::warn("[AMS HappyHare] Clear of gate {} reached us mid-print; firmware write "
                         "skipped",
                         slot_index);
            plan.left_out = AmsError(
                AmsResult::COMMAND_FAILED,
                "A running print is using this gate; firmware write skipped",
                lv_tr("Couldn't clear the printer's gate map"),
                lv_tr("A print is running on this gate. HelixScreen cleared its own copy; clear it "
                      "again once the print finishes."));
            plan.left_out->partially_applied = true;
            return plan;
        }
        plan.command = clear_command_locked(slot_index);
    } else {
        plan.command = gate_map_command_locked(slot_index, before, edited);
        if (!edited.material.empty() && !IMoonrakerAPI::is_safe_material_param(edited.material)) {
            plan.left_out =
                AmsErrorHelper::material_not_sendable(edited.material, /*rest_saved=*/true);
        }
    }
    if (edited.mapped_tool != before.mapped_tool && edited.mapped_tool >= 0) {
        plan.command +=
            fmt::format("{}MMU_TTG_MAP TOOL={} GATE={}", plan.command.empty() ? "" : "\n",
                        edited.mapped_tool, slot_index);
    }
    return plan;
}

std::function<void()> AmsBackendHappyHare::on_edit_started_locked(int slot_index,
                                                                  const SlotInfo& before,
                                                                  const SlotInfo& edited) {
    return map_tool_with_edit_locked(slots_, slot_index, before, edited);
}

// Happy Hare keeps an omitted field, so each one is named empty. An omitted TEMP is the default
// temperature up to 4.2.0 and the gate's own after, and TEMP=0 is the gate's own on all, so a
// reset names the default. RESET wipes every gate on v2 and v3, and AVAILABLE=0 marks the gate
// empty: neither is sent. SPOOLID=-1 clears the weights only of a gate that had a spool.
std::string AmsBackendHappyHare::clear_command_locked(int gate) const {
    const std::optional<int>& temp = config_defaults_.default_extruder_temp;
    return fmt::format("MMU_GATE_MAP GATE={} MATERIAL= COLOR= NAME= VENDOR= SPOOLID=-1{}{} QUIET=1",
                       gate, temp ? fmt::format(" TEMP={}", *temp) : "",
                       gate_map_holds_weights_locked() ? " WEIGHT=-1 INITIAL_WEIGHT=-1" : "");
}

std::string AmsBackendHappyHare::gate_map_command_locked(int gate, const SlotInfo& before,
                                                         const SlotInfo& edited) const {
    std::string fields;
    if (ams::is_declarable_color(edited.color_rgb)) {
        fields += fmt::format(" COLOR={:06X}", edited.color_rgb & 0xFFFFFF);
    } else if (ams::is_declarable_color(before.color_rgb)) {
        fields += " COLOR=";
    }
    // An empty value clears a field the gate held; one with unsafe characters is not sent.
    const auto text = [&fields](const char* name, const std::string& was, const std::string& now) {
        if (now.empty()) {
            fields += was.empty() ? "" : fmt::format(" {}=", name);
        } else if (IMoonrakerAPI::is_safe_material_param(now)) {
            fields += fmt::format(" {}={}", name, IMoonrakerAPI::gcode_param_value(now));
        } else {
            spdlog::warn("[AMS HappyHare] Skipping {} - unsafe characters in: {}", name, now);
        }
    };
    text("MATERIAL", before.material, edited.material);
    if (is_v4_locked()) {
        text("VENDOR", before.brand, edited.brand);
    }
    if (edited.spool_name != before.spool_name) {
        text("NAME", before.spool_name, edited.spool_name);
    }
    if (edited.spoolman_id > 0) {
        fields += fmt::format(" SPOOLID={}", edited.spoolman_id);
    } else if (edited.spoolman_id == 0 && before.spoolman_id > 0) {
        fields += " SPOOLID=-1";
    }
    if (gate_map_holds_weights_locked() && edits_gate_weights(before, edited)) {
        fields +=
            fmt::format(" WEIGHT={} INITIAL_WEIGHT={}", gate_map_grams(edited.remaining_weight_g),
                        gate_map_grams(edited.total_weight_g));
    }
    const int temp = edited.nozzle_print_temp();
    if (temp > 0 && temp != before.nozzle_print_temp()) {
        fields += fmt::format(" TEMP={}", temp);
    } else if (!fields.empty()) {
        fields += " TEMP=0"; // the gate's own: an omitted TEMP is the default up to 4.2.0
    }
    return fields.empty() ? fields : fmt::format("MMU_GATE_MAP GATE={}{}", gate, fields);
}

void AmsBackendHappyHare::on_lane_records_read_locked() {
    migrate_record_weights_locked();
}

// Before 4.2 the weights live only in our extras record. Each gate is decided once: its
// weights go to the gate map where that reads unknown, and out of the record either way. A
// gate whose weights are Spoolman's sends nothing.
void AmsBackendHappyHare::migrate_record_weights_locked() {
    if (!gate_map_holds_weights_locked() || gate_map_remaining_raw_.empty()) {
        return;
    }
    for (int gate = 0; gate < slots_.slot_count(); ++gate) {
        const nlohmann::json* wire = lane_record_wire(gate);
        const auto* entry = slots_.get(gate);
        if (!wire || !entry || weights_migrated_.count(gate) > 0 ||
            gate >= static_cast<int>(gate_map_remaining_raw_.size())) {
            continue;
        }
        const bool spoolman_owned =
            system_info_.spoolman_mode == SpoolmanMode::PULL || entry->info.spoolman_id > 0;
        const float remaining = helix::json_util::safe_float(*wire, "remaining_weight_g", -1.0F);
        const float total = helix::json_util::safe_float(*wire, "total_weight_g", -1.0F);
        if (remaining < 0.0F && total < 0.0F) {
            continue;
        }
        weights_migrated_.insert(gate);
        const auto unknown = [gate](const std::vector<int>& raw) {
            return gate < static_cast<int>(raw.size()) && raw[static_cast<size_t>(gate)] < 0;
        };
        std::string params;
        if (remaining >= 0.0F && unknown(gate_map_remaining_raw_)) {
            params += fmt::format(" WEIGHT={}", gate_map_grams(remaining));
        }
        if (total >= 0.0F && unknown(gate_map_initial_raw_)) {
            params += fmt::format(" INITIAL_WEIGHT={}", gate_map_grams(total));
        }
        if (!params.empty() && !spoolman_owned) {
            spdlog::info("[AMS HappyHare] Moving gate {}'s stored weight to the gate map", gate);
            execute_gcode(fmt::format("MMU_GATE_MAP GATE={}{} TEMP=0 QUIET=1", gate, params));
        }
        // The record is saved through 4.2's extras fields, which leave the weights out.
        if (override_store_ && overrides_.count(gate) > 0) {
            helix::ams::save_override_async(override_store_.get(), gate, overrides_[gate],
                                            backend_log_tag(), "Weight migration", lane_id(gate));
        }
    }
}

void AmsBackendHappyHare::persist_slot_weight(int slot_index, float remaining_weight_g,
                                              float total_weight_g) {
    bool to_gate_map = false;
    bool send = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        to_gate_map = gate_map_holds_weights_locked();
        const auto* entry = slots_.get(slot_index);
        send = to_gate_map && entry && system_info_.spoolman_mode != SpoolmanMode::PULL &&
               entry->info.spoolman_id <= 0 && remaining_weight_g >= 0.0F;
    }
    if (!to_gate_map) {
        AmsSubscriptionBackend::persist_slot_weight(slot_index, remaining_weight_g, total_weight_g);
        return;
    }
    if (!send) {
        return;
    }
    std::string cmd = fmt::format("MMU_GATE_MAP GATE={} WEIGHT={}", slot_index,
                                  gate_map_grams(remaining_weight_g));
    if (total_weight_g >= 0.0F) {
        cmd += fmt::format(" INITIAL_WEIGHT={}", gate_map_grams(total_weight_g));
    }
    cmd += " TEMP=0 QUIET=1";
    execute_gcode(cmd);
}

SlotInfo* AmsBackendHappyHare::identity_slot_locked(int slot_index) {
    return cached_slot_locked(slot_index);
}

uint64_t AmsBackendHappyHare::firmware_tool_mapping_generation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slots_.firmware_mapping_generation();
}

AmsError AmsBackendHappyHare::can_set_tool_mapping(int tool_number, int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return can_set_tool_mapping_locked(tool_number, slot_index);
}

AmsError AmsBackendHappyHare::can_set_tool_mapping_locked(int tool_number, int slot_index) const {
    if (tool_number < 0 || tool_number >= static_cast<int>(system_info_.tool_to_slot_map.size())) {
        return AmsErrorHelper::tool_out_of_range(tool_number);
    }
    if (!slots_.is_valid_index(slot_index)) {
        return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, slots_.slot_count() - 1);
    }
    return AmsErrorHelper::success();
}

AmsError AmsBackendHappyHare::set_tool_mapping_impl(int tool_number, int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (auto err = can_set_tool_mapping_locked(tool_number, slot_index); !err.success()) {
            return err;
        }

        for (size_t i = 0; i < system_info_.tool_to_slot_map.size(); ++i) {
            if (i != static_cast<size_t>(tool_number) &&
                system_info_.tool_to_slot_map[i] == slot_index) {
                spdlog::warn("[AMS HappyHare] Tool {} will share slot {} with tool {}", tool_number,
                             slot_index, i);
                break;
            }
        }
    }

    // Send MMU_TTG_MAP command to update tool-to-gate mapping (Happy Hare uses "gate" in its API)
    const std::string cmd = fmt::format("MMU_TTG_MAP TOOL={} GATE={}", tool_number, slot_index);

    spdlog::info("[AMS HappyHare] Mapping T{} to slot {}", tool_number, slot_index);
    return execute_gcode(cmd);
}

// Bypass Mode Operations

bool AmsBackendHappyHare::is_bypass_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.current_slot == -2;
}

std::optional<bool> AmsBackendHappyHare::toolhead_filament_unaccounted() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!system_info_.filament_loaded) {
        return false;
    }
    // current_slot: >=0 gate feeding, -1 none, -2 bypass.
    return system_info_.current_slot == -1;
}

// Endless Spool Operations (group-based, runtime-editable on a single unit)

helix::printer::EndlessSpoolCapabilities
AmsBackendHappyHare::get_endless_spool_capabilities() const {
    std::lock_guard<std::mutex> lock(mutex_);
    using namespace helix::printer;

    EndlessSpoolCapabilities caps;
    caps.availability = EndlessSpoolAvailability::Available;
    caps.enabled =
        system_info_.endless_spool_enabled ? EndlessSpoolEnabled::On : EndlessSpoolEnabled::Off;

    if (!slots_.is_initialized()) {
        caps.editability = EndlessSpoolEditability::ReadOnly;
        caps.restriction = EndlessSpoolRestriction::NotReady;
        caps.enabled = EndlessSpoolEnabled::Unknown;
        return caps;
    }
    // endless_spool_auto_groups: Happy Hare rebuilds the groups from the gate map and ignores
    // GROUPS=. ENABLE= still works, and has no unit.
    caps.switchable = true;
    // v3 ignores GROUPS while the feature is off; v4 stores it either way.
    caps.edits_need_enabled = !is_v4_locked();
    if (endless_spool_auto_groups_) {
        caps.editability = EndlessSpoolEditability::ReadOnly;
        caps.restriction = EndlessSpoolRestriction::GroupsFollowSlots;
        return caps;
    }
    caps.editability = EndlessSpoolEditability::Group;
    return caps;
}

AmsError AmsBackendHappyHare::apply_endless_spool_enabled(bool enabled) {
    // Happy Hare persists the choice itself (mmu_state_enable_endless_spool).
    return send_endless_spool_switch(std::string("MMU_ENDLESS_SPOOL ENABLE=") +
                                     (enabled ? "1" : "0") + " QUIET=1");
}

helix::printer::EndlessSpoolConfig AmsBackendHappyHare::get_endless_spool_config() const {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!slots_.is_initialized()) {
        return {};
    }
    std::vector<int> group_ids;
    group_ids.reserve(static_cast<size_t>(slots_.slot_count()));
    for (int i = 0; i < slots_.slot_count(); ++i) {
        const auto* entry = slots_.get(i);
        group_ids.push_back(entry ? entry->info.endless_spool_group : -1);
    }
    return helix::printer::endless_spool_config_from_groups(group_ids);
}

AmsError AmsBackendHappyHare::apply_endless_spool_backup(int slot_index, int backup_slot) {
    std::string csv;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        // Availability, editability, ranges, self-backup and v3's
        // feature-off refusal are settled by AmsBackend::set_endless_spool_backup().

        const int n = slots_.slot_count();

        // Happy Hare wants a non-negative group id for every gate.
        std::vector<int> groups(n, -1);
        int next_unique = 0;
        for (int i = 0; i < n; ++i) {
            const auto* e = slots_.get(i);
            int gate = (e ? e->info.global_index : i);
            if (gate < 0 || gate >= n) {
                gate = i;
            }
            int g = (e && e->info.endless_spool_group >= 0) ? e->info.endless_spool_group : -1;
            groups[gate] = g;
            if (g >= next_unique) {
                next_unique = g + 1;
            }
        }
        for (int i = 0; i < n; ++i) {
            if (groups[i] < 0) {
                groups[i] = next_unique++;
            }
        }

        if (backup_slot < 0) {
            // Remove backup: move this gate into a fresh standalone group.
            int mx = 0;
            for (int g : groups) {
                mx = std::max(mx, g);
            }
            groups[slot_index] = mx + 1;
        } else {
            // Join the backup gate's group so the two back each other up.
            groups[slot_index] = groups[backup_slot];
        }

        for (int i = 0; i < n; ++i) {
            if (i) {
                csv += ',';
            }
            csv += std::to_string(groups[i]);
        }
    }

    spdlog::info("[AMS HappyHare] Setting endless spool: slot {} backup {} -> GROUPS={}",
                 slot_index, backup_slot, csv);
    // No ENABLE=: the guard above already established that endless spool is on,
    // so GROUPS will be honored, and passing ENABLE=1 would persist a state
    // change the user did not ask for.
    return execute_gcode("MMU_ENDLESS_SPOOL QUIET=1 GROUPS=" + csv);
}

#if HELIX_HAS_TOOL_MAP_EDITOR
namespace {
std::string join_csv(const std::vector<int>& values) {
    std::string csv;
    for (size_t i = 0; i < values.size(); ++i) {
        if (i) {
            csv += ',';
        }
        csv += std::to_string(values[i]);
    }
    return csv;
}
} // namespace

AmsError AmsBackendHappyHare::apply_tool_mapping_batch(const std::vector<int>& target) {
    const std::string cmd = "MMU_TTG_MAP MAP=" + join_csv(target) + " QUIET=1";
    spdlog::info("[AMS HappyHare] Remapping tools: {}", cmd);
    return execute_gcode(cmd);
}

AmsError AmsBackendHappyHare::apply_endless_spool_batch(const std::vector<int>& target) {
    const std::string cmd = "MMU_ENDLESS_SPOOL QUIET=1 GROUPS=" + join_csv(target);
    spdlog::info("[AMS HappyHare] Setting endless spool groups: {}", cmd);
    return execute_gcode(cmd);
}

std::optional<helix::printer::ToolMapState> AmsBackendHappyHare::tool_map_defaults() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const int gates = slots_.slot_count();
    if (gates <= 0) {
        return std::nullopt;
    }
    helix::printer::ToolMapState defaults;
    if (static_cast<int>(config_default_ttg_map_.size()) == gates) {
        defaults.tool_to_slot = config_default_ttg_map_;
    } else {
        for (int g = 0; g < gates; ++g) {
            defaults.tool_to_slot.push_back(g);
        }
    }
    if (static_cast<int>(config_default_es_groups_.size()) == gates) {
        defaults.endless_spool =
            helix::printer::canonical_endless_spool_groups(config_default_es_groups_);
    } else {
        for (int g = 0; g < gates; ++g) {
            defaults.endless_spool.push_back(g);
        }
    }
    return defaults;
}
#endif // HELIX_HAS_TOOL_MAP_EDITOR

AmsError AmsBackendHappyHare::reset_tool_mappings() {
    spdlog::info("[AMS HappyHare] Resetting tool mappings to 1:1");

    int tool_count = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tool_count = static_cast<int>(system_info_.tool_to_slot_map.size());
    }

    // Reset to 1:1 mapping (T0→Gate0, T1→Gate1, etc.)
    // Continue on failure to reset as many as possible, return first error
    AmsError first_error = AmsErrorHelper::success();
    for (int tool = 0; tool < tool_count; tool++) {
        AmsError result = set_tool_mapping(tool, tool);
        if (!result.success()) {
            spdlog::error("[AMS HappyHare] Failed to reset tool {} mapping: {}", tool,
                          result.technical_msg);
            if (first_error.success()) {
                first_error = result;
            }
        }
    }

    return first_error;
}

AmsError AmsBackendHappyHare::reset_endless_spool() {
    // v3 returns before RESET while endless spool is off, hence ENABLE=1; RESET then restores the
    // configured enable too. v4 takes RESET first.
    spdlog::info("[AMS HappyHare] Resetting endless spool groups to config defaults");
    return execute_gcode("MMU_ENDLESS_SPOOL ENABLE=1 RESET=1 QUIET=1");
}

#if HELIX_HAS_AMS_DEVICE_EXTRAS
const char* AmsBackendHappyHare::next_spool_refusal() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (system_info_.spoolman_mode == SpoolmanMode::PULL) {
        return TR_NOOP("Happy Hare's Spoolman mode is pull");
    }
    return nullptr;
}

AmsError AmsBackendHappyHare::assign_next_spool(int spool_id) {
    if (spool_id < 0) {
        return AmsErrorHelper::not_supported("Spool id " + std::to_string(spool_id));
    }
    if (spool_id > 0) {
        if (const char* refusal = next_spool_refusal()) {
            return AmsErrorHelper::not_supported(refusal);
        }
    }
    return execute_gcode(fmt::format("MMU_GATE_MAP NEXT_SPOOLID={}", spool_id));
}
#endif // HELIX_HAS_AMS_DEVICE_EXTRAS

} // namespace helix
