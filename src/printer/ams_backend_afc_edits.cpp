// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Edits to a lane: its spool, its tool, its runout lane, and what an eject keeps.

#include "ams_backend_afc.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "filament_variants.h"
#include "i_moonraker_api.h"
#include "lane_apply.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <optional>
#include <vector>

namespace helix {

bool AmsBackendAfc::printer_retains_spool_info() const {
    std::lock_guard<std::mutex> lock(mutex_);

    // ALL semantics: any lane at remember_spool = false clears on eject. A
    // lane that never reported the key is not retaining either.
    if (!every_lane_reports_remember_spool_locked()) {
        return false;
    }
    return std::all_of(lane_remember_spool_.begin(), lane_remember_spool_.end(),
                       [](const auto& entry) { return entry.second; });
}

bool AmsBackendAfc::firmware_owns_spool_retention() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return every_lane_reports_remember_spool_locked();
}

bool AmsBackendAfc::every_lane_reports_remember_spool_locked() const {
    return !lane_remember_spool_.empty() &&
           static_cast<int>(lane_remember_spool_.size()) == slots_.slot_count();
}

AmsError AmsBackendAfc::set_firmware_spool_retention(bool keep) {
    std::vector<std::string> lanes;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (int i = 0; i < slots_.slot_count(); ++i) {
            lanes.push_back(slots_.name_of(i));
        }
    }
    // AFC saves the value per lane in its own config; the next status frame
    // reports it back.
    for (const auto& lane : lanes) {
        AmsError err = execute_gcode(
            fmt::format("AFC_SET_REMEMBER_SPOOL LANE={} REMEMBER_SPOOL={}", lane, keep ? 1 : 0));
        if (!err) {
            return err;
        }
    }
    return AmsErrorHelper::success();
}

void AmsBackendAfc::forget_lane_spool_locked(int slot_index, const std::string& lane_name) {
    // AFC cleared the lane at its eject, so every record of the spool goes, whoever stated it.
    spdlog::info("[AMS AFC] Lane {} (slot {}): remember_spool off, forgetting the ejected spool",
                 lane_name, slot_index);
    note_local_link_dropped_locked(slot_index);
    helix::ams::clear_persisted_override(override_store_.get(), overrides_, slot_index,
                                         backend_log_tag());
    helix::ams::reset_lane_to_machine_readings(lane_id(slot_index));
}

// Recovery Operations

void AmsBackendAfc::clear_slot_override(int slot_index) {
    // The edit that cleared the lane emptied AFC's fields one by one: an empty SET_SPOOL_ID clears
    // them only with Spoolman and a lane that does not remember its spool.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        helix::printer::SlotEntry* entry = slots_.get_mut(slot_index);
        clear_override_locked(slot_index, entry ? &entry->info : nullptr);
    }
    emit_event(kEventSlotChanged, std::to_string(slot_index));
}

// Configuration Operations

namespace {

/// AFC's Spoolman fetch writes the material, color and weight, and may differ from what the edit
/// states: a more precise type, or a weight Spoolman never got. Those three leave @p lane's pending
/// edit.
void release_fetched_fields(helix::ams::LaneId lane) {
    const auto pending = helix::ams::lane_sources(lane).pending;
    if (!pending.has_value()) {
        return;
    }
    helix::ams::Observation fetched(helix::ams::ObservationSource::Firmware);
    fetched.material = pending->material;
    fetched.color_rgb = pending->color_rgb;
    fetched.remaining_weight_g = pending->remaining_weight_g;
    if (fetched.material || fetched.color_rgb || fetched.remaining_weight_g) {
        helix::ams::echo_pending(lane, fetched);
    }
}

/// An edit that keeps its spool but names a different record of it. Only a fetch brings AFC that,
/// with the temperatures and density. Not by material: SET_MATERIAL stores the slicer's spelling.
bool spool_record_moved(const SlotInfo& before, const SlotInfo& after) {
    return after.spoolman_filament_id != before.spoolman_filament_id ||
           after.brand != before.brand || after.spool_name != before.spool_name;
}

/// The weight SET_WEIGHT stores for @p grams: whole grams, a half to even.
float set_weight_grams(float grams) {
    return std::nearbyint(grams);
}

/// SET_WEIGHT for a lane, in whole grams. The edit path and a weight persist
/// both send it, so they share one spelling.
std::string set_weight_command(const std::string& lane_name, float remaining_weight_g) {
    return fmt::format("SET_WEIGHT LANE={} WEIGHT={:.0f}", lane_name,
                       set_weight_grams(remaining_weight_g));
}

/// The OrcaSlicer preset id AFC carries for @p info: the spool's own, else the catalog product's. A
/// Generic preset says no more than the material, so it is empty.
std::string afc_filament_id(const SlotInfo& info) {
    const auto orca = helix::ams::orca_filament_id_for(
        helix::ams::user_override_from_slot_info(info, info.material, nullptr));
    return orca.generic ? std::string() : orca.id;
}

/// AFC_SET_SPOOL_TEMP where a stated temperature changed, or always with @p resend (AFC has just
/// wiped them): the stated ones, or both zeroed where none is and the lane had some.
std::optional<std::string> spool_temp_command(const std::string& lane_name, const SlotInfo& before,
                                              const SlotInfo& after, bool resend) {
    const int extruder = after.nozzle_print_temp();
    const int bed = std::max(after.bed_temp, 0);
    const bool changed = resend || extruder != before.nozzle_print_temp() || bed != before.bed_temp;
    if (!changed) {
        return std::nullopt;
    }
    std::string gcode = "AFC_SET_SPOOL_TEMP LANE=" + lane_name;
    // An edit that states none takes the lane's away: AFC reads 0 as unset.
    if (extruder <= 0 && bed <= 0) {
        if (before.nozzle_print_temp() <= 0 && before.bed_temp <= 0) {
            return std::nullopt;
        }
        return gcode + " EXTRUDER_TEMP=0 BED_TEMP=0";
    }
    if (extruder > 0) {
        gcode += " EXTRUDER_TEMP=" + std::to_string(extruder);
    }
    if (bed > 0) {
        gcode += " BED_TEMP=" + std::to_string(bed);
    }
    return gcode;
}

} // namespace

std::string AmsBackendAfc::link_spool_refusal_locked() const {
    return afc_spoolman_configured_ == false
               ? lv_tr("AFC has no Spoolman. Set it up in Moonraker, then restart Klipper")
               : "";
}

std::string AmsBackendAfc::link_spool_refusal() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return link_spool_refusal_locked();
}

bool AmsBackendAfc::edit_fetches_spool(const SlotInfo& before, const SlotInfo& edited) {
    return edited.spoolman_id > 0 &&
           (edited.spoolman_id != before.spoolman_id || spool_record_moved(before, edited));
}

helix::ams::EditPlan AmsBackendAfc::plan_edit_locked(int slot_index, const SlotInfo& before,
                                                     const SlotInfo& edited) const {
    helix::ams::EditPlan plan;
    // Without Spoolman, AFC drops SET_SPOOL_ID and answers OK, so the link would only time out.
    if (const std::string refusal = link_spool_refusal_locked();
        !refusal.empty() && edited.spoolman_id > 0 && edited.spoolman_id != before.spoolman_id) {
        plan.refusal =
            AmsError(AmsResult::COMMAND_FAILED,
                     "AFC has no Spoolman configured; SET_SPOOL_ID would be ignored", refusal, "");
        return plan;
    }

    const std::string lane = slots_.name_of(slot_index);
    const auto send = [&plan](const std::string& command) {
        plan.command += (plan.command.empty() ? "" : "\n") + command;
    };
    // SET_SPOOL_ID with an id has AFC take the spool's fields from Spoolman, on some versions
    // after anything sent here: AFC is then their one writer. An empty id wipes the lane's
    // fields, so whatever the edit keeps of them goes out again behind it.
    const bool fetch_spool = edit_fetches_spool(before, edited);
    const bool unlinked = edited.spoolman_id <= 0;
    const bool unlinking = unlinked && before.spoolman_id > 0;

    // HelixScreen's record keeps what AFC has no field for, and what its clear_values() drops
    // on an eject. SET_FILAMENT_INFO stores vendor and name both or, with one it cannot carry,
    // neither.
    const std::string& name = edited.firmware_filament_name();
    const bool info_sendable =
        unlinked && has_filament_info_command_ &&
        (edited.brand.empty() || IMoonrakerAPI::is_safe_text_param(edited.brand)) &&
        (name.empty() || IMoonrakerAPI::is_safe_text_param(name));
    if (info_sendable) {
        plan.recorded = edited;
        plan.recorded->brand.clear();
        plan.recorded->spool_name.clear();
    }
    if (lane.empty()) {
        return plan;
    }

    // First: either form of it rewrites the fields the other commands set.
    if (fetch_spool) {
        send(fmt::format("SET_SPOOL_ID LANE={} SPOOL_ID={}", lane, edited.spoolman_id));
    } else if (unlinking) {
        send(fmt::format("SET_SPOOL_ID LANE={} SPOOL_ID=", lane));
    }

    if (!fetch_spool) {
        // A field AFC holds as the edit states it, with no write of ours on its way, is not
        // sent again.
        const auto held = ams::lane_sources(lane_id(slot_index)).firmware;
        const bool keeps_fields = !unlinking;
        const uint32_t color = edited.color_rgb & 0xFFFFFF;
        const bool color_held = keeps_fields && held && held->color_rgb &&
                                *held->color_rgb == color && (before.color_rgb & 0xFFFFFF) == color;
        if (ams::is_declarable_color(edited.color_rgb)) {
            if (!color_held) {
                send(fmt::format("SET_COLOR LANE={} COLOR={:06X}", lane, color));
            }
        } else if (ams::is_declarable_color(before.color_rgb)) {
            send(fmt::format("SET_COLOR LANE={} COLOR=", lane)); // AFC stores a bare '#'
        }

        // AFC copies the material into lane_data, where the slicer matches it word for word. A
        // linked spool's is the type the slicer knows ("ABS" for "ABS+"), as Spoolman records
        // it; an unlinked lane has no other store for the precise one.
        const bool material_sendable = IMoonrakerAPI::is_safe_material_param(edited.material);
        const std::string material = !unlinked && material_sendable
                                         ? filament::slicer_material(edited.material)
                                         : edited.material;
        const bool material_held = keeps_fields && held && held->material &&
                                   *held->material == material &&
                                   before.material == edited.material;
        if (material.empty()) {
            if (!before.material.empty()) {
                send(fmt::format("SET_MATERIAL LANE={} MATERIAL=", lane));
            }
        } else if (!material_held && material_sendable) {
            send(fmt::format("SET_MATERIAL LANE={} MATERIAL={}", lane,
                             IMoonrakerAPI::gcode_param_value(material)));
        } else if (!material_held) {
            spdlog::warn("[AMS AFC] Not sending a material with unsafe characters: {}",
                         edited.material);
            plan.left_out =
                AmsErrorHelper::material_not_sendable(edited.material, /*rest_saved=*/true);
        }

        // AFC meters the weight down while it prints, so only one the edit moved goes out.
        const float grams = edited.remaining_weight_g;
        if (grams > 0 && !(keeps_fields && before.remaining_weight_g == grams)) {
            send(set_weight_command(lane, grams));
            if (set_weight_grams(grams) != grams) {
                plan.stored = edited;
                plan.stored->remaining_weight_g = set_weight_grams(grams);
            }
        } else if (grams <= 0 && edited.material.empty() && before.remaining_weight_g > 0) {
            send(set_weight_command(lane, 0.0f)); // beside no material it reads as unknown
        }
    }

    // A linked lane takes its temperatures, vendor and name from Spoolman.
    if (unlinked && has_spool_temp_command_) {
        if (const auto temps = spool_temp_command(lane, before, edited, unlinking)) {
            send(*temps);
        }
    }
    // A vendor or name still in the record has never reached AFC, so it goes out once before
    // the record lets go of it.
    const auto prior = overrides_.find(slot_index);
    const bool record_holds_info = prior != overrides_.end() && (!prior->second.brand.empty() ||
                                                                 !prior->second.spool_name.empty());
    if (info_sendable && (unlinking || record_holds_info || edited.brand != before.brand ||
                          name != before.firmware_filament_name())) {
        const auto quoted = [](const std::string& v) {
            return v.empty() ? std::string() : IMoonrakerAPI::quoted_gcode_param_value(v);
        };
        send(fmt::format("SET_FILAMENT_INFO LANE={} VENDOR={} NAME={}", lane, quoted(edited.brand),
                         quoted(name)));
    }

    // Only an id the edit changed, or one AFC just wiped. An empty id clears the field.
    if (has_filament_id_command_) {
        const std::string id = afc_filament_id(edited);
        const bool wiped = fetch_spool || unlinking;
        if (id != afc_filament_id(before) || (wiped && !id.empty())) {
            if (id.empty() || IMoonrakerAPI::is_safe_gcode_param(id)) {
                send(fmt::format("SET_FILAMENT_ID LANE={} FILAMENT_ID={}", lane, id));
            } else {
                spdlog::warn("[AMS AFC] Not sending an unsafe filament id: {}", id);
            }
        }
    }

    if (edited.mapped_tool != before.mapped_tool && edited.mapped_tool >= 0 &&
        !firmware_maps_tools_per_print_.load(std::memory_order_relaxed) &&
        !afc_multiple_tool_mapping_) {
        send(fmt::format("SET_MAP LANE={} MAP=T{}", lane, edited.mapped_tool));
    }
    return plan;
}

std::function<void()> AmsBackendAfc::on_edit_started_locked(int slot_index, const SlotInfo& before,
                                                            const SlotInfo& edited) {
    if (edit_fetches_spool(before, edited)) {
        release_fetched_fields(lane_id(slot_index)); // the lane shows what AFC takes from Spoolman
    }
    const int tool = edited.mapped_tool;
    if (tool < 0 || tool == before.mapped_tool) {
        return {};
    }
    const int was = before.mapped_tool;
    const int displaced = slots_.slot_for_tool(tool);
    slots_.set_tool_mapping(slot_index, tool);
    return [this, slot_index, was, displaced, tool] {
        std::lock_guard<std::mutex> lock(mutex_);
        if (was >= 0) {
            slots_.set_tool_mapping(slot_index, was);
        }
        if (displaced >= 0 && displaced != slot_index) {
            slots_.set_tool_mapping(displaced, tool);
        }
    };
}

#if HELIX_HAS_AMS_DEVICE_EXTRAS
const char* AmsBackendAfc::next_spool_refusal() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (system_info_.spoolman_url.empty()) {
        return TR_NOOP("AFC has no Spoolman. Set it up in Moonraker, then restart Klipper");
    }
    return nullptr;
}

AmsError AmsBackendAfc::assign_next_spool(int spool_id) {
    if (spool_id < 0) {
        return AmsErrorHelper::not_supported("Spool id " + std::to_string(spool_id));
    }
    if (spool_id == 0) {
        return execute_gcode("SET_NEXT_SPOOL_ID");
    }
    if (const char* refusal = next_spool_refusal()) {
        return AmsErrorHelper::not_supported(refusal);
    }
    return execute_gcode(fmt::format("SET_NEXT_SPOOL_ID SPOOL_ID={}", spool_id));
}
#endif // HELIX_HAS_AMS_DEVICE_EXTRAS

void AmsBackendAfc::persist_slot_weight(int slot_index, float remaining_weight_g,
                                        float total_weight_g) {
    std::string lane_name;
    AmsSubscriptionBackend::persist_slot_weight(slot_index, remaining_weight_g, total_weight_g);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lane_name = slots_.name_of(slot_index);
    }
    // AFC keeps a lane's weight itself, and SET_WEIGHT is the one SET_* command
    // a meter has anything to say to.
    if (!lane_name.empty() && remaining_weight_g > 0) {
        execute_gcode(set_weight_command(lane_name, remaining_weight_g));
    }
}

AmsError AmsBackendAfc::can_set_tool_mapping(int tool_number, int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return can_set_tool_mapping_locked(tool_number, slot_index);
}

bool AmsBackendAfc::tool_registered_locked(int tool_number) const {
    if (tool_number < 0) {
        return false;
    }
    if (afc_tool_cmds_.empty()) {
        // AFC registers a T<n> for every tool in every lane's map, and the
        // default map gives the lanes T0 up to one less than the lane count.
        return tool_number < slots_.slot_count() || lane_carrying_tool_locked(tool_number) >= 0;
    }
    // HEAD_LABEL_OK: matches a lane's own T<n> macro against AFC's registered commands
    const std::string cmd = "T" + std::to_string(tool_number);
    return std::any_of(afc_tool_cmds_.begin(), afc_tool_cmds_.end(), [&cmd](const std::string& c) {
        return c.size() == cmd.size() &&
               std::equal(c.begin(), c.end(), cmd.begin(), [](char a, char b) {
                   return std::toupper(static_cast<unsigned char>(a)) == b;
               });
    });
}

int AmsBackendAfc::lane_carrying_tool_locked(int tool_number) const {
    for (int i = 0; tool_number >= 0 && i < slots_.slot_count(); ++i) {
        const auto* entry = slots_.get(i);
        if (entry && entry->info.mapped_tool == tool_number) {
            return i;
        }
    }
    for (const auto& [lane_name, tools] : lane_map_tools_) {
        if (std::find(tools.begin(), tools.end(), tool_number) != tools.end()) {
            return slots_.index_of(lane_name);
        }
    }
    return -1;
}

AmsError AmsBackendAfc::can_set_tool_mapping_locked(int tool_number, int slot_index) const {
    if (firmware_maps_tools_per_print_.load(std::memory_order_relaxed)) {
        return AmsErrorHelper::not_supported("The firmware maps tools per print");
    }
    // AFC_REMOVE_MAPPING would move a tool cleanly but deletes its T macro from
    // Klipper, so the tool is never moved on the user's behalf.
    if (afc_multiple_tool_mapping_) {
        return AmsError(AmsResult::NOT_SUPPORTED,
                        "AFC multiple tool mapping is on: SET_MAP adds the tool to the lane "
                        "without moving the lane's own",
                        lv_tr("Multiple tool mapping is on in AFC, so tools are assigned there"),
                        lv_tr("Use AFC's mapping commands to add or move a tool"), slot_index);
    }
    if (!tool_registered_locked(tool_number)) {
        return AmsErrorHelper::tool_out_of_range(tool_number);
    }
    return validate_slot_index_locked(slot_index);
}

AmsError AmsBackendAfc::set_tool_mapping_impl(int tool_number, int slot_index) {
    std::string lane_name; // Declare outside lock for use after release
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (auto err = can_set_tool_mapping_locked(tool_number, slot_index); !err.success()) {
            return err;
        }

        // AFC's SET_MAP swaps the two lanes' tools.
        const int giving_lane = lane_carrying_tool_locked(tool_number);
        const int displaced_tool = slots_.tool_for_slot(slot_index);
        slots_.set_tool_mapping(slot_index, tool_number);
        if (giving_lane >= 0 && giving_lane != slot_index && displaced_tool >= 0 &&
            displaced_tool != tool_number) {
            slots_.set_tool_mapping(giving_lane, displaced_tool);
        }

        lane_name = slots_.name_of(slot_index);
    }

    // AFC may use a G-code command to set tool mapping
    // This varies by AFC version/configuration
    if (!lane_name.empty()) {
        std::string cmd = fmt::format("SET_MAP LANE={} MAP=T{}", lane_name, tool_number);
        spdlog::info("[AMS AFC] Mapping T{} to lane {} (slot {})", tool_number, lane_name,
                     slot_index);
        return execute_gcode(cmd);
    }

    return AmsErrorHelper::success();
}

#if HELIX_HAS_TOOL_MAP_EDITOR
AmsError AmsBackendAfc::apply_tool_mapping_batch(const std::vector<int>& target) {
    int lanes = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lanes = slots_.slot_count();
    }
    for (int lane = 0; lane < lanes; ++lane) {
        const auto wanted = std::find(target.begin(), target.end(), lane);
        if (wanted == target.end()) {
            continue;
        }
        const int tool = static_cast<int>(wanted - target.begin());
        int holder = -1;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            holder = slots_.tool_for_slot(lane);
        }
        if (holder == tool) {
            continue;
        }
        AmsError result = set_tool_mapping_impl(tool, lane);
        if (!result.success()) {
            return result;
        }
    }
    return AmsErrorHelper::success();
}
#endif // HELIX_HAS_TOOL_MAP_EDITOR

// Endless Spool Operations

helix::printer::EndlessSpoolCapabilities AmsBackendAfc::get_endless_spool_capabilities() const {
    // A lane names a runout lane or does not, one SET_RUNOUT each, so there is no switch for the
    // whole and the feature is on where it exists.
    return {.availability = helix::printer::EndlessSpoolAvailability::Available,
            .enabled = helix::printer::EndlessSpoolEnabled::On,
            .editability = helix::printer::EndlessSpoolEditability::PerSlot};
}

// Tool Mapping Operations

std::vector<int> AmsBackendAfc::get_tool_mapping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tool_mapping_unlocked();
}

int AmsBackendAfc::lowest_tool_on_extruder_unlocked(const std::string& ext_name) const {
    const std::string klipper_name = klipper_extruder_name_unlocked(ext_name);
    const std::vector<int> mapping = tool_mapping_unlocked();
    for (size_t tool = 0; tool < mapping.size(); ++tool) {
        const helix::printer::SlotEntry* entry = slots_.get(mapping[tool]);
        if (entry != nullptr && !entry->info.extruder_name.empty() &&
            entry->info.extruder_name == klipper_name) {
            return static_cast<int>(tool);
        }
    }
    return -1;
}

std::vector<int> AmsBackendAfc::tool_mapping_unlocked() const {
    std::vector<int> mapping = slots_.build_system_info().tool_to_slot_map;
    // The extras of a multi-tool lane run that lane too.
    for (const auto& [lane_name, tools] : lane_map_tools_) {
        const int slot = slots_.index_of(lane_name);
        if (slot < 0) {
            continue;
        }
        for (const int tool : tools) {
            if (tool < 0) {
                continue;
            }
            if (static_cast<size_t>(tool) >= mapping.size()) {
                mapping.resize(static_cast<size_t>(tool) + 1, -1);
            }
            if (mapping[static_cast<size_t>(tool)] < 0) {
                mapping[static_cast<size_t>(tool)] = slot;
            }
        }
    }
    return mapping;
}

uint64_t AmsBackendAfc::firmware_tool_mapping_generation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slots_.firmware_mapping_generation();
}

helix::printer::EndlessSpoolConfig AmsBackendAfc::get_endless_spool_config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return helix::printer::endless_spool_config_from_edges(slots_.backup_edges());
}

AmsError AmsBackendAfc::apply_endless_spool_backup(int slot_index, int backup_slot) {
    std::string lane_name;
    std::string backup_lane_name;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A registry behind the slot count gives an empty name, which the check below refuses.
        lane_name = slots_.name_of(slot_index);
        if (backup_slot >= 0) {
            backup_lane_name = slots_.name_of(backup_slot);
        }
    }

    // Validate lane names to prevent command injection. Empty counts as unsafe:
    // `SET_RUNOUT LANE=` is a malformed command, not a no-op.
    if (lane_name.empty() || !IMoonrakerAPI::is_safe_gcode_param(lane_name)) {
        spdlog::warn("[AMS AFC] Unsafe lane name characters in endless spool config");
        return AmsError(AmsResult::MAPPING_ERROR, "Invalid lane name",
                        lv_tr("Lane name contains invalid characters"),
                        lv_tr("Check AFC configuration"));
    }
    if (backup_slot >= 0 &&
        (backup_lane_name.empty() || !IMoonrakerAPI::is_safe_gcode_param(backup_lane_name))) {
        spdlog::warn("[AMS AFC] Unsafe backup lane name characters");
        return AmsError(AmsResult::MAPPING_ERROR, "Invalid backup lane name",
                        lv_tr("Backup lane name contains invalid characters"),
                        lv_tr("Check AFC configuration"));
    }

    // Build and send G-code command
    // AFC uses: SET_RUNOUT LANE=<name> RUNOUT=<name|NONE>
    std::string gcode;
    if (backup_slot >= 0) {
        gcode = fmt::format("SET_RUNOUT LANE={} RUNOUT={}", lane_name, backup_lane_name);
        spdlog::info("[AMS AFC] Setting endless spool backup: {} -> {}", lane_name,
                     backup_lane_name);
    } else {
        gcode = fmt::format("SET_RUNOUT LANE={} RUNOUT=NONE", lane_name);
        spdlog::info("[AMS AFC] Disabling endless spool backup for {}", lane_name);
    }

    AmsError result = execute_gcode(gcode);
    if (!result.success()) {
        // Leave the registry alone: the printer did not take the change, and a
        // desynced mirror would render an arrow the hardware will not honour.
        return result;
    }
    // Optimistic mirror so the arrows and the dropdown update before the next
    // AFC status frame lands; that frame is authoritative and will overwrite it.
    std::lock_guard<std::mutex> lock(mutex_);
    slots_.set_backup(slot_index, backup_slot);
    return result;
}

AmsError AmsBackendAfc::reset_tool_mappings() {
    spdlog::info("[AMS AFC] Resetting tool mappings");

    // RUNOUT=no keeps the endless-spool lanes. The macro has one name on each generation, and the
    // wrong one is an unknown command (#832).
    const char* macro = afc_reset_mapping_renamed_ ? "AFC_RESET_MAPPING" : "RESET_AFC_MAPPING";
    AmsError result = execute_gcode(fmt::format("{} RUNOUT=no", macro));

    // Tool mapping will be refreshed from next status update
    return result;
}

} // namespace helix
