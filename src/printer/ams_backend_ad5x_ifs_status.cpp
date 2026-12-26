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
using ams_backend_ad5x_ifs_detail::kZmodChangeIdleChannel;
using ams_backend_ad5x_ifs_detail::zmod_change_channel;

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

    // The _IFS_VARS macro's own get_status() dict. The plugin's live settings
    // (notably `variable_backup`, the auto-switch-to-a-backup-spool toggle) are
    // the only Moonraker-visible answer to "will this printer recover from a
    // runout by itself?" (#1250, #1247).
    if (frame.ifs_vars_macro && apply_ifs_vars_macro_locked(*frame.ifs_vars_macro)) {
        state_changed = true;
    }

    // The standalone [ifs] module's tool_map is the remap capability gate AND
    // the table itself.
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

    // Native ZMOD: when a port sensor changes, the user may have swapped filament.
    // Schedule a re-read of Adventurer5M.json to pick up any color/type changes.
    if (sensor_changed && !has_ifs_vars_) {
        lock.unlock();
        schedule_json_reread();
        lock.lock();
    }

    // Native ZMOD IFS: single motion sensor replaces per-port presence sensors.
    // Maps to head_filament_ since it detects filament at the toolhead. The live
    // AD5X publishes this under the zmod_ifs_motion_sensor namespace rather than
    // the stock filament_motion_sensor section; parse_sensor_frame accepts either.
    if (sensors.motion_detected) {
        bool detected = *sensors.motion_detected;
        bool was = head_filament_;
        parse_head_sensor(detected);
        // During a purge, ifs_motion_sensor activity means filament is still
        // moving — the purge is progressing, not stalled. Reset the timeout
        // clock so a long-but-healthy purge isn't falsely failed; the PURGING
        // budget then measures time since the last motion (#1065).
        if (system_info_.action == AmsAction::PURGING && detected) {
            action_start_time_ = std::chrono::steady_clock::now();
        }
        // Motion-sensor activity means filament is still moving — a genuine
        // progress signal for the indeterminate detector, for any phase of a
        // tracked op (#1065), so a busy-but-moving op never reads as a
        // frozen "Working…".
        if (phase_tracker_.active && detected) {
            note_phase_progress_locked();
        }
        // Phase tracker (active op WE started) advances the phase on a head
        // transition. detect_load_unload_completion keeps the
        // snap-to-IDLE when the tracker is inactive.
        if (phase_tracker_.active && was != detected) {
            on_head_transition_locked(detected);
        }
        detect_load_unload_completion(detected);
        state_changed = true;
    }

    // Parse head sensor. The live AD5X publishes this under the
    // zmod_ifs_switch_sensor namespace rather than the stock
    // filament_switch_sensor section, so accept either key (switch semantics).
    // The standalone module registers its toolhead sensor under the stock
    // section with its own name ("toolhead"); parse_sensor_frame accepts all three.
    if (sensors.head_detected) {
        bool detected = *sensors.head_detected;
        bool was = head_filament_;
        parse_head_sensor(detected);
        // Latch the SWITCH sensor's own authority, separate from the conflated
        // head_filament_ (which the motion sensor also writes, false-negating
        // while loaded-idle). Only the switch's reading can authoritatively say
        // the head is empty for the #1065 head-gate and for the runout
        // detector (#1250). Maintain the runout edge state BEFORE overwriting
        // the latch - note_head_switch_reading_locked needs the previous value.
        note_head_switch_reading_locked(detected);
        head_switch_seen_ = true;
        head_switch_present_ = detected;
        if (phase_tracker_.active && was != detected) {
            on_head_transition_locked(detected);
        }
        detect_load_unload_completion(detected);
        state_changed = true;
    }

    // Parse extruder temp/target — primary HEATING-completion signal for the
    // load/unload phase tracker. High-frequency, so only mark state_changed
    // when the synthesized action actually moves (mirrors CFS).
    if (sensors.has_extruder) {
        if (sensors.extruder_target) {
            last_extruder_target_deci_ = helix::units::to_decidegrees(*sensors.extruder_target);
        }
        if (sensors.extruder_temperature) {
            last_extruder_temp_deci_ = helix::units::to_decidegrees(*sensors.extruder_temperature);
        }
        if (phase_tracker_.active) {
            AmsAction before = system_info_.action;
            std::string detail_before = system_info_.operation_detail;
            on_extruder_temp_locked(last_extruder_temp_deci_, last_extruder_target_deci_);
            if (system_info_.action != before || system_info_.operation_detail != detail_before) {
                state_changed = true;
            }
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

    // Check for stuck operations on every status update. Capture the
    // indeterminate flag across the call: a frozen-feed frame that changed
    // nothing else can still flip "Working…" on/off, and the UI only sees it via
    // an EVENT_STATE_CHANGED -> sync_from_backend refresh, so treat a toggle as a
    // state change worth publishing (#1065).
    const bool indet_before = system_info_.operation_indeterminate;
    const AmsAction action_before_timeout = system_info_.action;
    // A frame that ends the Z-Mod change also reads idle; apply_zmod_change_macro
    // below finishes that change, so the timeout check must not call it abandoned.
    check_action_timeout(zmod_change_channel(status) == kZmodChangeIdleChannel);
    const bool indet_toggled = system_info_.operation_indeterminate != indet_before;
    const bool timeout_changed_action = system_info_.action != action_before_timeout;

    // Unattended-runout detector (#1250). Deliberately AFTER check_action_timeout:
    // a timed-out operation owns the ERROR state, and the runout predicate
    // requires action == IDLE so the two can never fight over it. Its own return
    // value drives the emit below - the dwell means the raise usually lands on a
    // status frame that changed nothing else, and without this the action would
    // flip to ERROR with no EVENT_STATE_CHANGED to carry it to the UI.
    const bool runout_changed = evaluate_runout_locked();

    // Consume the #1247 repair request under the same lock hold that staged
    // it; dispatch below with the lock released (execute_gcode blocks).
    const bool repair_staged = ifs_vars_repair_staged_;
    ifs_vars_repair_staged_ = false;

    lock.unlock();

    if (repair_staged) {
        dispatch_ifs_vars_repair();
    }

    // Native ZMOD's pushed IFS state, on firmware that has it. Same keys the
    // IFS_STATUS / GET_ZCOLOR responses carry, so it lands through the same
    // apply path with no second parser. Additive on purpose: the macro and
    // Adventurer5M.json paths still run, because FFMInfo.channel adoption
    // (the seated-lane authority, #1065) is head-gated inside
    // parse_adventurer_json and has no equivalent here. Retiring those
    // polls (#1344) needs a rig running the released firmware to prove
    // equivalence first.
    apply_zmod_status_objects(status);

    // The standalone IFS module's pushed state (`ifs` / `ifs_materials`), on
    // firmware that has it. Same readers, same apply path as the zmod objects
    // above; additionally the module's own `ifs_loaded` save_variable and the
    // board's `activity` are applied, which is what lets both ZMOD polls stand
    // down (see apply_ifs_module_objects).
    apply_ifs_module_objects(status);
    apply_zmod_change_macro(status);

    // No AD5X-specific plugin subjects to publish: the auto-switchover state is
    // carried by the backend-neutral `ams_endless_state` / `ams_endless_text`
    // subjects, which AmsState derives from get_endless_spool_capabilities() when
    // it handles the EVENT_STATE_CHANGED below.
    if (state_changed || indet_toggled || runout_changed || timeout_changed_action) {
        emit_event(EVENT_STATE_CHANGED);
    }

    // Freshness backstop: zmod can mutate Adventurer5M.json via the on-printer
    // "Select print materials" dialog without echoing a CHANGE_ZCOLOR token
    // through notify_gcode_response (zmod's dialog handler is closed-source).
    //
    // We poll the JSON content over HTTP (invisible to the gcode console) and
    // only fire GET_ZCOLOR when the content actually changed. An unconditional
    // 15s GET_ZCOLOR backstop produces 1-2 GET_ZCOLOR/s
    // on connected printers and makes the
    // Mainsail/Fluidd console unusable. Piggybacking on notify_status_update
    // gives us sub-second cadence; rate-limit via steady_clock so the actual
    // download fires no more often than the interval below.
    //
    // The interval slows to 30s while actively printing. FFMInfo carries only
    // per-slot colour and material labels — cosmetic metadata — and measured
    // against a real AD5X session the tight cadence earned nothing: 3902
    // downloads produced 3 content changes, two of which were the first poll
    // after boot establishing its baseline. Meanwhile each fetch is a loopback
    // HTTP GET on a 2-core board that is simultaneously feeding the MCU step
    // queue, and 'Timer too close' shutdowns are exactly what host starvation
    // there looks like. PAUSED deliberately keeps the 5s cadence: a pause is
    // when a user actually swaps a spool and relabels it.
    // RAW_PRINT_STATE_OK: picks the poll cadence from what the MCU is actually
    // doing. During a host-side block the board is not yet feeding the step
    // queue, so the fast cadence is still the right choice there.
    bool printing_now = false;
    if (get_printer_state().are_subjects_initialized()) {
        printing_now = get_printer_state().print_state().get_print_job_state() ==
                       helix::PrintJobState::PRINTING;
    }

    // While the HelixPrint plugin pushes the file, the poll drops to a slow
    // backstop.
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
    // The poll's own stand-down holds for a push too.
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
    // printing->anything else: poll immediately rather than waiting out the slow
    // interval, so the firmware's post-print FFMInfo revert is seen as promptly
    // as it is without the backoff.
    if (was_printing && !printing_now) {
        return true;
    }
    return since_last >= (printing_now ? kJsonPollPrinting : kJsonPollIdle);
}

void AmsBackendAd5xIfs::apply_save_variables_locked(const ad5x::SaveVariables& parsed) {
    // Auto-detect variable prefix: lessWaste/zmod uses "less_waste_*", bambufy uses "bambufy_*".
    // Check once per status update — the prefix can't change at runtime, but we may not
    // see both sets of variables in the initial query.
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

    // User-defined material types from bambufy_custom_types. Surfaced via
    // get_supported_materials() so the edit modal's dropdown isn't restricted
    // to the firmware whitelist (PLA, PLA-CF, SILK, TPU, ABS, PETG, PETG-CF) —
    // PLA+, rPLA, PETG-Pro etc. round-trip cleanly through zmod's COLOR macro
    // and don't get silently normalized to PLA on save (#904).
    // Always read regardless of has_ifs_vars_: user-defined types are
    // orthogonal to plugin activation.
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

    // The standalone module's lane records. Stored whatever the module latch
    // says, because this frame can arrive before the one that latches it, and
    // ahead of the plugin branch's early return; unload_lane_decision_locked()
    // and apply_zcolor_result() read them only while the module is live.
    module_at_hub_ = parsed.module_at_hub;
    module_loaded_ = parsed.module_loaded;
    zmod_feed_ = parsed.zmod_feed;

    // NOTE on colors/types: <prefix>_colors and <prefix>_types live in the
    // lessWaste/bambufy plugin's PRIVATE save_variables namespace. zmod does
    // NOT read them — its authoritative color/type store is its own in-memory
    // state, persisted to Adventurer5M.json, mutated only by CHANGE_ZCOLOR.
    // Trusting <prefix>_colors here would poison colors_[]/materials_[] with
    // values that diverge silently from zmod's truth (Adventurer5M.json and
    // less_waste_colors can be out of sync).
    // Color/type reads come from GET_ZCOLOR SILENT=1 (live) and
    // Adventurer5M.json (boot snapshot) only.
    //
    // The fields below — tools, current_tool, external — DO live only in the
    // plugin's save_variables namespace (no other Moonraker-visible source),
    // so we keep reading them — but ONLY when the plugin is actually active
    // (has_ifs_vars_ requires both the prefix detection above AND the live
    // gcode_macro _ifs_vars existence check from on_started). save_variables
    // rows persist in printer_data/database/ even after a plugin uninstall;
    // without the gate, a user who removes lessWaste/bambufy but leaves the rows
    // behind silently keeps using the stale tool map and last active-tool guess
    // forever. The gate makes "macro present" load-bearing for trusting the
    // plugin's data, matching the contract has_ifs_vars_ already advertises.
    if (has_ifs_vars_) {
        // Tool mapping: 16-element array, index=tool, value=port 1-4 or
        // kUnmappedPort (the parse turns the plugin's 5 into it).
        //
        // Both-prefixes-conflict guard (#904): TMTYD's printer had bambufy_tools=
        // [4,2,4,3,...] AND less_waste_tools=[2,1,3,4] left over from past plugin
        // activations, with NEITHER plugin currently driving state (only nopoop
        // active). Our prefix-detect picks bambufy first and applies [4,2,4,3,...]
        // — putting T0 on port 4 and breaking every per-port T-badge in the UI.
        //
        // Rule: if both prefixes have _tools arrays AND they disagree, neither is
        // authoritative. Fall back to the default 1:1 mapping (T0→port1, T1→port2,
        // …) and skip current_tool / external reads too — those came from the same
        // poisoned source.
        //
        // Single-prefix-stale-data is NOT handled here — if only bambufy_* exists
        // (or only less_waste_*) and the plugin has been uninstalled, the
        // ifs_macro_confirmed_missing_ latch from on_started's gcode_macro
        // existence check catches it: has_ifs_vars_ stays false and we never
        // reach this branch. The guard below only matters for the
        // both-installed-then-deactivated scenario.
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

        // #1247 shape guard: lessWaste's `_colors`/`_types` arrays are
        // kToolMapSize-entry tool-indexed state. A 4-entry port-indexed list
        // pushed in their place truncates them: `_IFS_VARS` replaces the arrays
        // wholesale, after which `_RUNOUT_HEAD`'s scan of tools 4..15 can never
        // find a backup lane. SAVE_VARIABLE persists the damage across reboots,
        // and lessWaste's own start dialog only re-heals it until the next such
        // push. Detect the truncated shape and stage a repair; handle_status()
        // dispatches it with mutex_ released. bambufy arrays legitimately hold 4
        // entries, so the parse reports a short list for lessWaste only.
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

        // Rebuild SlotRegistry tool mapping from IFS tool_map_. Only meaningful
        // when tool_map_ was populated above; without an active plugin the map
        // is whatever default values the registry was constructed with, and
        // running this loop would lock those defaults in over real data that
        // might arrive later via apply_zcolor_result's extruder_slot path.
        rebuild_slot_tool_mapping_locked();
    } else if (ifs_module_live_.load() && parsed.module_loaded) {
        // Standalone IFS module: `ifs_loaded` is the module's own
        // success-confirmed record of the lane in the nozzle (SAVE_VARIABLE at
        // the end of IFS_LOAD / IFS_UNLOAD, cleared on eject), and it survives
        // restarts - the client just reads it. The board's `active_channel`
        // (applied in apply_ifs_module_objects as the Chan equivalent) tracks
        // the last channel the switching mechanism ENGAGED, which includes a
        // cold eject; ifs_loaded only moves on a completed load/unload, so it
        // is the stronger seated authority and overwrites seated_chan_ whenever
        // the module is live. Gated on the latch because save_variables rows
        // persist after a firmware change, same lesson as the plugin rows
        // above.
        const int loaded = *module_loaded_;
        if (loaded != seated_chan_) {
            spdlog::debug("{} module ifs_loaded={} (was Chan {}) — adopting as seated channel",
                          backend_log_tag(), loaded, seated_chan_);
            seated_chan_ = loaded;
        }
        // Keep current_tool in step too — handle_status snapshots
        // active_tool_ into system_info_ on this same frame, and the identity
        // tool map the latch installed makes tool == channel - 1.
        active_tool_ = valid_port(loaded) ? loaded - 1 : -1;
        module_last_chan_ = loaded;
        sync_remembered_lane_to_module_locked();
    }

    for (int i = 0; i < port_count(); ++i) {
        update_slot_from_state(i);
    }
}

void AmsBackendAd5xIfs::rebuild_slot_tool_mapping_locked() {
    // Re-derive each lane's SlotInfo::mapped_tool from tool_map_. tool_map_ is
    // the register every adapter fills at its own edge (the ZMOD plugin path
    // from save_variables, the Forge-X module from printer.ifs frames); this
    // is the one place the reverse direction is projected onto the slot model
    // the UI reads. Caller holds mutex_.
    for (int i = 0; i < port_count(); ++i) {
        slots_.set_tool_mapping(i, find_first_tool_for_port(i + 1)); // port is 1-based
    }
}

void AmsBackendAd5xIfs::install_identity_tool_map_locked() {
    // Clear first: `_tools` is a 16-entry tool-indexed array, and a tool left
    // aimed at a lane past T3 still shows up in get_system_info()'s attachment
    // map, which carries no contract gate.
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
    // The plugin went away with the macro; a remembered variable_backup would be
    // a claim about software that is no longer installed.
    ifs_backup_variable_.reset();
    system_info_.endless_spool_enabled = false;
}

void AmsBackendAd5xIfs::demote_ifs_vars_locked() {
    has_ifs_vars_ = false;

    // The wire table keeps itself current by subscription, and a routing the
    // user set with IFS_MAP_TOOL is live firmware state — neither is the
    // withdrawn plugin's to hand back. Only a module-live rig with no wire
    // contract is left holding a table nothing owns, and there the module's own
    // macros are the firmware truth the latch would have installed.
    if (ifs_module_live_.load() && !ifs_tool_map_live_) {
        install_identity_tool_map_locked();
    }
}

bool AmsBackendAd5xIfs::apply_ifs_tool_map_locked(const ad5x::ToolMap& parsed) {
    if (!ifs_tool_map_live_) {
        ifs_tool_map_live_ = true;
        if (has_ifs_vars_) {
            // Both contracts detected. The wire table wins (live firmware
            // state; save_variables rows survive a firmware swap), but the
            // plugin signal is recorded rather than silently dropped.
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

    // Rebuild the per-lane reverse mapping so SlotInfo::mapped_tool badges
    // follow the wire table (mirrors the apply_save_variables_locked tail).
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
    // A held port has not read empty, whatever the lane shows.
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
    // The first sighting of a port is the session's baseline, never an edge:
    // a spool seated at boot is not an insert.
    if (!presence_observed_[idx]) {
        presence_observed_[idx] = true;
        return;
    }
    if (was_present == now_present) {
        return;
    }
    if (!was_present && now_present && sensor_edge) {
        // The IFS reads nothing off a spool: its colour and material are its own memory
        // of the last write, so an insert carries no evidence under the slot spec's
        // insert rule and the user is asked instead (docs/specs/filament_slots.md §6).
        helix::ui::queue_update("AmsBackendAd5xIfs::note_presence_transition_locked", [slot_index] {
            helix::publish_ui_request(
                {helix::UiRequestKind::OfferClearAfterUnverifiedInsert, slot_index});
        });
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
    // Positive switch evidence is required to claim "empty". See the header for
    // the full rationale, the error asymmetry, and the `filamentValue` ADC that
    // is the firmware's actual predicate.
    if (head_switch_seen_) {
        return !head_switch_present_;
    }
    return !head_filament_;
}

bool AmsBackendAd5xIfs::load_unloads_toolhead_now() const {
    // The routing predicate's bias toward "loaded" is the safe side here too:
    // a head it cannot prove empty keeps a paused load refused.
    std::lock_guard<std::mutex> lock(mutex_);
    return !head_empty_for_unload_routing_locked();
}

void AmsBackendAd5xIfs::update_slot_from_state(int slot_index) {
    if (!valid_slot(slot_index))
        return;

    auto* entry = slots_.get_mut(slot_index);
    if (!entry)
        return;

    auto idx = static_cast<size_t>(slot_index);

    // Color: read the string through the shared lane grammar. observed_color
    // is what this call read out of colors_[idx], and it is the ONLY
    // firmware-truth colour in scope below - entry->info.color_rgb stops being
    // one the moment apply_resolved_lane() has run over this persistent
    // SlotInfo once.
    //
    // colors_[idx] is not guaranteed to be six hex digits: parse_adventurer_json
    // stores ffmColorN as the printer sent it, minus a leading '#', and the
    // stock UI writes the '#RGB' short form. Only an Observed reading is a
    // colour; anything else leaves color_rgb alone so the last good colour
    // stays on screen. Cleared lands there too, because an empty colors_[idx]
    // is a slot no source has spoken for yet rather than the board stating the
    // lane has no colour - apply_save_variables_locked and handle_status run
    // before parse_adventurer_json fills it.
    std::optional<uint32_t> observed_color;
    if (const auto reading = ams::read_lane_color(colors_[idx]);
        reading.kind == ams::ColorReadingKind::Observed) {
        observed_color = reading.rgb;
        entry->info.color_rgb = reading.rgb;
    }

    // Material follows the color rule above: an empty materials_[idx] is a
    // slot no source has spoken for yet (apply_save_variables_locked and
    // handle_status run before parse_adventurer_json fills it), not
    // the board stating the lane has no material. The vendor-cache filing
    // below already treats it that way, and painting "" here would wipe an
    // identity the lane model cannot restore — a sync carries no declaration
    // of its own.
    if (!materials_[idx].empty()) {
        entry->info.material = materials_[idx];
    }

    bool is_active_slot = (system_info_.current_slot == slot_index);
    bool has_filament = port_presence_[idx];
    // The head switch is on the printer's own board and stays live; the port
    // reading comes over the IFS link and does not.
    const bool ports_live = ifs_answering();

    SlotStatus prev_status = entry->info.status;
    // The seated lane is LOADED whenever the head sensor sees filament,
    // WITHOUT requiring the lane's own port sensor. Two reasons:
    //
    //  - A runout drops port_presence_ while the filament that lane already fed
    //    is still in the toolhead (#995) — the state can_unload_from_toolhead()
    //    keeps the unload gate open for. Requiring the port sensor demotes the
    //    lane to EMPTY at exactly the moment the user needs to recover it.
    //  - Native ZMOD publishes no per-port sensors at all, so port_presence_ is
    //    false for every lane; this is what keeps the seated one off EMPTY
    //
    // head_filament_ is also what system_info_.filament_loaded is assigned from,
    // so the per-slot status and the aggregate pair agree by construction —
    // the precondition for has_per_slot_loaded_authority().
    if (is_active_slot && head_filament_) {
        entry->info.status = SlotStatus::LOADED;
    } else if (!ports_live) {
        entry->info.status =
            is_active_slot && head_reads_loaded_locked() ? SlotStatus::LOADED : SlotStatus::UNKNOWN;
    } else if (has_filament) {
        entry->info.status = SlotStatus::AVAILABLE;
    } else {
        entry->info.status = SlotStatus::EMPTY;
    }

    if (entry->info.status != prev_status) {
        spdlog::debug("{} Slot {} status: {} → {} (port_presence={}, active={}, head={}, "
                      "per_port_sensors={}, color={}, material={})",
                      backend_log_tag(), slot_index, static_cast<int>(prev_status),
                      static_cast<int>(entry->info.status), port_presence_[idx], is_active_slot,
                      head_filament_, has_per_port_sensors_, colors_[idx], materials_[idx]);
    }

    entry->info.mapped_tool = find_first_tool_for_port(slot_index + 1);

    // Against the baseline the detectors below move.
    drop_outgoing_temps_locked(slot_index, materials_[idx]);

    // External-edit detection MUST run BEFORE apply_resolved_lane: it compares
    // a firmware reading against the last firmware baseline, and
    // apply_resolved_lane overwrites entry->info with the lane's resolved
    // answer, in which a declared field outranks this frame's vendor reading.
    //
    // observed_color is nullopt whenever this call read no colour at all: an
    // empty colors_[idx] (apply_save_variables_locked / handle_status run
    // before parse_adventurer_json fills it), or a string that would not parse.
    // That is the helper's explicit "no reading" signal, and it establishes no
    // baseline, so a genuine later reading is not misread as an external edit.
    // Any uint32_t inside the optional IS a reading, 0 for pure black included.
    //
    // Pass slot_has_filament so the helper skips creating a phantom override
    // when a slot read came back as the empty-placeholder #808080 — the eject
    // path in parse_adventurer_json clears the override explicitly.
    check_external_color_change(slot_index, observed_color, port_presence_[idx]);
    // Material counterpart: a type-only firmware edit (same color) doesn't trip
    // the color detector, so the record's material would go stale beside the
    // firmware's (#981/#1065).
    check_external_type_change(slot_index, materials_[idx], observed_color, port_presence_[idx]);

    // Translate this frame's signal into the lane source model. Every value
    // read here is one this call produced, never entry->info:
    // apply_resolved_lane rewrites that struct in place, so reading it back
    // files a declared value as something the board reported. What makes this correct
    // is the values, not the position - the same block one line lower, reading
    // entry->info, would launder every user edit into a vendor reading.
    {
        helix::ams::Observation sensed(helix::ams::ObservationSource::Sensed);
        // port_presence_ reads false on every lane until a sensor has actually
        // spoken, which is a sensor nobody has queried rather than an empty
        // lane. The record is filed either way: "nothing observed" and "no
        // translation ran" are different facts.
        if (ports_live && (ifs_status_ports_seen_.load() || has_per_port_sensors_)) {
            // The seated lane holding the head's filament is present whatever its port
            // reads: the tail of a spool has cleared the port sensor and still prints.
            sensed.present = port_presence_[idx] || entry->info.status == SlotStatus::LOADED;
        }
        helix::ams::ingest(lane_id(slot_index), sensed);

        // Adventurer5M.json keeps colour and type across an eject, so it is a
        // cache of a past declaration and never evidence of presence.
        helix::ams::Observation cache(helix::ams::ObservationSource::Firmware);
        cache.color_rgb = observed_color;
        if (!materials_[idx].empty()) {
            cache.material = materials_[idx];
        }
        // A firmware that writes lane_data states the spool link, and the
        // vendor and name it was sent; a vendor or name it could not take stays
        // in our own record, so only a stated one is a reading. One that is our
        // record's text with the characters the command cannot carry dropped
        // is that text: the record shows it whole.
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
            // The firmware keeps the user's bed temperature; the lane model has
            // no field for it, so it is the slot's own.
            if (stated->second.bed_temp) {
                entry->info.bed_temp = *stated->second.bed_temp;
            }
        }
        helix::ams::ingest(lane_id(slot_index), cache);
    }

    // Lay the lane's resolved values over the struct built above. Only a field
    // some source observed is written; one nobody observed keeps the firmware
    // value read here. Of the sources, a DECLARED field outranks the vendor
    // cache this frame just filed, and a merely remembered one does not.
    // Callers hold mutex_, which also covers overrides_ writes from
    // on_started() and apply_user_edit(); apply_resolved_lane() requires that
    // lock, as its declaration in ams_backend.h states.
    //
    // The clear runs first because the struct persists across frames: without
    // it, a field an earlier frame's paint wrote outlives the record that
    // stated it, and the paint below faithfully keeps it there.
    prepare_lane_repaint_locked(slot_index, entry->info);
    apply_resolved_lane(entry->info, slot_index);
}

bool AmsBackendAd5xIfs::check_external_color_change(int slot_index,
                                                    std::optional<uint32_t> observed_color,
                                                    bool slot_has_filament) {
    // observed_color is the reading update_slot_from_state() took from
    // colors_[idx]: firmware truth from a printer frame, always. A user edit
    // never reaches this helper as a value: it goes to the firmware, and when
    // the echo parse lands the edited colour here, the delta copies it into
    // the record like any other firmware change.
    //
    // `nullopt` is the explicit "no reading available" signal (empty
    // colors_[idx], unread slot, transient JSON parse race). Treat as
    // non-signal: don't update the baseline, don't sync. Otherwise every
    // empty-slot poll would overwrite a real prior color and mask a genuine
    // subsequent edit on the next non-empty poll.
    //
    // CRITICAL: a value of 0 (pure black, #000000) is a LEGITIMATE color, not
    // a no-reading sentinel — an `observed_color == 0` skip silently drops
    // genuine black filament from external-edit detection.
    if (!observed_color.has_value())
        return false;
    const uint32_t color = *observed_color;

    auto it = last_firmware_color_.find(slot_index);
    if (it == last_firmware_color_.end()) {
        // First observation for this slot — establish baseline. Even if the
        // override's color_rgb differs from firmware, the initial startup
        // observation is NEVER an external-edit signal. apply_resolved_lane
        // still runs after us and a declared colour outranks this reading.
        last_firmware_color_[slot_index] = color;
        spdlog::debug("{} Slot {} baseline color: #{:06X}", backend_log_tag(), slot_index, color);
        return false;
    }
    if (it->second == color)
        return false; // unchanged — no edit signal

    const uint32_t old_color = it->second;

    if (!slot_has_filament) {
        // Two sub-cases, both "not a real present-lane color":
        //   - Empty slot: reads back the #808080 placeholder — the absence of a
        //     reading, not an edit. Eject is handled by the parse path dropping
        //     presence; the lane->Spoolman override is RETAINED across empty
        //     (#1071), not cleared.
        //   - Presence-lag insert: on modern ZMOD the firmware color can surface
        //     one parse frame BEFORE IFS_STATUS Ports flips the slot present.
        // Do NOT advance the baseline here. Advancing consumes the delta while
        // the slot is still "absent", so when presence catches up the baseline
        // already equals the new color and the sync is swallowed entirely:
        // the freshly inserted spool keeps the previous color (#1065). Hold the
        // last real color so the delta survives until a present-lane frame.
        spdlog::debug("{} Slot {} color reading #{:06X} while slot not present — "
                      "baseline held at #{:06X}, sync deferred to presence (#1065)",
                      backend_log_tag(), slot_index, color, old_color);
        return false;
    }
    // Present-lane real reading: advance the baseline before syncing so a failed
    // save_async doesn't make us re-fire every poll.
    it->second = color;

    // Provenance-neutral wording: the delta between two firmware readings is
    // a fact, whether it is our own write echoing back or a foreign edit.
    spdlog::info("{} Slot {} firmware color changed #{:06X} -> #{:06X}, "
                 "syncing override + Moonraker DB lane_data",
                 backend_log_tag(), slot_index, old_color, color);

    // External edit (Mainsail console, AD5X LCD, native zmod dialog,
    // CHANGE_ZCOLOR from any non-Helix path). Refresh the record's
    // color_rgb + material — preserving brand/spool_name/spoolman_id —
    // and push it to lane_data so OrcaSlicer's MoonrakerPrinterAgent
    // sees the new state.
    sync_override_to_firmware_locked(slot_index, color,
                                     materials_[static_cast<size_t>(slot_index)]);
    return true;
}

bool AmsBackendAd5xIfs::check_external_type_change(int slot_index,
                                                   const std::string& observed_material,
                                                   std::optional<uint32_t> observed_color,
                                                   bool slot_has_filament) {
    // Track a material baseline across empty lanes — mirroring
    // check_external_color_change, which keeps a live baseline over an empty
    // lane (empty color parses to the #808080 placeholder). A top-level
    // `if (observed_material.empty()) return` bails BEFORE baselining, so a
    // lane that is empty at boot never records a baseline; the FIRST insert
    // then hits the "first observation" branch below instead of "changed",
    // silently swallowing the type delta — color updates on screen, material
    // sticks on the stale override (#981/#1065 empty->insert). Baselining a
    // genuinely-empty lane to "" makes a later "" -> PETG a real edit that syncs.
    //
    // But an empty observed_material is NOT always an empty lane. It is also the
    // "no reading yet" signal when the parse hasn't populated materials_[idx]
    // (pre-GET_ZCOLOR boot) or when a split update sets color before material.
    // Distinguish them the same way the color path does: an empty material is a
    // genuine empty-lane reading ONLY when the lane is actually empty
    // (slot_has_filament == false) AND a firmware reading exists (observed_color
    // has a value — on a real empty lane that's the #808080 placeholder). When
    // the lane is present-but-empty-material, or no color reading exists yet,
    // treat empty as "no reading": skip without baselining, so the first REAL
    // material observation becomes the baseline (not a bogus "" -> X change that
    // would fabricate an override on a slot HelixScreen never touched).
    if (observed_material.empty() && (slot_has_filament || !observed_color.has_value()))
        return false;

    auto it = last_firmware_material_.find(slot_index);
    if (it == last_firmware_material_.end()) {
        // First observation for this slot — establish baseline (may be ""),
        // never an edit signal.
        last_firmware_material_[slot_index] = observed_material;
        spdlog::debug("{} Slot {} baseline material: '{}'", backend_log_tag(), slot_index,
                      observed_material);
        return false;
    }
    if (it->second == observed_material)
        return false; // unchanged — no edit signal

    const std::string old_material = it->second;

    // Only a present slot reporting a real (non-empty) material is an external
    // type edit worth syncing. Two skip sub-cases, treated differently for the
    // baseline (this asymmetry is what keeps an insert's type delta from being
    // swallowed, #1065):
    //   - EMPTY observation while the slot is empty == eject. Advance the
    //     baseline to "" so the subsequent insert is a genuine "" -> MATERIAL
    //     delta that syncs. (The top guard already returned for empty material
    //     on a PRESENT slot / no-color-reading, so here empty implies eject.)
    //   - NON-EMPTY material while the slot is not yet present == modern-ZMOD
    //     presence-lag insert: the firmware type surfaced one parse frame before
    //     IFS_STATUS Ports flipped the slot present. Do NOT advance the baseline
    //     — hold the old value so the delta survives until a present-lane frame,
    //     otherwise the sync is swallowed and the new type never reaches the
    //     override (color updated on screen, material stuck — #981/#1065).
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

    // The mirror inside sync_override_to_firmware_locked refreshes BOTH color
    // and material from the passed values, so we must hand it the real firmware
    // color — never a phantom — or it could clobber the override's color. On
    // AD5X ffmColor and ffmType come from the same parse, so a present material
    // implies a present color; if the color reading is somehow absent, update
    // the baseline but defer the sync to the next parse when both are readable.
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

    // lessWaste's runout backup toggle. Accepts the jinja int form the variable
    // dump shows (`variable_backup: 0`) and a bool, since neither plugin's schema
    // is pinned by anything we control.
    if (const auto parsed = macro.backup; parsed && parsed != ifs_backup_variable_) {
        ifs_backup_variable_ = parsed;
        // Mirror into the snapshot so get_system_info() agrees with the capabilities.
        // ifs_backup_variable_ stays the source of truth - it can be nullopt, which
        // the bool cannot express and which caps.enabled reports as Unknown.
        system_info_.endless_spool_enabled = *parsed;
        spdlog::info(
            "{} _IFS_VARS variable_backup = {} (automatic backup-spool switching on runout)",
            backend_log_tag(), *parsed ? "on" : "off");
        changed = true;
    }

    // lessWaste's own post-boot IFS-unlock workaround (`_UNLOCK_IFS` ->
    // IFS_F18 after display_off_timeout). Log-only visibility, no state
    // subjects consume it: when a runout investigation lands on a device where
    // this is off, the bundle must show it, because a plain reboot may itself
    // change IFS behavior (clamped lanes) and confound a comparison against
    // the stock screen (#1247).
    // The plugin owns the unlock; HelixScreen does not send hardware motion
    // unprompted.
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
        // Before the reading is applied: apply_zcolor_result() drops the port
        // reading of a frame that arrives while the IFS is offline.
        if (result.ifs_available) {
            note_ifs_available(*result.ifs_available);
        }

        // Re-supply an omitted Chan from the last frame that carried one: a
        // diff frame leaves out what did not change, and dropping the field
        // would drop the presence update riding with it.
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

    // A frame that changed nothing we read (State ticking, say) is not a reason
    // to re-run the whole apply path. A port count alone is applied without
    // touching presence: the apply path stops short of the slots when the
    // frame carried no reading.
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
    // Nothing to retry once a port reading has landed, or once the IFS is down
    // again (its return starts a fresh refresh).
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
    // "Carried the object" is not enough to count as evidence the module is
    // there: on_started()'s objects.query lists `ifs` / `ifs_materials`
    // unconditionally, and Klipper echoes a requested-but-missing object as an
    // EMPTY dict (the key stays present — same trap the _ifs_vars probe
    // documents). A {} echo on ZMOD firmware must not latch the module path,
    // or every ZMOD poll and macro stands down. Only a frame carrying an
    // actual module FIELD counts.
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
        // active_channel is the F13 `chan` - the same field zmod's Chan is,
        // with the same "last channel the mechanism engaged" stickiness, so it
        // rides the same guarded seated-adoption path in apply_zcolor_result.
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
        // The module's own macros map T0..T3 to slots 1..4, so the identity
        // tool map is firmware truth here — unless a plugin already owns the
        // table. A rig can run the module objects with an active
        // lessWaste/bambufy plugin (has_ifs_vars_, latched in
        // apply_save_variables_locked); there the plugin's parsed map is what the
        // firmware actually replays, and installing identity over it would
        // reroute every tool. Arrival order must not decide precedence:
        // plugin-then-module is skipped here, module-then-plugin is
        // overwritten by the parse. Ownership is "a mapped port exists in
        // tool_map_", not the latch alone: has_ifs_vars_ latches on the
        // plugin's `_colors` rows with no `_tools` array required, and a
        // latched-but-mapless plugin must not leave every slot's mapped_tool
        // at -1 (the op dispatch's change_tool rewrite would have no tool to
        // name). Refresh the registry + slot view immediately — the latch can
        // fire on a frame that carries neither Chan nor slots, and
        // mapped_tool would otherwise wait for the next slot-bearing frame
        // (same loop pair the both-plugins-conflict fallback in
        // apply_save_variables_locked runs).
        std::lock_guard<std::mutex> lock(mutex_);
        const bool plugin_owns_table = std::any_of(tool_map_.begin(), tool_map_.end(),
                                                   [this](int port) { return valid_port(port); });
        if (!plugin_owns_table) {
            install_identity_tool_map_locked();
        }
    }

    // Re-supply an omitted active_channel from the last frame that carried one
    // (or from ifs_loaded) - mirrors zmod_last_chan_: a diff frame that moved
    // only a silk sensor omits the channel, and every presence update in
    // apply_zcolor_result() lives inside its Chan block.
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

    // Board activity -> UI action. Ops WE dispatch are finalized by their macro
    // ack (finalize_op_after_macro) and driven by the phase tracker, which owns
    // system_info_.action while active - so the tracker gate below keeps this
    // mapping off our own ops entirely. What it covers is everything else: a
    // slicer's T1 mid-print, a console IFS_LOAD, an autoinsert threading a
    // freshly pushed-in lane. Those set no tracker and install no ack callback;
    // the board's activity is the only Moonraker-visible signal they produce.
    // Transitions are deliberately one-directional per frame (busy only from
    // IDLE, idle only from a busy the board itself reported): a polling "ready"
    // frame must never erase the HEATING a tracked op just published.
    bool action_changed = false;
    if (!activity.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        const AmsAction before = system_info_.action;
        module_driver_fault_ = activity == "driver_error";
        if (activity == "loading") {
            if (!phase_tracker_.active && system_info_.action == AmsAction::IDLE) {
                system_info_.action = AmsAction::LOADING;
                action_start_time_ = std::chrono::steady_clock::now();
                set_operation_detail_locked(TR_NOOP("IFS: loading"));
            }
        } else if (activity == "unloading") {
            if (!phase_tracker_.active && system_info_.action == AmsAction::IDLE) {
                system_info_.action = AmsAction::UNLOADING;
                action_start_time_ = std::chrono::steady_clock::now();
                set_operation_detail_locked(TR_NOOP("IFS: unloading"));
            }
        } else if (activity == "ready" || activity == "polling") {
            if (!phase_tracker_.active && (system_info_.action == AmsAction::LOADING ||
                                           system_info_.action == AmsAction::UNLOADING)) {
                system_info_.action = AmsAction::IDLE;
                set_operation_detail_locked("");
            }
        } else if (activity == "driver_error") {
            // The board's stepper driver faulted. Report it unless a fault with
            // richer state (the runout detector) already holds ERROR - and
            // never clear it from here; the module's IFS_RESET_DRIVER recovery
            // path owns that.
            if (system_info_.action != AmsAction::ERROR && !runout_active_) {
                system_info_.action = AmsAction::ERROR;
                set_operation_detail_locked(error_text.empty() ? TR_NOOP("IFS driver error")
                                                               : error_text);
            }
        }
        // clamped / unclamping are sub-second transitional states of a load or
        // unload already covered above; mapping them would guess a direction.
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
    // A shrinking count drops lanes the firmware no longer drives; clear what
    // they held so a later grow starts them unobserved.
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
    // Native ZMOD (no lessWaste/bambufy _IFS_VARS) never populates tool_map_ — it
    // stays all-UNMAPPED, so the active_tool_ -> tool_map_ round-trip below
    // collapses to -1 and current_slot would be pinned at -1 forever, leaving
    // every slot "not loaded" (slot_is_actively_loaded) even with filament
    // demonstrably seated at the toolhead. The IFS_STATUS "Chan" (seated_chan_)
    // is the direct, sensor-backed seated authority there, and it survives a
    // timed-out GET_ZCOLOR (it only updates on a fresh successful read), so it is
    // the correct source for the loaded slot on the native path.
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
    // No store in unit tests / remote-less setups — the in-memory
    // persisted_seated_slot_ still drives this session's restore logic; only the
    // cross-restart durability is skipped. The store call is fire-and-forget; its
    // SaveCallback only logs on failure, so the held mutex_ is never re-entered.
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
    // A lessWaste/bambufy plugin running beside the module owns the tool map
    // and its own swap path, which need not run IFS_LOAD, so ifs_loaded can lag
    // there; the plugin rig keeps following active_channel.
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
