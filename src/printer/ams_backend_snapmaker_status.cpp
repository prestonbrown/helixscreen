// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_SNAPMAKER

#include "ams_backend_snapmaker_internal.h"
#include "ams_device_action_value.h"
#include "ams_lane_nouns.h"
#include "ams_state.h"
#include "app_globals.h"
#include "color_utils.h"
#include "json_utils.h"
#include "klipper_extruder_naming.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "post_op_cooldown_manager.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "snapmaker_nozzle_offset.h"
#include "snapmaker_screws_tilt.h"
#include "snapmaker_status_parse.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <charconv>
#include <lvgl.h>
#include <optional>
#include <string_view>
#include <utility>

namespace helix {

namespace {

/// About eight seconds of frames: long enough for a tag read, short enough that an insert no tag
/// vouches for is asked about.
constexpr int kSnapPendingInsertPasses = 8;

} // namespace

namespace {

/// What the insert rule judges of one tag reading (#1710): the UID, else the material and color,
/// else "-" for a finished read with no tag. The UID stands bare because records store it so.
std::string fingerprint_from_evidence(const helix::ams::SpoolEvidence& evidence) {
    if (!evidence.tag_uid.empty()) {
        return evidence.tag_uid;
    }
    if (!evidence.material.empty() || evidence.color_rgb.has_value()) {
        return fmt::format("M|{}|{:06X}", evidence.material, evidence.color_rgb.value_or(0u));
    }
    if (evidence.tag_read_complete) {
        return "-";
    }
    return "";
}

/// Inverse of fingerprint_from_evidence(); "" names no reading. A stored color that does not parse
/// reads as none.
std::optional<helix::ams::SpoolEvidence> evidence_from_fingerprint(const std::string& fingerprint) {
    if (fingerprint.empty()) {
        return std::nullopt;
    }
    helix::ams::SpoolEvidence evidence;
    if (fingerprint == "-") {
        evidence.tag_read_complete = true;
        return evidence;
    }
    if (fingerprint.rfind("M|", 0) == 0) {
        // A tag whose UID never decoded: material and color stand, and the
        // UID is the one part of the read still outstanding.
        const size_t split = fingerprint.find('|', 2);
        evidence.material = fingerprint.substr(2, split - 2);
        if (split != std::string::npos) {
            uint32_t color = 0;
            const std::string_view hex(fingerprint.data() + split + 1,
                                       fingerprint.size() - split - 1);
            const auto [ptr, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), color, 16);
            if (ec == std::errc{} && ptr == hex.data() + hex.size()) {
                evidence.color_rgb = color;
            }
        }
        return evidence;
    }
    evidence.tag_uid = fingerprint;
    evidence.tag_read_complete = true;
    return evidence;
}

} // namespace

// Status Update Handling

void AmsBackendSnapmaker::apply_extruders_locked(const snapmaker::StatusDelta& delta,
                                                 FrameEffects& fx) {
    for (int i = 0; i < kNumTools; i++) {
        const auto& extruder = delta.extruders[i];
        if (!extruder) {
            continue;
        }

        // The fitted nozzle is on screen, so a new one is a state change.
        auto& tool = extruder_states_[static_cast<size_t>(i)];
        const auto nozzle_before = std::make_pair(tool.nozzle_diameter, tool.nozzle_volume_type);
        tool.apply(*extruder);
        if (std::make_pair(tool.nozzle_diameter, tool.nozzle_volume_type) != nozzle_before) {
            fx.changed = true;
        }

        // A parked tool is not the loaded one. LOADED is written by
        // derive_active_tool_loaded_locked().
        auto* slot = system_info_.units[0].get_slot(i);
        if (slot && extruder->park_pin.value_or(false) && slot->status != SlotStatus::AVAILABLE) {
            slot->status = SlotStatus::AVAILABLE;
            fx.changed = true;
        }
    }
}

bool AmsBackendSnapmaker::tool_change_running() const {
    if (AmsBackend::tool_change_running()) {
        return true;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return tool_change_in_flight_locked();
}

bool AmsBackendSnapmaker::tool_change_in_flight_locked() const {
    const bool pending = pending_tool_ >= 0 && std::chrono::steady_clock::now() < pending_until_;
    return pending || system_info_.action == AmsAction::SELECTING ||
           std::any_of(extruder_states_.begin(), extruder_states_.end(),
                       [](const auto& e) { return e.activating_move; });
}

void AmsBackendSnapmaker::apply_active_tool_locked(const snapmaker::StatusDelta& delta,
                                                   FrameEffects& fx) {
    // Only a frame that says something about the heads moves the active tool.
    bool has_extruder_data = false;
    int active = -1;
    for (int i = 0; i < kNumTools; i++) {
        if (extruder_states_[i].active_pin ||
            (!extruder_states_[i].state.empty() && extruder_states_[i].state != "PARKED")) {
            active = i;
            has_extruder_data = true;
            break;
        }
    }
    if (delta.toolhead_extruder) {
        // toolhead.extruder names the last head used, not a mounted one, so a head reporting
        // PARKED stays off the carriage (#1784).
        if (const auto tool_number = helix::tool_number_for_extruder(*delta.toolhead_extruder)) {
            const bool named_head_parked = *tool_number >= 0 && *tool_number < kNumTools &&
                                           extruder_states_[*tool_number].state == "PARKED";
            if (!named_head_parked) {
                active = *tool_number;
            }
        }
        has_extruder_data = true;
    } else {
        // A park changes only the head's own fields: its state, and its active pin, which can drop
        // a frame later with no state beside it.
        const bool frame_has_head_data = std::any_of(delta.extruders.begin(), delta.extruders.end(),
                                                     [](const auto& e) { return e.has_value(); });
        const int current = system_info_.current_tool;
        if (frame_has_head_data && current >= 0 && current < kNumTools &&
            extruder_states_[current].state == "PARKED" && !extruder_states_[current].active_pin) {
            has_extruder_data = true;
        }
    }
    if (active >= 0 && active == pending_tool_) {
        pending_tool_ = -1; // the requested head arrived
    }
    if (active < 0 && has_extruder_data && tool_change_in_flight_locked()) {
        // The old head docks before the new one reports, so every head reads
        // PARKED for a frame mid-change. That is not an empty carriage.
        has_extruder_data = false;
    }
    if (has_extruder_data && active != system_info_.current_tool) {
        if (system_info_.current_tool >= 0 && system_info_.current_tool < kNumTools) {
            auto* prev_slot = system_info_.units[0].get_slot(system_info_.current_tool);
            if (prev_slot && prev_slot->status == SlotStatus::LOADED) {
                prev_slot->status = SlotStatus::AVAILABLE;
            }
        }
        system_info_.current_tool = active;
        system_info_.current_slot = active; // 1:1 tool-to-slot on Snapmaker
        fx.changed = true;
    }
}

void AmsBackendSnapmaker::apply_filament_detect_locked(const snapmaker::StatusDelta& delta,
                                                       FrameEffects& fx) {
    if (!delta.filament_detect) {
        return;
    }
    const auto& detect = *delta.filament_detect;

    for (int i = 0; i < kNumTools; i++) {
        if (detect.info[i]) {
            apply_rfid_entry_locked(i, *detect.info[i], fx);
        }
    }

    // The tag reader's own presence reads 0 once filament is fed through it, so it only seeds a
    // status nothing better has spoken for.
    for (int i = 0; i < kNumTools; i++) {
        if (!detect.state[i]) {
            continue;
        }
        auto* slot = system_info_.units[0].get_slot(i);
        if (slot) {
            if (slot->status == SlotStatus::UNKNOWN) {
                slot->status = (*detect.state[i] != 0) ? SlotStatus::AVAILABLE : SlotStatus::EMPTY;
            }
            fx.changed = true;
        }
    }
}

void AmsBackendSnapmaker::apply_rfid_entry_locked(int i, const SnapmakerRfidInfo& rfid,
                                                  FrameEffects& fx) {
    // What the insert rule judges, taken before any early exit. A decoded MAIN_TYPE with no UID
    // leaves the read unfinished. NONE with no UID is a reader that is off, a spool with no tag or
    // an empty channel, so it is no evidence.
    tag_names_identity_[static_cast<size_t>(i)] =
        rfid.main_type != "NONE" || (!rfid.sub_type.empty() && rfid.sub_type != "NONE");
    tag_has_card_[static_cast<size_t>(i)] = rfid.has_card;
    if (rfid.has_card.value_or(false)) {
        card_seen_[static_cast<size_t>(i)] = true;
    }
    const std::string card = rfid.has_card.value_or(false) ? rfid.uid : std::string{};
    if (card != card_uid_[static_cast<size_t>(i)]) {
        card_uid_[static_cast<size_t>(i)] = card;
        card_spool_[static_cast<size_t>(i)] = 0;
    }
    helix::ams::SpoolEvidence& evidence = fx.observed_evidence[i];
    evidence.tag_uid = rfid.uid;
    if (!rfid.uid.empty()) {
        evidence.tag_read_complete = true;
    }
    // This entry is the reader's answer for the spool that just went in: a UID or MAIN_TYPE
    // verifies it, anything else means no tag stands behind it (#1710).
    if (pending_insert_passes_[i] > 0) {
        pending_insert_passes_[i] = 0;
        if (rfid.uid.empty() && rfid.main_type == "NONE") {
            insert_verdict_[i] = InsertIdentity::NoTag;
            fx.unverified_insert_lanes.push_back(i);
        } else {
            insert_verdict_[i] = InsertIdentity::FromTag;
        }
    }
    if (rfid.main_type != "NONE") {
        evidence.material = rfid.main_type;
        if (helix::ams::is_declarable_color(rfid.color_rgb)) {
            evidence.color_rgb = rfid.color_rgb;
        }
    }

    // An entry naming no tag ends what an earlier tag stated.
    if (rfid.main_type == "NONE") {
        auto* slot = system_info_.units[0].get_slot(i);
        if (slot && !*tag_names_identity_[static_cast<size_t>(i)] &&
            retract_tag_reading_locked(i, *slot)) {
            fx.changed = true;
        }
        return;
    }
    // A filled entry with no card was written over the API (the Extended Firmware's
    // filament_detect/set), not read off a spool. An unreadable CARD_UID says nothing either way.
    if (rfid.has_card == std::optional<bool>(false)) {
        auto* slot = system_info_.units[0].get_slot(i);
        if (slot && retract_tag_reading_locked(i, *slot)) {
            fx.changed = true;
        }
        return;
    }

    auto* slot = system_info_.units[0].get_slot(i);
    if (slot) {
        slot->material = rfid.main_type;
        auto brand = !rfid.manufacturer.empty() ? rfid.manufacturer : rfid.vendor;
        if (brand != "NONE")
            slot->brand = brand;
        slot->color_rgb = rfid.color_rgb;
        slot->total_weight_g = static_cast<float>(rfid.weight_g);
        // What the vendor printed: it survives the spool leaving, so it carries no presence. Every
        // value is this entry's own, never slot->*, which may hold a user's edit.
        helix::ams::Observation cache(helix::ams::ObservationSource::Firmware);
        if (!rfid.main_type.empty())
            cache.material = rfid.main_type;
        // An absent vendor and "NONE" both say the tag names none.
        if (!brand.empty() && brand != "NONE")
            cache.brand = brand;
        // The default slot color stands for "no reading".
        if (helix::ams::is_declarable_color(rfid.color_rgb))
            cache.color_rgb = rfid.color_rgb;
        // SUB_TYPE is the product line inside MAIN_TYPE ("Silk" inside "PLA").
        if (!rfid.sub_type.empty() && rfid.sub_type != "NONE")
            cache.product_name = rfid.sub_type;
        if (rfid.weight_g > 0)
            cache.total_weight_g = static_cast<float>(rfid.weight_g);
        record_tag_reading_locked(i, rfid, cache, *slot);
        // Blank when the tag names no line: a kept name would outlive its spool.
        slot->spool_name = tag_spool_name(cache);
        tag_firmware_[static_cast<size_t>(i)] = cache;
        file_head_firmware_locked(i);
    }
    fx.changed = true;
}

void AmsBackendSnapmaker::apply_feed_channels_locked(const snapmaker::StatusDelta& delta,
                                                     FrameEffects& fx) {
    for (const auto& channel : delta.feed_channels) {
        apply_feed_channel_locked(channel, fx);
    }
}

void AmsBackendSnapmaker::apply_feed_channel_locked(const snapmaker::FeedChannelDelta& channel,
                                                    FrameEffects& fx) {
    const int i = channel.lane;
    if (channel.filament_detected) {
        apply_port_presence_locked(i, *channel.filament_detected, fx);
    }

    // "" and "ok" are the values for "nothing to report".
    const std::string state = channel.channel_state.value_or("");
    const std::string error = channel.channel_error.value_or("ok");

    // Frames are deltas: only the keys this one carries overwrite the snapshot.
    ChannelSnapshot snap = channel_snapshots_[static_cast<size_t>(i)];
    const bool was_load_confirmed = feeder_reports_loaded(snap);
    const std::string prev_state = snap.state;
    const std::string prev_action_state = snap.action_state;
    if (channel.channel_state) {
        snap.state = *channel.channel_state;
    }
    if (channel.channel_action_state) {
        snap.action_state = *channel.channel_action_state;
    }
    if (channel.channel_error) {
        snap.error = *channel.channel_error;
    }
    if (channel.filament_detected) {
        snap.filament_detected = *channel.filament_detected;
    }
    if (channel.filament_at_extruder) {
        snap.at_extruder = *channel.filament_at_extruder;
    }
    if (channel.module_exist) {
        snap.module_exist = *channel.module_exist;
        snap.module_reported = true;
    }
    if (channel.disable_auto) {
        // The Auto loading row shows this, so a change redraws the overlay.
        if (!snap.auto_reported || snap.disable_auto != *channel.disable_auto) {
            fx.changed = true;
        }
        snap.disable_auto = *channel.disable_auto;
        snap.auto_reported = true;
    }
    // The job and the batch read the operation's outcome; the latch and the step bar read where
    // the filament is. They differ only when the outcome survives in channel_action_state alone.
    helix::snapmaker::OpOutcome resolved = helix::snapmaker::resolve_op_outcome(
        snap.state, prev_action_state, snap.action_state, snap.pending_outcome);
    snap.pending_outcome = std::move(resolved.held);
    const std::optional<std::string> settled_outcome = std::move(resolved.outcome);
    if (feeder_reports_loaded(snap) && !was_load_confirmed && load_unconfirmed_[i]) {
        spdlog::info("{} tool {} reports '{}' with no error; Resume may proceed", backend_log_tag(),
                     i, snap.state);
        load_unconfirmed_[i] = false;
    }
    channel_snapshots_[static_cast<size_t>(i)] = std::move(snap);
    // A terminal ends the op or marks the lane only when this
    // frame moved the channel to it; see observed_change.
    const bool outcome_is_new =
        settled_outcome.has_value() || helix::snapmaker::observed_change(prev_state, state);

    const ChannelStateInfo info = classify_channel_state(state);
    std::string op_state = settled_outcome ? *settled_outcome : state;
    ChannelStateInfo op_info = settled_outcome ? classify_channel_state(op_state) : info;
    if (!settled_outcome && state == "preload_finish") {
        if (preload_in_flight_[i]) {
            op_info.is_terminal = true;
        } else if (unload_in_flight_[i] && preload_finish_ends_unload_locked(i)) {
            // The unload's outcome, for the op lifecycle, the unloaded-lane
            // grace and the batch cursor alike.
            op_state = "unload_finish";
            op_info = classify_channel_state(op_state);
        }
    }
    if (helix::snapmaker::channel_state_in_progress(state)) {
        preload_in_flight_[i] = state.rfind("preload_", 0) == 0;
        unload_in_flight_[i] = state.rfind("unload_", 0) == 0;
    } else if (!state.empty()) {
        preload_in_flight_[i] = false;
        unload_in_flight_[i] = false;
    }

    // The first frame of a subscription is whole, which rebuilds the marks after a reconnect.
    if ((channel.channel_state || channel.channel_error) &&
        feed_failure_reported(channel_snapshots_[static_cast<size_t>(i)])) {
        mark_load_unconfirmed_locked(i, op_state);
    }
    // Decisive is loaded with no error, or a failure. load_finish can land a frame before
    // channel_error turns ok.
    if (refeed_wait_ && refeed_wait_->slot == i &&
        (channel.channel_state || channel.channel_error)) {
        const ChannelSnapshot& now = channel_snapshots_[static_cast<size_t>(i)];
        if (feeder_reports_loaded(now) || feed_failure_reported(now)) {
            fx.refeed_settled = true;
        }
    }

    apply_channel_progress_locked(i, state, info, fx);
    apply_channel_outcome_locked(i, op_state, op_info, error, outcome_is_new, fx);
    advance_batch_locked(i, op_state, op_info, fx);

    if (!state.empty() || settled_outcome) {
        spdlog::debug("[AmsBackendSnapmaker] tool {} channel_state='{}' "
                      "op_state='{}' error='{}' -> action={} current_slot={}",
                      i, state, op_state, error, ams_action_to_string(fx.action),
                      system_info_.current_slot);
    }
}

void AmsBackendSnapmaker::apply_port_presence_locked(int i, bool detected, FrameEffects& fx) {
    if (i >= 0 && i < kNumTools) {
        // A rise is an insert, except the first sighting and a feed the firmware drives itself,
        // which drops and raises this flag too. The tag reader answers a frame or two later
        // (#1710). This runs before the frame's channel_state, which cancels what the order
        // missed.
        const bool firmware_driven = batch_.active || helix::snapmaker::channel_state_in_progress(
                                                          channel_snapshots_[i].state);
        if (detected && feed_presence_seen_[i] && !port_sensor_filament_present_[i] &&
            !firmware_driven && !head_is_upstream_fed_locked(i)) {
            pending_insert_passes_[i] = 1;
            insert_verdict_[i] = InsertIdentity::NotRead;
            insert_since_declaration_[i] = true;
            forget_unechoed_edit_locked(i);
        } else if (!detected) {
            pending_insert_passes_[i] = 0;
        }
        port_sensor_filament_present_[i] = detected;
        if (!detected) {
            port_emptied_since_load_[i] = true;
        }
        feed_presence_seen_[i] = true;
    }
    auto* slot = system_info_.units[0].get_slot(i);
    if (slot) {
        if (detected &&
            (slot->status == SlotStatus::EMPTY || slot->status == SlotStatus::UNKNOWN)) {
            slot->status = SlotStatus::AVAILABLE;
            fx.changed = true;
        } else if (!detected && slot->status != SlotStatus::LOADED) {
            slot->status = SlotStatus::EMPTY;
            fx.changed = true;
        }
    }
}

void AmsBackendSnapmaker::apply_channel_progress_locked(int i, const std::string& state,
                                                        const ChannelStateInfo& info,
                                                        FrameEffects& fx) {
    // The firmware moved the filament itself: no spool went in.
    if (pending_insert_passes_[i] > 0 &&
        (info.action == AmsAction::LOADING || info.action == AmsAction::UNLOADING)) {
        pending_insert_passes_[i] = 0;
    }

    if (!state.empty()) {
        feed_presence_seen_[i] = true;
    }

    // -1 for a resting or finished state. Kept when the frame reports no state.
    if (!state.empty()) {
        if (system_info_.operation_phase != info.phase) {
            system_info_.operation_phase = info.phase;
            fx.changed = true;
        }
    }

    if (fx.in_progress_head < 0 &&
        (info.action == AmsAction::LOADING || info.action == AmsAction::UNLOADING)) {
        fx.in_progress_head = i;
    }

    if (!state.empty() && !info.ignore) {
        if (info.sets_loaded) {
            port_emptied_since_load_[i] = false;
        }
        if (info.sets_loaded && !loaded_at_toolhead_[i]) {
            loaded_at_toolhead_[i] = true;
            fx.changed = true;
        } else if (info.clears_loaded && loaded_at_toolhead_[i]) {
            loaded_at_toolhead_[i] = false;
            fx.changed = true;
        }
    }
}

void AmsBackendSnapmaker::apply_channel_outcome_locked(int i, const std::string& op_state,
                                                       const ChannelStateInfo& op_info,
                                                       const std::string& error,
                                                       bool outcome_is_new, FrameEffects& fx) {
    // An idle empty lane reads "no_filament", and briefly *_fail when the firmware tries to feed a
    // lane left empty for a multi-color print. Neither may put the backend into ERROR.
    const bool has_error_token = error != "ok" && !error.empty() && error != "none";
    if (has_error_token || op_info.is_fail) {
        if (!lane_counts_for_fault_locked(i, op_info.action)) {
            spdlog::debug("[AmsBackendSnapmaker] ignoring error (token='{}' state='{}') "
                          "on idle empty lane {} (not operating, not active)",
                          error, op_state, i);
        } else {
            fx.action = AmsAction::ERROR;
            if (!job_.running()) {
                job_.clear_failure(); // the channel names the feeder and what to do
            }
            system_info_.operation_detail = channel_fault_detail(has_error_token, error, op_state,
                                                                 helix::lane_noun_for(*this, i), i);
            channel_fault_text_ = ChannelFaultText{i, has_error_token, error, op_state,
                                                   system_info_.operation_detail};
            fx.changed = true;
        }
    } else if (!op_state.empty() && !op_info.ignore) {
        // No error — drive the action / operation lifecycle from
        // the classifier.
        if (op_info.action == AmsAction::LOADING || op_info.action == AmsAction::UNLOADING) {
            fx.changed = fx.changed || fx.action != op_info.action;
            fx.action = op_info.action;
        } else if (op_info.is_terminal) {
            // current_slot stays: it is the head on the carriage. A head fed by hand reads
            // unload_finish for good, and an unload with no slot sends the bare
            // INNER_FILAMENT_UNLOAD, which runs on T0.
            if (op_state == "unload_finish" && outcome_is_new) {
                fx.unloaded_lanes.push_back(i);
            }
            // A feed of ours can be over before any frame shows it under way.
            const bool ours =
                outcome_is_new && std::exchange(feed_asked_[static_cast<size_t>(i)], false);
            if (ours || (outcome_is_new && ams_action_is_busy(fx.action))) {
                fx.action = AmsAction::IDLE;
                system_info_.operation_detail.clear();
                // By name: another head may be on the carriage. A failed feed stays hot for the
                // retry.
                PostOpCooldownManager::instance().schedule(helix::extruder_name_for_tool(i));
                fx.changed = true;
            }
        }
        // A resting state leaves the action alone: one also appears while the nozzle heats for an
        // unload.
    }
}

bool AmsBackendSnapmaker::lane_counts_for_fault_locked(int i, AmsAction op_action) const {
    const auto* slot = system_info_.units.empty() ? nullptr : system_info_.units[0].get_slot(i);
    const bool lane_empty = slot == nullptr || !slot->is_present();
    const bool active_lane = system_info_.current_slot == i || system_info_.current_tool == i;
    const bool op_in_progress =
        op_action == AmsAction::LOADING || op_action == AmsAction::UNLOADING;
    return !lane_empty || op_in_progress || active_lane;
}

void AmsBackendSnapmaker::advance_batch_locked(int i, const std::string& op_state,
                                               const ChannelStateInfo& op_info, FrameEffects& fx) {
    // Only the cursor head advances the batch, and only at the direction's own end:
    // manual_sta_finish is no load_finish. Runs after the outcome above, whose
    // operation_detail.clear() would wipe the progress line.
    if (batch_.active && i == batch_.heads[batch_.cursor]) {
        if (op_info.is_fail) {
            batch_.active = false;
            fx.batch_failed_head = i;
            fx.batch_failed_state = op_state;
        } else if (op_state == (batch_.load ? "load_finish" : "unload_finish")) {
            ++batch_.cursor;
            batch_.active = batch_.cursor < batch_.heads.size();
            if (batch_.active) {
                system_info_.operation_detail = batch_progress_text(batch_);
            } else {
                // No later frame clears the line once the action is IDLE.
                system_info_.operation_detail.clear();
            }
            fx.changed = true;
        }
    }
}

void AmsBackendSnapmaker::apply_batch_state_locked(const snapmaker::StatusDelta& delta,
                                                   FrameEffects& fx) {
    // The firmware's own word that the script ended, however it ended.
    if (delta.batch_doing && !*delta.batch_doing && batch_.active) {
        batch_.active = false;
        fx.batch_retired = true;
        fx.changed = true;
        spdlog::info("{} batch macro reports doing=false — retiring the active plan",
                     backend_log_tag());
    }
}

void AmsBackendSnapmaker::apply_working_slot_locked(FrameEffects& fx) {
    // The batch cursor, else the head whose channel is at work, else none. A frame with no channel
    // in it keeps the last answer. current_slot stays the carriage's.
    int working_slot = -1;
    if (batch_.active) {
        working_slot = batch_.heads[batch_.cursor];
    } else if (ams_action_is_busy(fx.action)) {
        if (fx.in_progress_head >= 0) {
            working_slot = fx.in_progress_head;
        } else if (!fx.batch_retired) {
            working_slot = system_info_.operation_working_slot;
        }
    }
    if (system_info_.operation_working_slot != working_slot) {
        system_info_.operation_working_slot = working_slot;
        fx.changed = true;
    }
}

void AmsBackendSnapmaker::apply_print_task_config_locked(const snapmaker::StatusDelta& delta,
                                                         FrameEffects& fx) {
    if (!delta.print_task_config) {
        return;
    }
    const auto& ptc = *delta.print_task_config;

    const auto replenish_before = print_preferences_.auto_replenish;
    print_preferences_.merge(ptc.preferences);
    // Auto-replenish is the Endless Spool switch, which AmsState republishes
    // only on a change event.
    if (print_preferences_.auto_replenish != replenish_before) {
        fx.changed = true;
    }

    apply_task_routing_locked(ptc, fx);
    apply_task_slot_identity_locked(ptc, fx);
    apply_task_spool_ids_locked(ptc, fx);
}

void AmsBackendSnapmaker::apply_task_routing_locked(const snapmaker::PrintTaskConfigDelta& ptc,
                                                    FrameEffects& fx) {
    if (ptc.extruder_map_table && *ptc.extruder_map_table != extruder_map_table_) {
        spdlog::debug("[AMS Snapmaker] extruder_map_table changed ({} entries)",
                      ptc.extruder_map_table->size());
        extruder_map_table_ = *ptc.extruder_map_table;
        fx.changed = true;
    }

    // extruders_used: [bool x4], the heads this task uses. Gates whether the map
    // above may be read at all (see the member's doc comment).
    if (ptc.extruders_used && *ptc.extruders_used != extruders_used_) {
        extruders_used_ = *ptc.extruders_used;
        fx.changed = true;
    }

    // Kept for a reprint: once the print ends the firmware resets both fields. Judged on the held
    // state, since a frame may carry only one of them. An empty table is not an answer.
    const bool task_configured_now =
        std::any_of(extruders_used_.begin(), extruders_used_.end(), [](bool b) { return b; });
    if (task_configured_now && !extruder_map_table_.empty() &&
        last_task_extruder_map_ != extruder_map_table_) {
        last_task_extruder_map_ = extruder_map_table_;
        spdlog::debug("[AMS Snapmaker] recorded task routing ({} entries) for reprint",
                      last_task_extruder_map_.size());
    }
}

void AmsBackendSnapmaker::apply_task_slot_identity_locked(
    const snapmaker::PrintTaskConfigDelta& ptc, FrameEffects& fx) {
    // filament_exist: whether filament is loaded per slot
    for (int i = 0; i < kNumTools; i++) {
        if (!ptc.filament_exist[i]) {
            continue;
        }
        const bool exists = *ptc.filament_exist[i];
        auto* slot = system_info_.units[0].get_slot(i);
        if (slot) {
            if (exists && slot->status != SlotStatus::LOADED) {
                slot->status = SlotStatus::AVAILABLE;
            } else if (!exists) {
                slot->status = SlotStatus::EMPTY;
            }
            fx.changed = true;
        }
    }

    // Whoever set the record, it is what the head prints with, so it is the lane's Firmware
    // reading (file_head_firmware_locked()).
    for (int i = 0; i < kNumTools; i++) {
        auto* slot = system_info_.units[0].get_slot(i);
        if (!slot) {
            continue;
        }
        if (ptc.filament_type[i]) {
            task_type_[static_cast<size_t>(i)] = *ptc.filament_type[i];
            // Base type only (e.g., "PLA") for compact display; firmware's
            // spelling of no type is no material.
            slot->material = task_field_value(ptc.filament_type[i]);
            // Flow calibration and RESUME both stop on a head whose record
            // names no type (`not edit filament info`).
            slot->material_required = is_unset_task_field(*ptc.filament_type[i]);
            fx.changed = true;
        }
        if (ptc.filament_vendor[i]) {
            task_vendor_[static_cast<size_t>(i)] = *ptc.filament_vendor[i];
            slot->brand = task_field_value(ptc.filament_vendor[i]);
            fx.changed = true;
        }
        if (ptc.filament_sub_type[i]) {
            task_subtype_[static_cast<size_t>(i)] = *ptc.filament_sub_type[i];
        }
        if (ptc.filament_color_multi[i]) {
            task_color_multi_[static_cast<size_t>(i)] = *ptc.filament_color_multi[i];
        }
        if (ptc.filament_official[i]) {
            task_official_[static_cast<size_t>(i)] = *ptc.filament_official[i];
        }
        if (ptc.filament_color_rgba[i]) {
            if (const auto color = snapmaker::color_from_rgba_hex(*ptc.filament_color_rgba[i])) {
                task_color_[static_cast<size_t>(i)] = color->rgb;
                task_translucent_[static_cast<size_t>(i)] = color->translucent;
                slot->color_rgb = color->rgb;
                slot->translucent = color->translucent;
            }
            fx.changed = true;
        }
        if (ptc.filament_type[i] || ptc.filament_color_rgba[i]) {
            settle_unechoed_edit_locked(static_cast<size_t>(i));
        }
    }
}

void AmsBackendSnapmaker::apply_toolhead_sensors_locked(const snapmaker::StatusDelta& delta,
                                                        FrameEffects& fx) {
    // A motion runout during a print, a copy of the toolhead switch otherwise.
    for (const auto& sensor : delta.toolhead_sensors) {
        const int tool_idx = sensor.tool;

        // `enabled` rides the same status objects and gates loading: a sensor
        // the firmware has disabled cannot confirm feed.
        if (sensor.enabled) {
            channel_snapshots_[static_cast<size_t>(tool_idx)].sensor_enabled = *sensor.enabled;
            channel_snapshots_[static_cast<size_t>(tool_idx)].sensor_off = !*sensor.enabled;
        }
        if (!sensor.filament_detected) {
            continue;
        }
        const bool present = *sensor.filament_detected;
        if (!toolhead_switch_reported_[tool_idx]) {
            toolhead_switch_reported_[tool_idx] = true;
            fx.changed = true;
            // The unit has a toolhead sensor once any head reports its switch.
            system_info_.units[0].has_toolhead_sensor = true;
        }
        if (sensor_filament_present_[tool_idx] != present) {
            sensor_filament_present_[tool_idx] = present;
            fx.changed = true;
            spdlog::info("{} Tool {} filament sensor: {} ({})", backend_log_tag(), tool_idx,
                         present ? "PRESENT" : "RUNOUT", sensor.object);
        }
    }
}

void AmsBackendSnapmaker::derive_active_tool_loaded_locked(FrameEffects& fx) {
    // Derived from held state, since a pick and its channel_state often arrive in different
    // frames. filament_loaded follows a reported toolhead switch, else the latch; LOADED needs the
    // latch and no runout.
    if (system_info_.current_tool >= 0 && system_info_.current_tool < kNumTools) {
        const int t = system_info_.current_tool;
        const bool switch_known = toolhead_switch_reported_[t];
        const bool in_toolhead = switch_known ? sensor_filament_present_[t] : head_loaded_locked(t);
        if (system_info_.filament_loaded != in_toolhead) {
            system_info_.filament_loaded = in_toolhead;
            fx.changed = true;
        }
        const bool at_nozzle =
            head_loaded_locked(t) && (!switch_known || sensor_filament_present_[t]);
        auto* slot = system_info_.units[0].get_slot(t);
        if (slot && at_nozzle && slot->status == SlotStatus::AVAILABLE) {
            slot->status = SlotStatus::LOADED;
            fx.changed = true;
        } else if (slot && !at_nozzle && slot->status == SlotStatus::LOADED) {
            slot->status = SlotStatus::AVAILABLE;
            fx.changed = true;
        }
    } else if (system_info_.filament_loaded) {
        system_info_.filament_loaded = false;
        fx.changed = true;
    }
}

void AmsBackendSnapmaker::demote_runout_slots_locked(FrameEffects& fx) {
    // AVAILABLE, not LOADED or EMPTY: the spool is still there, and Load has to be on offer.
    for (int i = 0; i < kNumTools; ++i) {
        if (sensor_filament_present_[i])
            continue;
        auto* slot = system_info_.units[0].get_slot(i);
        if (slot && slot->status == SlotStatus::LOADED) {
            slot->status = SlotStatus::AVAILABLE;
            fx.changed = true;
        }
    }
}

void AmsBackendSnapmaker::converge_lanes_locked(FrameEffects& fx) {
    if (spoollink_) {
        release_moved_spools_locked(fx);
    }
    // Once per frame, after every section has written its fields. The insert rule runs first, on
    // what the firmware said, then the lane is painted.
    for (int i = 0; i < kNumTools; ++i) {
        auto* slot = system_info_.units[0].get_slot(i);
        if (!slot)
            continue;

        // A read that never lands must not hold the verdict forever (#1710).
        if (pending_insert_passes_[i] > 0 &&
            ++pending_insert_passes_[i] > kSnapPendingInsertPasses) {
            pending_insert_passes_[i] = 0;
            insert_verdict_[i] = InsertIdentity::NoTag;
            fx.unverified_insert_lanes.push_back(i);
        }

        check_hardware_event_clear(*slot, i, fx.observed_evidence[i]);
        // For OrcaSlicer and other readers of the lane record. Only the firmware's own fields: the
        // painted slot may carry an edit still on its way. A record the firmware reset states
        // nothing, or the copy would erase what record_restores_locked() writes back.
        file_head_firmware_locked(i);
        const auto ti = static_cast<size_t>(i);
        const bool holds_filament =
            slot->status == SlotStatus::AVAILABLE || slot->status == SlotStatus::LOADED;
        const bool record_reset = task_type_[ti] && is_unset_task_field(*task_type_[ti]);
        if (holds_filament && !record_reset) {
            if (task_type_[ti] && task_color_[ti]) {
                mirror_firmware_identity_locked(i, *task_color_[ti], *task_type_[ti],
                                                task_translucent_[ti]);
            } else if (const auto& tag = tag_firmware_[ti];
                       tag && tag->color_rgb && tag->material) {
                mirror_firmware_identity_locked(i, *tag->color_rgb, *tag->material);
            }
        }

        // The port sensor sees the spool side, the latch filament fed through to the nozzle. A
        // lane filament_feed never reported stays silent.
        if (feed_presence_seen_[i]) {
            helix::ams::Observation sensed(helix::ams::ObservationSource::Sensed);
            sensed.present = port_sensor_filament_present_[i] || head_loaded_locked(i);
            helix::ams::ingest(lane_id(i), sensed);
            follow_record_loaded_locked(i, *sensed.present);
        }

        paint_lane_locked(i, *slot);
    }
}

void AmsBackendSnapmaker::follow_record_loaded_locked(int i, bool present) {
    // A feed drops and raises the port flag while it runs, and a batch is feeds back to back.
    if (!override_store_ || !lane_records_ready() || batch_.active || clear_held_locked(i) ||
        helix::snapmaker::channel_state_in_progress(
            channel_snapshots_[static_cast<size_t>(i)].state) ||
        override_store_->written_by_another(i)) {
        return;
    }
    const auto record = overrides_.find(i);
    auto& followed = record_loaded_followed_[static_cast<size_t>(i)];
    if (record == overrides_.end() || followed == present) {
        return;
    }
    // One attempt per change of the lane: a refused or failed save brings the old record back,
    // and comparing against that alone would send it again on every status frame.
    followed = present;
    if (record->second.loaded == present) {
        return;
    }
    record->second.loaded = present;
    helix::ams::save_override_async(override_store_.get(), i, record->second, backend_log_tag(),
                                    "lane presence", helix::ams::kInvalidLaneId,
                                    helix::ams::WriteCause::Reading);
}

void AmsBackendSnapmaker::prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) {
    const auto found = tag_readings_.find(slot_index);
    const helix::ams::TagReading tag =
        found == tag_readings_.end() ? helix::ams::TagReading{} : found->second;
    slot.nozzle_temp_min = tag.nozzle_temp_min.value_or(0);
    slot.nozzle_temp_max = tag.nozzle_temp_max.value_or(0);
    slot.bed_temp = tag.bed_temp.value_or(0);
}

void AmsBackendSnapmaker::record_tag_reading_locked(int slot_index, const SnapmakerRfidInfo& rfid,
                                                    const helix::ams::Observation& cache,
                                                    SlotInfo& slot) {
    helix::ams::TagReading& kept = tag_readings_[slot_index];
    const std::string previous_multi = kept.multi_color_hexes;
    {
        helix::ams::TagReading reading = helix::ams::tag_reading_from(cache);
        // Zero is the firmware's spelling of a temperature the tag left out.
        if (rfid.hotend_min_temp > 0) {
            reading.nozzle_temp_min = rfid.hotend_min_temp;
        }
        if (rfid.hotend_max_temp > 0) {
            reading.nozzle_temp_max = rfid.hotend_max_temp;
        }
        if (rfid.bed_temp > 0) {
            reading.bed_temp = rfid.bed_temp;
        }
        reading.multi_color_hexes = rfid.multi_color_hexes;
        kept = std::move(reading);
    }

    // The record names no color list, so the tag's is laid on here, except while an edit's color
    // is on its way to the head.
    if (const auto pending = helix::ams::lane_sources(lane_id(slot_index)).pending;
        pending.has_value() && pending->color_rgb.has_value()) {
        return;
    }
    const std::string& now = kept.multi_color_hexes;
    if (!now.empty()) {
        slot.multi_color_hexes = now;
    } else if (!previous_multi.empty() && slot.multi_color_hexes == previous_multi) {
        slot.multi_color_hexes.clear();
        slot.color_mode.clear();
    }
}

bool AmsBackendSnapmaker::tag_owns_filament_record(int slot_index) const {
    if (slot_index < 0 || slot_index >= kNumTools) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    // plan_record_write_locked() sends nothing for such a head.
    return !record_write_needs_force_locked(slot_index).has_value();
}

void AmsBackendSnapmaker::file_head_firmware_locked(int head) {
    const auto idx = static_cast<size_t>(head);
    helix::ams::Observation stated = tag_firmware_[idx].value_or(
        helix::ams::Observation(helix::ams::ObservationSource::Firmware));
    bool says_anything = tag_firmware_[idx].has_value();
    // The record's type and color outrank the tag's. Its vendor is only Snapmaker or Generic, not
    // the spool's brand, which stays the tag's or the lane record's.
    if (task_type_[idx] && !is_unset_task_field(*task_type_[idx])) {
        stated.material = *task_type_[idx];
        if (task_color_[idx]) {
            stated.color_rgb = *task_color_[idx];
            stated.translucent = task_translucent_[idx];
        }
        says_anything = true;
    }
    const helix::ams::LaneId lane = lane_id(head);
    if (says_anything) {
        helix::ams::ingest(lane, stated);
    } else if (helix::ams::lane_sources(lane).firmware.has_value()) {
        helix::ams::drop_lane_source(lane, helix::ams::ObservationSource::Firmware);
    }
}

bool AmsBackendSnapmaker::retract_tag_reading_locked(int slot_index, SlotInfo& slot) {
    const helix::ams::LaneId lane = lane_id(slot_index);
    const std::optional<helix::ams::Observation> cache =
        std::exchange(tag_firmware_[static_cast<size_t>(slot_index)], std::nullopt);
    if (!cache.has_value()) {
        return false;
    }
    file_head_firmware_locked(slot_index);

    // A field still holding the dropped value got it from the tag: the head's record takes it
    // back, or it goes blank. A field that moved since is someone else's.
    const auto i = static_cast<size_t>(slot_index);
    if (cache->material.has_value() && slot.material == *cache->material) {
        slot.material = task_field_value(task_type_[i]);
    }
    if (cache->brand.has_value() && slot.brand == *cache->brand) {
        slot.brand = task_field_value(task_vendor_[i]);
    }
    if (cache->color_rgb.has_value() && slot.color_rgb == *cache->color_rgb) {
        slot.color_rgb = task_color_[i].value_or(kAmsDefaultSlotColor);
    }
    // A user's own weight is told apart only by the lane holding an edit or a bound spool.
    const helix::ams::LaneSources sources = helix::ams::lane_sources(lane);
    const bool user_declared = sources.pending.has_value() || sources.spoolman.has_value();
    if (!user_declared && slot.total_weight_g == cache->total_weight_g.value_or(0.0f)) {
        slot.total_weight_g = SlotInfo{}.total_weight_g;
    }
    if (const auto kept = tag_readings_.find(slot_index);
        kept != tag_readings_.end() && !kept->second.multi_color_hexes.empty() &&
        slot.multi_color_hexes == kept->second.multi_color_hexes) {
        slot.multi_color_hexes.clear();
        slot.color_mode.clear();
    }
    tag_readings_.erase(slot_index);
    if (cache->product_name.has_value()) {
        if (slot.spool_name == *cache->product_name) {
            slot.spool_name.clear();
        }
        if (slot.product_name == *cache->product_name) {
            slot.product_name.clear();
        }
    }
    spdlog::debug("{} Slot {} tag reader names no tag, dropped the cached tag reading",
                  backend_log_tag(), slot_index);
    return true;
}

void AmsBackendSnapmaker::track_active_port_present_locked(FrameEffects& fx) {
    // The runout dialog gates Resume on the port, which sees a spool the moment it goes back in,
    // not on the toolhead sensor, which reads runout until extrusion (#991). No active tool, or
    // one loaded by hand, reads as present.
    int active_tool = system_info_.current_tool;
    bool active_port_present = !(active_tool >= 0 && active_tool < kNumTools) ||
                               port_sensor_filament_present_[active_tool] ||
                               loads_by_hand_locked(active_tool);
    int port_val = active_port_present ? 1 : 0;
    if (port_val != last_published_port_present_) {
        last_published_port_present_ = port_val;
        fx.port_present_changed = true;
    }
}

void AmsBackendSnapmaker::converge_locked(FrameEffects& fx) {
    derive_active_tool_loaded_locked(fx);
    demote_runout_slots_locked(fx);
    converge_lanes_locked(fx);
    converge_hand_fed_slots_locked(fx);
    track_active_port_present_locked(fx);
}

void AmsBackendSnapmaker::handle_status(const nlohmann::json& status) {
    FrameEffects fx;
    std::string batch_macro_object;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        batch_macro_object = batch_macro_object_;
    }
    const snapmaker::StatusDelta delta = snapmaker::parse_status(status, batch_macro_object);

    { // Scope lock — emit_event MUST be called outside mutex_ to avoid deadlock
      // with sync_from_backend() which acquires mutex_ via get_system_info()
        std::lock_guard<std::mutex> lock(mutex_);
        fx.action = job_.reported();

        update_feed_channels_locked(status);

        bool frame_names_state = false;
        bool frame_names_file = false;
        if (const nlohmann::json* ps = helix::json_util::find_member(status, "print_stats")) {
            if (const nlohmann::json* file = helix::json_util::find_member(*ps, "filename");
                file && file->is_string()) {
                print_filename_ = file->get<std::string>();
                frame_names_file = true;
            }
            if (const nlohmann::json* total = helix::json_util::find_member(*ps, "total_duration");
                total && total->is_number()) {
                print_total_duration_ = total->get<double>();
            }
            if (const nlohmann::json* state = helix::json_util::find_member(*ps, "state");
                state && state->is_string()) {
                apply_print_state_locked(state->get<std::string>());
                frame_names_state = true;
            }
        }
        if (const nlohmann::json* manager =
                helix::json_util::find_member(status, "machine_state_manager");
            manager != nullptr) {
            if (const nlohmann::json* code = helix::json_util::find_member(*manager, "action_code");
                code != nullptr && code->is_number_integer()) {
                action_code_ = code->get<int>();
            }
        }
        if (const auto main_state = snapmaker::screws_tilt::main_state_from_status(status)) {
            main_state_ = *main_state;
            if (*main_state != snapmaker::nozzle_offset::kMainStateXyzOffsetCalibrate) {
                snapmaker::nozzle_offset::clear_exit_pending();
            }
        }

        apply_extension_locked(status, fx.changed);

        apply_extruders_locked(delta, fx);
        apply_active_tool_locked(delta, fx);

        apply_filament_detect_locked(delta, fx);

        apply_feed_channels_locked(delta, fx);

        apply_batch_state_locked(delta, fx);
        apply_working_slot_locked(fx);

        apply_print_task_config_locked(delta, fx);
        note_pause_records_locked(fx);
        fx.check_used_heads = used_heads_check_due_locked(frame_names_state, frame_names_file);
        fx.check_used_heads_file = print_filename_;
        fx.check_used_heads_print = print_generation_;

        apply_toolhead_sensors_locked(delta, fx);

        converge_locked(fx);
        finish_extension_locked(fx.changed);

        fx.official_repairs = official_flag_repairs_locked();
        fx.record_restores = record_restores_locked();

        // Another step of the feed ends an action that read as stuck.
        report_action_locked(fx.action, /*target_slot=*/-1,
                             std::to_string(system_info_.operation_phase));
    } // Release mutex_ before emitting event

    dispatch_effects(fx);
}

// What reaches outside mutex_: AmsState takes its own mutex and then ours, gcode and the UI queue
// must not run under either, and emit_event() reads the state again.
void AmsBackendSnapmaker::dispatch_effects(const FrameEffects& fx) {
    if (fx.port_present_changed) {
        AmsState::instance().set_active_tool_port_present(last_published_port_present_ != 0);
    }

    // The user is expected to pull filament out now: no runout dialog for it.
    for (int lane : fx.unloaded_lanes) {
        AmsState::instance().mark_slot_unloaded(lane);
    }

    // Asks whether the stored record still describes the spool that went in (#1710).
    for (int lane : fx.unverified_insert_lanes) {
        offer_same_spool(lane);
    }

    if (fx.batch_failed_head >= 0) {
        spdlog::warn("{} head {} reached '{}' — clearing the firmware batch interlock",
                     backend_log_tag(), fx.batch_failed_head, fx.batch_failed_state);
        end_firmware_batch();
    }

    dispatch_record_scripts(fx.official_repairs,
                            "is flagged official with no card behind it; rewriting the record "
                            "HelixScreen wrote to clear the flag");
    dispatch_record_scripts(fx.record_restores,
                            "record names no filament while the spool declared for it is still "
                            "in the feeder; writing the declaration back");

    if (fx.refeed_settled) {
        finish_refeed_wait();
    }

    if (fx.persist_running_records) {
        write_persisted_running_records();
    }

    if (fx.check_used_heads) {
        std::string file = fx.check_used_heads_file;
        if (file.empty()) {
            file = lv_subject_get_string(
                get_printer_state().print_state().get_print_filename_subject());
        }
        warn_unloaded_used_heads(file, fx.check_used_heads_print);
    }

    if (fx.changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

// Override layering

void AmsBackendSnapmaker::check_hardware_event_clear(SlotInfo& slot, int slot_index,
                                                     const helix::ams::SpoolEvidence& observed) {
    // A first reading is the baseline, never a swap, even when the record was saved against
    // another spool.
    std::string old_fingerprint;
    const auto event =
        rfid_tracker_.observe(slot_index, fingerprint_from_evidence(observed), &old_fingerprint);
    if (event != helix::ams::FingerprintEvent::Changed) {
        if (event == helix::ams::FingerprintEvent::Baseline) {
            spdlog::debug("{} Slot {} baseline RFID fingerprint: {}", backend_log_tag(), slot_index,
                          fingerprint_from_evidence(observed));
        }
        return;
    }

    const auto verdict =
        helix::ams::classify_insert(evidence_from_fingerprint(old_fingerprint), observed);
    if (verdict != helix::ams::InsertVerdict::DifferentSpool && !clear_held_locked(slot_index)) {
        spdlog::debug(
            "{} Slot {} RFID fingerprint changed {} -> {} ({}); record stands", backend_log_tag(),
            slot_index, old_fingerprint, fingerprint_from_evidence(observed),
            verdict == helix::ams::InsertVerdict::SameSpool ? "same spool" : "no evidence");
        return;
    }

    if (overrides_.count(slot_index) == 0) {
        spdlog::debug("{} Slot {} RFID fingerprint changed {} -> {} (no override to clear)",
                      backend_log_tag(), slot_index, old_fingerprint,
                      fingerprint_from_evidence(observed));
        return;
    }

    spdlog::info("{} Slot {} RFID fingerprint changed {} -> {}: different spool", backend_log_tag(),
                 slot_index, old_fingerprint, fingerprint_from_evidence(observed));

    // Only a reader finds a UID. Without one the entry may be another client's write. The record
    // stating the reading would prove nothing: the mirror copies it there.
    if (observed.tag_uid.empty()) {
        (void)clear_after_reread_locked(slot_index, slot);
        return;
    }
    clear_override_locked(slot_index, &slot, helix::ams::WriteCause::Reading);
    AmsBackendSnapmaker::after_override_cleared_locked(slot_index, slot);
}

void AmsBackendSnapmaker::after_override_cleared_locked(int slot_index, SlotInfo& slot) {
    slot.spool_name = tag_product_line(lane_id(slot_index));
    // A feeder bay's index lies past the heads, the only slots with a tag reader and a sent record.
    if (slot_index >= kNumTools) {
        return;
    }
    forget_unechoed_edit_locked(static_cast<size_t>(slot_index));
    // The next record starts without a `loaded` of its own.
    record_loaded_followed_[static_cast<size_t>(slot_index)].reset();
    if (const auto tag = tag_readings_.find(slot_index); tag != tag_readings_.end()) {
        slot.multi_color_hexes = tag->second.multi_color_hexes;
    }
}

} // namespace helix

#endif // HELIX_HAS_SNAPMAKER
