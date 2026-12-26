// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_IFS

#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_ad5x_ifs_internal.h"
#include "app_globals.h"
#include "core/run_after.h"
#include "core/temperature_units.h"
#include "core/update_queue.h"
#include "firmware_lane_writer.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "lane_apply.h"
#include "lane_translation.h"
#include "notice.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "temperature_rules.h"
#include "translation_loader.h"
#include "zmod_color_status.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <lvgl.h>

namespace helix {

using json = nlohmann::json;

using ams_backend_ad5x_ifs_detail::ifs_units;

void AmsBackendAd5xIfs::handle_status(const json& status) {
    // First, so the frame's slot readings meet the store this answer opens.
    apply_lane_writer_status(status);

    // The parse reads the frame's plugin rows under the prefix already known.
    std::string known_prefix;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        known_prefix = var_prefix_;
    }
    const ad5x::StatusFrame frame = ad5x::parse_status_frame(status, known_prefix);
    const ad5x::SensorFrame& sensors = frame.sensors;

    std::unique_lock<std::mutex> lock(mutex_);

    bool state_changed = false;
    bool sensor_changed = false;
    const AmsAction action_before = system_info_.action;
    const std::string detail_before = system_info_.operation_detail;
    const bool indeterminate_before = system_info_.operation_indeterminate;

    if (apply_firmware_identities_locked(status)) {
        state_changed = true;
    }

    if (frame.save_variables) {
        apply_save_variables_locked(*frame.save_variables);
        settle_bypass_pending_locked();
        // A frame out of direct feed with no write of ours pending: the user
        // left it in Z-Mod's own menu, so a record from before is stale.
        if (!bypass_pending_ && zmod_direct_feed_applies_locked() &&
            !zmod_direct_feed::feeds_direct(frame.save_variables->zmod_feed)) {
            lifetime_.defer("AmsBackendAd5xIfs::drop_stale_direct_feed_record", [this]() {
                {
                    std::lock_guard<std::mutex> relock(mutex_);
                    if (bypass_pending_ || !zmod_feed_ ||
                        zmod_direct_feed::feeds_direct(*zmod_feed_)) {
                        return;
                    }
                }
                if (direct_feed_store_->load()) {
                    spdlog::info("{} Direct feed was left outside HelixScreen; dropping the "
                                 "saved settings",
                                 backend_log_tag());
                    direct_feed_store_->clear();
                }
            });
        }
        state_changed = true;
    }

    if (frame.ifs_vars_macro && apply_ifs_vars_macro_locked(*frame.ifs_vars_macro)) {
        state_changed = true;
    }

    if (frame.ifs_tool_map && apply_ifs_tool_map_locked(*frame.ifs_tool_map)) {
        state_changed = true;
    }

    for (int port = 1; port <= kDefaultPorts; ++port) {
        if (const auto detected = sensors.port_detected[static_cast<size_t>(port - 1)]) {
            parse_port_sensor(port, *detected);
            state_changed = true;
            sensor_changed = true;
        }
    }

    // The spool may have been swapped: read its color and type again.
    if (sensor_changed && !has_ifs_vars_) {
        lock.unlock();
        schedule_json_reread();
        lock.lock();
    }

    // Counted as the toolhead's, though it sits behind the hub.
    if (sensors.motion_detected) {
        bool detected = *sensors.motion_detected;
        bool was = head_filament_;
        parse_head_sensor(detected);
        // Filament still moves, so this is progress in any step (#1065).
        if (job_.running() && detected) {
            note_phase_progress_locked();
        }
        if (job_.running() && was != detected) {
            on_head_transition_locked(detected);
        }
        detect_load_unload_completion(detected);
        state_changed = true;
    }

    if (sensors.head_detected) {
        bool detected = *sensors.head_detected;
        bool was = head_filament_;
        parse_head_sensor(detected);
        // The runout check needs the reading before this one.
        note_head_switch_reading_locked(detected);
        head_switch_seen_ = true;
        head_switch_present_ = detected;
        if (job_.running() && was != detected) {
            on_head_transition_locked(detected);
        }
        detect_load_unload_completion(detected);
        state_changed = true;
    }

    if (sensors.has_extruder) {
        if (sensors.extruder_target) {
            last_extruder_target_deci_ = helix::units::to_decidegrees(*sensors.extruder_target);
        }
        if (sensors.extruder_temperature) {
            last_extruder_temp_deci_ = helix::units::to_decidegrees(*sensors.extruder_temperature);
        }
        if (job_.running()) {
            on_extruder_temp_locked(last_extruder_temp_deci_, last_extruder_target_deci_);
        }
    }

    if (state_changed) {
        system_info_.current_tool = active_tool_;
        system_info_.filament_loaded = head_filament_;

        recompute_current_slot_locked();

        for (int i = 0; i < port_count(); ++i) {
            update_slot_from_state(i);
        }
    }

    apply_zmod_change_macro_locked(status);
    show_action_locked();
    // After the action is settled: a runout needs an idle system.
    (void)evaluate_runout_locked();
    const bool action_changed = system_info_.action != action_before ||
                                system_info_.operation_detail != detail_before ||
                                system_info_.operation_indeterminate != indeterminate_before;

    // Sent below, with mutex_ released.
    const bool repair_staged = ifs_vars_repair_staged_;
    ifs_vars_repair_staged_ = false;

    lock.unlock();

    if (repair_staged) {
        dispatch_ifs_vars_repair();
    }

    // FFMInfo.channel is in the file alone, so its reads go on (#1344).
    apply_zmod_status_objects(status);

    apply_ifs_module_objects(status);

    if (state_changed || action_changed) {
        emit_event(EVENT_STATE_CHANGED);
    }

    // Z-Mod's own dialog changes the file without a word in the console, so it is polled and
    // GET_ZCOLOR asked only when it changed: asking on a timer fills the console.
    // RAW_PRINT_STATE_OK: the pace follows what the board is doing; while the host is blocked it
    // feeds no motion yet.
    bool printing_now = false;
    if (get_printer_state().are_subjects_initialized()) {
        printing_now = get_printer_state().print_state().get_print_job_state() ==
                       helix::PrintJobState::PRINTING;
    }

    refresh_vendor_push();
    auto now = std::chrono::steady_clock::now();
    if (should_poll_json(printing_now, json_poll_was_printing_, now - last_json_poll_kick_,
                         vendor_push_.pushing())) {
        last_json_poll_kick_ = now;
        poll_adventurer_json();
    }
    json_poll_was_printing_ = printing_now;
}

void AmsBackendAd5xIfs::refresh_vendor_push() {
    const helix::PluginFeatureProbe probe =
        helix::current_plugin_feature(kVendorPushFeature, kVendorPushMinVersion);
    const uint64_t connection = client_ ? client_->connection_generation() : 0;
    if (vendor_push_.update(probe.state, probe.seq, connection)) {
        last_json_poll_kick_ = std::chrono::steady_clock::now();
        spdlog::debug("{} Adventurer5M.json pushed by the HelixPrint plugin; reading it once",
                      backend_log_tag());
        poll_adventurer_json();
    }
}

void AmsBackendAd5xIfs::on_vendor_state(const json& payload) {
    if (!vendor_push_.pushing() || ifs_module_live_.load()) {
        return;
    }
    const auto content = helix::json_util::read_field<std::string>(payload, "content");
    if (!content) {
        return;
    }
    apply_json_content(*content, "json_push");
}

bool AmsBackendAd5xIfs::should_poll_json(bool printing_now, bool was_printing,
                                         std::chrono::steady_clock::duration since_last,
                                         bool pushing) {
    if (pushing) {
        return since_last >= helix::kVendorPushBackstop;
    }
    // A print just ended: the firmware may have changed the file back.
    if (was_printing && !printing_now) {
        return true;
    }
    return since_last >= (printing_now ? kJsonPollPrinting : kJsonPollIdle);
}

void AmsBackendAd5xIfs::apply_save_variables_locked(const ad5x::SaveVariables& parsed) {
    // The rows need not all be in the first answer.
    if (parsed.prefix) {
        if (var_prefix_ != *parsed.prefix) {
            var_prefix_ = *parsed.prefix;
            spdlog::debug("{} Detected {} variable prefix", backend_log_tag(),
                          var_prefix_ == "bambufy" ? "bambufy" : "lessWaste");
        }
        if (!ifs_macro_confirmed_missing_) {
            has_ifs_vars_ = true;
        }
    }

    // With or without the plugin running (#904).
    if (parsed.custom_types) {
        size_t count = parsed.custom_types->size();
        {
            std::lock_guard<std::mutex> lock(custom_types_mutex_);
            custom_material_types_ = *parsed.custom_types;
        }
        if (count > 0) {
            spdlog::debug("{} Loaded {} bambufy_custom_types entries", backend_log_tag(), count);
        }
    }

    // Kept whatever the latch says: this frame can come before the one that sets it.
    module_at_hub_ = parsed.module_at_hub;
    module_loaded_ = parsed.module_loaded;
    zmod_feed_ = parsed.zmod_feed;

    // Its colors and types are not read: Z-Mod keeps its own, and the two drift apart. The rest
    // exists nowhere else, and only counts while the plugin's macro is there, since the rows
    // outlive the plugin.
    if (has_ifs_vars_) {
        // Two plugins' tables that disagree are both leftovers, so neither is used and nothing else
        // is read from them (#904).
        if (parsed.tools_conflict) {
            spdlog::warn("{} Both bambufy_tools and less_waste_tools present and disagree "
                         "— stale data from a deactivated plugin; falling back to default "
                         "1:1 tool mapping",
                         backend_log_tag());
            install_identity_tool_map_locked();
            return;
        }

        for (size_t i = 0; i < parsed.tools.size(); ++i) {
            if (parsed.tools[i]) {
                tool_map_[i] = *parsed.tools[i];
            }
        }

        // A short list is what a 4-entry push leaves behind, and the plugin stores it across
        // restarts (#1247).
        if (parsed.short_tool_list && !ifs_vars_repair_staged_) {
            spdlog::warn("{} {} carries {} entries; lessWaste expects {} "
                         "tool-indexed — staging _IFS_VARS repair (#1247)",
                         backend_log_tag(), parsed.short_tool_list->first,
                         parsed.short_tool_list->second, kToolMapSize);
            ifs_vars_repair_staged_ = true;
        }

        if (parsed.current_tool) {
            active_tool_ = *parsed.current_tool;
        }
        if (parsed.external) {
            external_mode_ = *parsed.external;
        }

        rebuild_slot_tool_mapping_locked();
    } else if (ifs_module_live_.load() && parsed.module_loaded) {
        // `ifs_loaded` moves only when a load or unload has completed, while active_channel also
        // follows a cold eject. Only on a live module: rows outlive a firmware change.
        const int loaded = *module_loaded_;
        if (loaded != seated_chan_) {
            spdlog::debug("{} module ifs_loaded={} (was Chan {}) — adopting as seated channel",
                          backend_log_tag(), loaded, seated_chan_);
            seated_chan_ = loaded;
        }
        active_tool_ = valid_port(loaded) ? loaded - 1 : -1;
        module_last_chan_ = loaded;
        sync_remembered_lane_to_module_locked();
    }

    for (int i = 0; i < port_count(); ++i) {
        update_slot_from_state(i);
    }
}

void AmsBackendAd5xIfs::rebuild_slot_tool_mapping_locked() {
    for (int i = 0; i < port_count(); ++i) {
        slots_.set_tool_mapping(i, find_first_tool_for_port(i + 1)); // port is 1-based
    }
}

void AmsBackendAd5xIfs::install_identity_tool_map_locked() {
    // A tool left on a lane past T3 would still show.
    tool_map_.fill(kUnmappedPort);
    for (int t = 0; t < port_count(); ++t) {
        tool_map_[static_cast<size_t>(t)] = t + 1;
    }
    rebuild_slot_tool_mapping_locked();
    for (int i = 0; i < port_count(); ++i) {
        update_slot_from_state(i);
    }
}

void AmsBackendAd5xIfs::apply_ifs_vars_macro_absent_locked() {
    if (!ifs_macro_confirmed_missing_ || has_ifs_vars_) {
        spdlog::warn("{} _IFS_VARS macro no longer present (post FIRMWARE_RESTART) — "
                     "disabling _IFS_VARS writes",
                     backend_log_tag());
    }
    ifs_macro_confirmed_missing_ = true;
    demote_ifs_vars_locked();
    ifs_backup_variable_.reset();
    system_info_.endless_spool_enabled = false;
}

void AmsBackendAd5xIfs::demote_ifs_vars_locked() {
    has_ifs_vars_ = false;

    // The module's table, where there is one, is live and stays. Without one, a live module still
    // routes one to one.
    if (ifs_module_live_.load() && !ifs_tool_map_live_) {
        install_identity_tool_map_locked();
    }
}

bool AmsBackendAd5xIfs::apply_ifs_tool_map_locked(const ad5x::ToolMap& parsed) {
    if (!ifs_tool_map_live_) {
        ifs_tool_map_live_ = true;
        if (has_ifs_vars_) {
            // The module's table wins: it is live, and the plugin's rows outlive a firmware change.
            spdlog::info("{} printer.ifs tool_map is live and takes precedence over the "
                         "_IFS_VARS tool mapping (both signals present) — IFS_MAP_TOOL "
                         "remapping available",
                         backend_log_tag());
        } else {
            spdlog::info("{} printer.ifs tool_map is live — IFS_MAP_TOOL remapping available",
                         backend_log_tag());
        }
    }

    bool changed = false;
    for (size_t t = 0; t < kToolMapSize; ++t) {
        if (tool_map_[t] != parsed[t]) {
            tool_map_[t] = parsed[t];
            changed = true;
        }
    }
    if (!changed) {
        return false;
    }

    rebuild_slot_tool_mapping_locked();
    for (int i = 0; i < port_count(); ++i) {
        update_slot_from_state(i);
    }
    return true;
}

std::optional<bool> AmsBackendAd5xIfs::slot_insert_presence(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!valid_slot(slot_index) || !ifs_answering() ||
        !(ifs_status_ports_seen_.load() || has_per_port_sensors_))
        return std::nullopt;
    const auto idx = static_cast<size_t>(slot_index);
    return port_presence_[idx] || eject_hold_[idx] != EjectHold::None;
}

InsertIdentity AmsBackendAd5xIfs::slot_insert_identity(int slot_index) const {
    (void)slot_index;
    return InsertIdentity::NotRead;
}

void AmsBackendAd5xIfs::parse_port_sensor(int port_1based, bool detected) {
    int slot = port_1based - 1;
    if (valid_slot(slot) && !eject_holds_reading_locked(static_cast<size_t>(slot), detected)) {
        bool was_first = !has_per_port_sensors_;
        const bool was_present = port_presence_[static_cast<size_t>(slot)];
        bool changed = was_present != detected;
        has_per_port_sensors_ = true;
        port_presence_[static_cast<size_t>(slot)] = detected;
        if (was_first || changed) {
            spdlog::debug("{} Port {} sensor: {} (per_port_sensors=true{})", backend_log_tag(),
                          port_1based, detected ? "present" : "empty",
                          was_first ? ", first detection" : "");
        }
        note_presence_transition_locked(slot, was_present, detected);
    }
}

void AmsBackendAd5xIfs::note_presence_transition_locked(int slot_index, bool was_present,
                                                        bool now_present, bool sensor_edge) {
    const auto idx = static_cast<size_t>(slot_index);
    if (std::exchange(eject_hold_[idx], EjectHold::None) != EjectHold::None && now_present) {
        presence_observed_[idx] = true;
        if (sensor_edge) {
            helix::ui::queue_update("Ad5xIfsBackend::eject_still_present", [slot_index] {
                publish_notice({NoticeSeverity::WARNING,
                                fmt::format(lv_tr("Filament is still in {}. Pull it out by hand."),
                                            helix::ui::active_lane_label(slot_index)),
                                10000});
            });
        }
        return;
    }
    if (!presence_observed_[idx]) {
        presence_observed_[idx] = true;
        return;
    }
    if (was_present == now_present) {
        return;
    }
    if (!was_present && now_present && sensor_edge) {
        // The IFS reads nothing off a spool, so the user is asked (docs/specs/filament_slots.md
        // §6).
        offer_same_spool(slot_index, {});
    }
}

void AmsBackendAd5xIfs::parse_head_sensor(bool detected) {
    if (head_filament_ != detected) {
        spdlog::debug("{} Head sensor: {}", backend_log_tag(),
                      detected ? "filament detected" : "no filament");
    }
    head_filament_ = detected;
}

bool AmsBackendAd5xIfs::head_empty_for_unload_routing_locked() const {
    if (head_switch_seen_) {
        return !head_switch_present_;
    }
    return !head_filament_;
}

bool AmsBackendAd5xIfs::load_unloads_toolhead_now() const {
    // An uncertain head reads as loaded, which keeps a paused load refused.
    std::lock_guard<std::mutex> lock(mutex_);
    return !head_empty_for_unload_routing_locked();
}

SlotStatus AmsBackendAd5xIfs::slot_status_locked(int slot_index) const {
    // The seated lane needs no reading of its own port: a runout drops that while the lane's
    // filament is still in the toolhead (#995), and native ZMOD publishes no port sensor.
    // head_filament_ is also what system_info_.filament_loaded says, so the two agree.
    const bool active = system_info_.current_slot == slot_index;
    if (active && head_filament_) {
        return SlotStatus::LOADED;
    }
    // The head switch is on the printer's own board and stays live; the port reading comes over
    // the IFS link and does not.
    if (!ifs_answering()) {
        return active && head_reads_loaded_locked() ? SlotStatus::LOADED : SlotStatus::UNKNOWN;
    }
    return port_presence_[static_cast<size_t>(slot_index)] ? SlotStatus::AVAILABLE
                                                           : SlotStatus::EMPTY;
}

void AmsBackendAd5xIfs::update_slot_from_state(int slot_index) {
    if (!valid_slot(slot_index))
        return;

    auto* entry = slots_.get_mut(slot_index);
    if (!entry)
        return;

    auto idx = static_cast<size_t>(slot_index);

    // The printer may send '#RGB', or nothing while no source has spoken for the lane yet. Only a
    // real reading changes the color. It is kept in observed_color because entry->info also takes
    // the record's values below.
    std::optional<uint32_t> observed_color;
    if (const auto reading = ams::read_lane_color(colors_[idx]);
        reading.kind == ams::ColorReadingKind::Observed) {
        observed_color = reading.rgb;
        entry->info.color_rgb = reading.rgb;
    }

    // Empty means no source has spoken yet, not a lane without a material.
    if (!materials_[idx].empty()) {
        entry->info.material = materials_[idx];
    }

    const bool ports_live = ifs_answering();

    SlotStatus prev_status = entry->info.status;
    entry->info.status = slot_status_locked(slot_index);

    if (entry->info.status != prev_status) {
        spdlog::debug("{} Slot {} status: {} → {} (port_presence={}, active={}, head={}, "
                      "per_port_sensors={}, color={}, material={})",
                      backend_log_tag(), slot_index, static_cast<int>(prev_status),
                      static_cast<int>(entry->info.status), port_presence_[idx],
                      system_info_.current_slot == slot_index, head_filament_,
                      has_per_port_sensors_, colors_[idx], materials_[idx]);
    }

    entry->info.mapped_tool = find_first_tool_for_port(slot_index + 1);

    // Before the detectors below move the baseline.
    drop_outgoing_temps_locked(slot_index, materials_[idx]);

    // Before the record is laid over the slot, since these compare one firmware reading with the
    // last.
    check_external_color_change(slot_index, observed_color, port_presence_[idx]);
    check_external_type_change(slot_index, materials_[idx], observed_color, port_presence_[idx]);

    // Only values this call read, never entry->info: that holds the user's edits too, which would
    // be filed as firmware readings.
    {
        helix::ams::Observation sensed(helix::ams::ObservationSource::Sensed);
        // A port no sensor has spoken for is unknown, not empty.
        if (ports_live && (ifs_status_ports_seen_.load() || has_per_port_sensors_)) {
            // The tail of a spool has cleared the port and still prints.
            sensed.present = port_presence_[idx] || entry->info.status == SlotStatus::LOADED;
        }
        helix::ams::ingest(lane_id(slot_index), sensed);

        // The file keeps these across an eject, so they never show presence.
        helix::ams::Observation cache(helix::ams::ObservationSource::Firmware);
        cache.color_rgb = observed_color;
        if (!materials_[idx].empty()) {
            cache.material = materials_[idx];
        }
        // Only what the firmware states is a reading. Text it could not take whole stays in our
        // record, and one that is that text with characters dropped shows the record's.
        if (const auto stated = firmware_identities_.find(slot_index);
            firmware_writes_lane_records_ == true && stated != firmware_identities_.end()) {
            const auto own_it = overrides_.find(slot_index);
            const helix::ams::FilamentSlotOverride* own =
                own_it != overrides_.end() ? &own_it->second : nullptr;
            const auto is_ours_sent = [own](const std::string& stated_text,
                                            std::string helix::ams::FilamentSlotOverride::*field) {
                return own != nullptr && own->*field != stated_text &&
                       helix::lane_writer::sendable_text(own->*field) == stated_text;
            };
            cache.spoolman_id = stated->second.spool_id;
            if (!stated->second.vendor.empty() &&
                !is_ours_sent(stated->second.vendor, &helix::ams::FilamentSlotOverride::brand)) {
                cache.brand = stated->second.vendor;
            }
            if (!stated->second.name.empty() &&
                !is_ours_sent(stated->second.name, &helix::ams::FilamentSlotOverride::spool_name)) {
                cache.spool_name = stated->second.name;
            }
            if (stated->second.bed_temp) {
                entry->info.bed_temp = *stated->second.bed_temp;
            }
        }
        helix::ams::ingest(lane_id(slot_index), cache);
    }

    // The struct persists across frames, so what a dropped record stated is cleared first.
    paint_lane_locked(slot_index, entry->info);
}

bool AmsBackendAd5xIfs::check_external_color_change(int slot_index,
                                                    std::optional<uint32_t> observed_color,
                                                    bool slot_has_filament) {
    // No reading: it must not replace a real color, or the next edit would go unseen.
    if (!observed_color.has_value())
        return false;
    const uint32_t color = *observed_color;

    auto it = last_firmware_color_.find(slot_index);
    if (it == last_firmware_color_.end()) {
        last_firmware_color_[slot_index] = color;
        spdlog::debug("{} Slot {} baseline color: #{:06X}", backend_log_tag(), slot_index, color);
        return false;
    }
    if (it->second == color)
        return false; // unchanged — no edit signal

    const uint32_t old_color = it->second;

    if (!slot_has_filament) {
        // The new color can come a frame before the port reads filament. The baseline waits, or the
        // inserted spool would keep the old color (#1065).
        spdlog::debug("{} Slot {} color reading #{:06X} while slot not present — "
                      "baseline held at #{:06X}, sync deferred to presence (#1065)",
                      backend_log_tag(), slot_index, color, old_color);
        return false;
    }
    // First, so a failed save is not tried again on every poll.
    it->second = color;

    // May be our own write coming back.
    spdlog::info("{} Slot {} firmware color changed #{:06X} -> #{:06X}, "
                 "syncing override + Moonraker DB lane_data",
                 backend_log_tag(), slot_index, old_color, color);

    sync_override_to_firmware_locked(slot_index, color,
                                     materials_[static_cast<size_t>(slot_index)]);
    return true;
}

bool AmsBackendAd5xIfs::check_external_type_change(int slot_index,
                                                   const std::string& observed_material,
                                                   std::optional<uint32_t> observed_color,
                                                   bool slot_has_filament) {
    // An empty type is a reading only on an empty lane whose color was read; otherwise nothing has
    // been read yet. An empty lane does get a baseline, so the type of its first spool counts as a
    // change (#981, #1065).
    if (observed_material.empty() && (slot_has_filament || !observed_color.has_value()))
        return false;

    auto it = last_firmware_material_.find(slot_index);
    if (it == last_firmware_material_.end()) {
        last_firmware_material_[slot_index] = observed_material;
        spdlog::debug("{} Slot {} baseline material: '{}'", backend_log_tag(), slot_index,
                      observed_material);
        return false;
    }
    if (it->second == observed_material)
        return false; // unchanged — no edit signal

    const std::string old_material = it->second;

    // An eject moves the baseline to empty. A type that comes a frame before the port reads
    // filament does not move it, or the new spool would keep the old type (#1065).
    if (!slot_has_filament || observed_material.empty()) {
        if (observed_material.empty())
            it->second = observed_material; // eject: baseline -> ""
        spdlog::debug("{} Slot {} firmware material '{}' -> '{}' "
                      "(slot empty / no material — {}, sync skipped)",
                      backend_log_tag(), slot_index, old_material, observed_material,
                      observed_material.empty() ? "baseline updated" : "baseline held (#1065)");
        return false;
    }
    it->second = observed_material; // present-lane real delta: advance + sync below

    // The record takes color and type together, so without a color this waits for the next reading.
    if (!observed_color.has_value()) {
        spdlog::debug("{} Slot {} firmware material changed {} -> {} but no color reading yet — "
                      "sync deferred",
                      backend_log_tag(), slot_index, old_material, observed_material);
        return false;
    }

    spdlog::info("{} Slot {} firmware material changed {} -> {}, syncing override "
                 "+ Moonraker DB lane_data",
                 backend_log_tag(), slot_index, old_material, observed_material);

    sync_override_to_firmware_locked(slot_index, *observed_color, observed_material);
    return true;
}

bool AmsBackendAd5xIfs::apply_ifs_vars_macro_locked(const ad5x::IfsVarsMacro& macro) {
    bool changed = false;

    // A number or a bool, by plugin.
    if (const auto parsed = macro.backup; parsed && parsed != ifs_backup_variable_) {
        ifs_backup_variable_ = parsed;
        // The bool cannot say unknown; ifs_backup_variable_ does.
        system_info_.endless_spool_enabled = *parsed;
        spdlog::info(
            "{} _IFS_VARS variable_backup = {} (automatic backup-spool switching on runout)",
            backend_log_tag(), *parsed ? "on" : "off");
        changed = true;
    }

    if (const auto parsed = macro.unlock_after_boot; parsed && parsed != ifs_unlock_after_boot_) {
        ifs_unlock_after_boot_ = parsed;
        spdlog::info("{} _IFS_VARS ifs_unlock_after_boot = {} (plugin's own post-boot "
                     "IFS-unlock workaround)",
                     backend_log_tag(), *parsed ? "on" : "off");
    }

    return changed;
}

bool AmsBackendAd5xIfs::apply_zmod_status_objects(const json& status) {
    ZColorSilentResult result;
    std::optional<int> ffm_channel;
    bool saw_object = false;

    if (const auto* it = json_util::find_object(status, "zmod_ifs")) {
        ad5x::read_ifs_status_object(*it, result);
        saw_object = true;
        // First: a reading that comes while the IFS is offline is dropped.
        if (result.ifs_available) {
            note_ifs_available(*result.ifs_available);
        }

        std::lock_guard<std::mutex> lock(mutex_);
        if (result.ifs_chan.has_value()) {
            zmod_last_chan_ = *result.ifs_chan;
        } else if (result.ifs_ports.has_value() && zmod_last_chan_.has_value()) {
            result.ifs_chan = *zmod_last_chan_;
        }
    }
    if (auto* it = helix::json_util::find_object(status, "zmod_color")) {
        ad5x::read_zmod_color_object(*it, result, ffm_channel);
        saw_object = true;
    }
    if (!saw_object) {
        return false;
    }

    if (!zmod_status_live_.exchange(true)) {
        spdlog::info("{} Native ZMOD IFS status objects are live — IFS state now arrives by "
                     "subscription instead of IFS_STATUS/GET_ZCOLOR polling",
                     backend_log_tag());
    }

    // State ticking alone, say. A port count alone leaves presence as it is.
    if (result.saw_valid_response || result.port_count) {
        apply_zcolor_result(result);
    }
    return true;
}

void AmsBackendAd5xIfs::note_ifs_available(bool available) {
    if (ifs_available_.exchange(available) == available) {
        return;
    }
    if (available) {
        spdlog::info("{} IFS answering again (zmod_ifs.available=true); lanes stay unknown until "
                     "a fresh port reading lands",
                     backend_log_tag());
    } else {
        ifs_ports_stale_.store(true);
        spdlog::warn("{} IFS not responding (zmod_ifs.available=false): lane presence unknown, "
                     "lane actions refused until it answers",
                     backend_log_tag());
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (int i = 0; i < port_count_.load(); ++i) {
            update_slot_from_state(i);
        }
    }
    emit_event(EVENT_STATE_CHANGED);
    if (available) {
        refresh_zmod_status_objects();
    }
}

void AmsBackendAd5xIfs::refresh_zmod_status_objects(int attempt) {
    if (!client_) {
        return;
    }
    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "printer.objects.query",
        json_util::objects_params(json_util::null_object({"zmod_ifs", "zmod_color"})),
        [this, token, attempt](const json& response) {
            json status = json::object();
            if (const json* found = json_util::find_path(response, "result", "status")) {
                status = *found;
            }
            token.defer("Ad5xIfsBackend::zmod_status_refresh", [this, status, attempt]() {
                apply_zmod_status_objects(status);
                retry_zmod_status_refresh(attempt, "the answer carried no port reading");
            });
        },
        [this, token, attempt](const MoonrakerError& err) {
            token.defer("Ad5xIfsBackend::zmod_status_refresh_err",
                        [this, attempt, msg = err.message]() {
                            retry_zmod_status_refresh(attempt, "re-read failed: " + msg);
                        });
        });
}

void AmsBackendAd5xIfs::retry_zmod_status_refresh(int attempt, const std::string& why) {
    if (!ifs_available_.load() || !ifs_ports_stale_.load()) {
        return;
    }
    if (attempt > static_cast<int>(kIfsRefreshRetryDelaysMs.size())) {
        spdlog::warn("{} zmod_ifs re-read: {}; giving up, lanes stay unknown until a frame "
                     "carrying Ports arrives",
                     backend_log_tag(), why);
        return;
    }
    const uint32_t delay = kIfsRefreshRetryDelaysMs[static_cast<size_t>(attempt - 1)];
    spdlog::info("{} zmod_ifs re-read: {}; asking again in {} ms", backend_log_tag(), why, delay);
    auto token = lifetime_.token();
    auto ask = [this, token, attempt]() {
        token.defer("Ad5xIfsBackend::zmod_status_retry",
                    [this, attempt]() { refresh_zmod_status_objects(attempt + 1); });
    };
    if (lv_is_initialized()) {
        helix::run_after_ms(delay, std::move(ask));
    } else {
        ask();
    }
}

AmsError AmsBackendAd5xIfs::link_refusal() const {
    if (!ifs_answering()) {
        return AmsErrorHelper::unit_offline(std::string(backend_log_tag()) +
                                            " IFS not responding (zmod_ifs.available=false)");
    }
    return AmsErrorHelper::success();
}

bool AmsBackendAd5xIfs::apply_ifs_module_objects(const json& status) {
    ZColorSilentResult result;
    // Klipper answers `{}` for a missing object, so only a field of the module's counts.
    bool saw_module_content = false;
    std::string activity;
    std::string error_text;

    if (const auto* it = json_util::find_object(status, "ifs")) {
        auto obj = ad5x::parse_ifs_module_object(*it);
        if (obj.loaded_ports) {
            result.ifs_ports =
                std::vector<bool>(obj.loaded_ports->begin(), obj.loaded_ports->end());
            result.saw_valid_response = true;
            saw_module_content = true;
        }
        if (obj.active_channel) {
            result.ifs_chan = *obj.active_channel;
            result.saw_valid_response = true;
            saw_module_content = true;
        }
        if (obj.activity) {
            activity = std::move(*obj.activity);
            saw_module_content = true;
        }
        if (obj.error) {
            error_text = std::move(*obj.error);
            saw_module_content = true;
        }
    }
    if (auto* it = helix::json_util::find_object(status, "ifs_materials")) {
        if (ad5x::read_ifs_materials_object(*it, result)) {
            saw_module_content = true;
        }
    }
    if (!saw_module_content) {
        return false;
    }

    if (!ifs_module_live_.exchange(true)) {
        spdlog::info("{} Standalone IFS module objects are live — IFS state arrives by "
                     "subscription; the Adventurer5M.json poll and GET_ZCOLOR stand down",
                     backend_log_tag());
        // T0..T3 are lanes 1..4 in the module's macros, unless a plugin's table is in use. That is
        // judged by a mapped port, since a plugin can be there without having sent one.
        std::lock_guard<std::mutex> lock(mutex_);
        const bool plugin_owns_table = std::any_of(tool_map_.begin(), tool_map_.end(),
                                                   [this](int port) { return valid_port(port); });
        if (!plugin_owns_table) {
            install_identity_tool_map_locked();
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (result.ifs_chan.has_value()) {
            module_last_chan_ = result.ifs_chan;
        } else if (result.ifs_ports.has_value() && module_last_chan_.has_value()) {
            result.ifs_chan = *module_last_chan_;
        }
    }

    if (result.saw_valid_response) {
        apply_zcolor_result(result);
    }

    // The module's activity is the only word on what nobody here started: a slicer's T1, a
    // console IFS_LOAD, a freshly pushed-in lane threading itself. It speaks once, on the change.
    bool action_changed = false;
    if (!activity.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        const AmsAction before = system_info_.action;
        module_driver_fault_ = activity == "driver_error";
        const bool idle = system_info_.action == AmsAction::IDLE;
        if (activity == "loading" && idle) {
            report_firmware_locked(AmsAction::LOADING, TR_NOOP("IFS: loading"));
        } else if (activity == "unloading" && idle) {
            report_firmware_locked(AmsAction::UNLOADING, TR_NOOP("IFS: unloading"));
        } else if ((activity == "ready" || activity == "polling") &&
                   ams_action_is_busy(reported_action_)) {
            report_firmware_locked(AmsAction::IDLE);
        } else if (module_driver_fault_ && system_info_.action != AmsAction::ERROR) {
            // Only IFS_RESET_DRIVER ends it. During a job of ours it shows once that is over.
            report_firmware_locked(AmsAction::ERROR,
                                   error_text.empty() ? TR_NOOP("IFS driver error") : error_text);
        }
        // clamped and unclamping are passing states of a load or an unload.
        action_changed = system_info_.action != before;
    }
    if (action_changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
    return true;
}

bool AmsBackendAd5xIfs::apply_port_count_locked(int count) {
    const int ports = ad5x::clamp_port_count(count);
    const int previous = port_count_.load();
    if (ports == previous) {
        return false;
    }
    slots_.reorganize(ifs_units(ports));
    for (int i = ports; i < previous; ++i) {
        const auto idx = static_cast<size_t>(i);
        firmware_identities_.erase(i);
        port_presence_[idx] = false;
        presence_observed_[idx] = false;
        eject_hold_[idx] = EjectHold::None;
        colors_[idx].clear();
        materials_[idx].clear();
    }
    port_count_.store(ports);
    system_info_.total_slots = ports;
    rebuild_slot_tool_mapping_locked();
    for (int i = 0; i < ports; ++i) {
        update_slot_from_state(i);
    }
    spdlog::info("{} Firmware drives {} IFS ports (was {}): {} unit(s) of {}", backend_log_tag(),
                 ports, previous, (ports + kDefaultPorts - 1) / kDefaultPorts, kDefaultPorts);
    return true;
}

int AmsBackendAd5xIfs::find_first_tool_for_port(int port_1based) const {
    for (int t = 0; t < kToolMapSize; ++t) {
        if (tool_map_[static_cast<size_t>(t)] == port_1based) {
            return t;
        }
    }
    return -1; // No tool mapped to this port
}

void AmsBackendAd5xIfs::recompute_current_slot_locked() {
    // Without a plugin or the module there is no tool table, and the seated channel is the lane.
    if (!has_ifs_vars_) {
        system_info_.current_slot = seated_chan_ > 0 ? seated_chan_ - 1 : -1;
        return;
    }
    if (active_tool_ >= 0 && active_tool_ < kToolMapSize) {
        int port = tool_map_[static_cast<size_t>(active_tool_)];
        if (valid_port(port)) {
            system_info_.current_slot = port - 1;
            return;
        }
    }
    system_info_.current_slot = -1;
}

bool AmsBackendAd5xIfs::clear_seated_if_ejected_locked(int slot_index) {
    const int ejected_chan = slot_index + 1;
    if (seated_chan_ != ejected_chan && ffm_channel_ != ejected_chan) {
        return false;
    }
    spdlog::debug("{} Eject lane {}: clearing stale seated pointer "
                  "(seated_chan_={}, ffm_channel_={}) (#1065 row 28)",
                  backend_log_tag(), slot_index, seated_chan_, ffm_channel_);
    seated_chan_ = 0;
    ffm_channel_ = 0;
    recompute_current_slot_locked();
    log_seated_state_locked("eject");
    return true;
}

void AmsBackendAd5xIfs::log_seated_state_locked(const char* where) const {
    std::string ports;
    for (int i = 0; i < port_count(); ++i) {
        ports += (i ? "," : "");
        ports += port_presence_[static_cast<size_t>(i)] ? "1" : "0";
    }
    const bool head_empty_authoritative = head_switch_seen_ && !head_switch_present_;
    spdlog::debug("{} [seated-trace {}] ffm_channel_={} seated_chan_={} current_slot={} "
                  "head_filament_={} head_switch_seen_={} head_switch_present_={} "
                  "head_empty_authoritative={} Ports=[{}]",
                  backend_log_tag(), where, ffm_channel_, seated_chan_, system_info_.current_slot,
                  head_filament_, head_switch_seen_, head_switch_present_, head_empty_authoritative,
                  ports);
}

void AmsBackendAd5xIfs::persist_seated_slot_locked(int slot0) {
    if (!override_store_)
        return;
    const std::string tag = backend_log_tag();
    if (slot0 >= 0) {
        override_store_->save_seated_slot_async(slot0, [tag, slot0](bool ok, std::string err) {
            if (!ok)
                spdlog::warn("{} failed to persist seated slot {}: {}", tag, slot0, err);
        });
    } else {
        override_store_->clear_seated_slot_async([tag](bool ok, std::string err) {
            if (!ok)
                spdlog::warn("{} failed to clear persisted seated slot: {}", tag, err);
        });
    }
}

bool AmsBackendAd5xIfs::module_owns_seated_lane_locked() const {
    // A plugin's own swaps need not run IFS_LOAD, so beside one `ifs_loaded` can lag.
    return ifs_module_live_.load() && !has_ifs_vars_ && module_loaded_.has_value();
}

void AmsBackendAd5xIfs::sync_remembered_lane_to_module_locked() {
    if (!module_owns_seated_lane_locked()) {
        return;
    }
    const int loaded = *module_loaded_;
    const std::optional<int> slot0 = loaded > 0 ? std::optional<int>(loaded - 1) : std::nullopt;
    if (persisted_seated_slot_ == slot0) {
        return;
    }
    persisted_seated_slot_ = slot0;
    persist_seated_slot_locked(slot0.value_or(-1));
}

} // namespace helix

#endif // HELIX_HAS_IFS
