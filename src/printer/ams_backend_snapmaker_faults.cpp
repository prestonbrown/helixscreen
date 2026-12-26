// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_SNAPMAKER

#include "ams_backend_snapmaker_internal.h"
#include "ams_fault_event.h"
#include "ams_lane_nouns.h"
#include "app_globals.h"
#include "core/text_io.h"
#include "firmware_fault_codes.h"
#include "lane_translation.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "snapmaker_exceptions.h"
#include "snapmaker_status_parse.h"

#include <spdlog/fmt/fmt.h>

#include <lvgl.h>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace helix {

namespace {

// A channel_error token in the user's words. An unknown token is shown as it is.
[[nodiscard]] std::string friendly_channel_error(const std::string& token, helix::ui::LaneNoun noun,
                                                 int lane_index) {
    if (token == "no_filament") {
        // The lane is a bare prefix, not part of the sentence: the frame must
        // not agree with a noun that varies per locale and backend.
        return helix::ui::lane_label(noun, lane_index) + ": " +
               lv_tr("No filament. Load filament and retry.");
    }
    return token;
}

// A *_fail channel_state in the user's words: the firmware reports it apart from channel_error. @p
// lane_index is 0-based.
[[nodiscard]] std::string friendly_channel_state_fail(const std::string& state,
                                                      helix::ui::LaneNoun noun, int lane_index) {
    const std::string lane = helix::ui::lane_label(noun, lane_index) + ": ";
    if (state.rfind("unload_", 0) == 0) {
        return lane + lv_tr("Unload failed");
    }
    if (state.rfind("preload_", 0) == 0) {
        return lane + lv_tr("Preload failed");
    }
    // load_fail, manual_sta_*_fail, and any other feed failure.
    return lane + lv_tr("Load failed");
}

} // namespace

// The status line for a channel fault. A token with no wording of its own on a failed operation
// reads as that failure; the firmware's coded line that follows explains it.
std::string channel_fault_detail(bool from_error_token, const std::string& error,
                                 const std::string& op_state, helix::ui::LaneNoun noun,
                                 int lane_index) {
    if (!from_error_token) {
        return friendly_channel_state_fail(op_state, noun, lane_index);
    }
    std::string text = friendly_channel_error(error, noun, lane_index);
    if (text == error && snapmaker::classify_channel_state(op_state).is_fail) {
        return friendly_channel_state_fail(op_state, noun, lane_index);
    }
    return text;
}

std::optional<std::string>
AmsBackendSnapmaker::live_fault_text(const std::set<int>& tools_used) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (int i = 0; i < kNumTools; ++i) {
        const ChannelSnapshot& snap = channel_snapshots_[i];
        // A failed state can stay until the next load or unload, so a head the
        // print does not use, or one no automatic feeder serves, says nothing.
        if ((!tools_used.empty() && !tools_used.count(i)) || !feeder_serves_head(snap) ||
            loads_by_hand_locked(i) || head_is_upstream_fed_locked(i) ||
            !feed_failure_reported(snap) ||
            !lane_counts_for_fault_locked(i, classify_channel_state(snap.state).action)) {
            continue;
        }
        return channel_fault_detail(channel_error_is_fault(snap.error), snap.error, snap.state,
                                    helix::lane_noun_for(*this, i), i);
    }
    return std::nullopt;
}

// A feeder failure that pauses a print waits on the user, so it blocks and offers the ways on;
// idle, it answers the command the user just sent.
std::optional<helix::ErrorEvent>
AmsBackendSnapmaker::classify_coded_fault(const std::string& raw_line,
                                          const helix::ClassifyContext& ctx) const {
    const auto code = snapmaker::decode_exception_code(raw_line);
    if (!code) {
        return std::nullopt;
    }
    const auto worded = snapmaker::word_fault(*code);
    if (!worded) {
        return std::nullopt;
    }
    auto e = helix::faultcodes::classify(get_printer_state().get_discovery(), raw_line);
    if (!e) {
        return std::nullopt;
    }
    e->title = worded->summary;
    e->detail = worded->detail;
    e->runout_lane = snapmaker::runout_head(*code);
    const bool job_waits = ctx.is_printing || ctx.is_paused || ctx.is_job_paused;
    // The firmware replays an old runout on every reconnect. With no job waiting it is a leftover;
    // a live idle one is the filament sensor's own notice.
    if (e->runout_lane >= 0 && !job_waits) {
        e->leftover = true;
        return e;
    }
    if (code->id != snapmaker::kFeedingModuleId) {
        return e;
    }
    e->command_refusal = !job_waits;
    if (!job_waits ||
        snapmaker::severity_of(code->level) == snapmaker::ExceptionSeverity::Informational) {
        return e;
    }
    // The way on is the same operation again; Resume refuses until the head reports a finished
    // load. A fault with no retry or no head leaves it to the Filament panel.
    const auto retry = snapmaker::feed_retry(*code);
    const bool head_known = code->index >= 0 && code->index < kNumTools;
    helix::RecoveryAction load_again{lv_tr("Open Filament"), "",
                                     "ams_backend_snapmaker::feed_retry", "primary"};
    load_again.guided_flow = helix::kOpenFilamentFlowId;
    if (head_known && retry != snapmaker::FeedRetry::None) {
        const bool load = retry == snapmaker::FeedRetry::Load;
        load_again.label = load ? lv_tr("Load") : lv_tr("Unload");
        load_again.guided_flow = load ? helix::kLoadLaneFlowId : helix::kUnloadLaneFlowId;
        load_again.lane = code->index;
    }
    helix::RecoveryAction cancel{lv_tr("Cancel Print"), "",
                                 "ams_backend_snapmaker::feed_cancel_print", "danger"};
    cancel.guided_flow = helix::kCancelPrintFlowId;
    e->recovery_actions = {std::move(load_again),
                           std::move(cancel),
                           {lv_tr("Close"), "", "ams_backend_snapmaker::feed_dismiss"}};
    e->severity = helix::ErrorSeverity::CRITICAL;
    e->sticky = true;
    return e;
}

// A used head whose record names no type: `e<N> not edit filament`, raised by
// INNER_CHECK_AND_RELOAD_FILAMENT_INFO on RESUME.
std::optional<helix::ErrorEvent>
AmsBackendSnapmaker::classify_error(const std::string& raw_line,
                                    const helix::ClassifyContext& ctx) const {
    if (!helix::is_bang_line(raw_line)) {
        return std::nullopt;
    }
    if (auto coded = classify_coded_fault(raw_line, ctx)) {
        return coded;
    }

    // Only meaningful against a job the user is trying to continue. Echoing the
    // words into the console on an idle machine earns no modal.
    if (!ctx.is_paused && !ctx.is_printing) {
        return std::nullopt;
    }

    // Klipper's wording, verbatim: "e<N> not edit filament".
    const std::string detail = helix::strip_bang_prefix(raw_line);
    static constexpr std::string_view kSuffix = " not edit filament";
    if (detail.empty() || detail.front() != 'e') {
        return std::nullopt;
    }
    const auto suffix_pos = detail.find(kSuffix);
    if (suffix_pos == std::string::npos || suffix_pos < 2) {
        return std::nullopt;
    }
    const std::string digits = detail.substr(1, suffix_pos - 1);
    if (!is_parsable_index(digits)) {
        return std::nullopt;
    }

    // Firmware counts extruders from 0; every slot number the user reads is
    // 1-based, matching the machine's own labels and the slicer's filament list.
    const auto parsed_slot_no = helix::text_io::parse_leading<int>(digits);
    if (!parsed_slot_no) {
        return std::nullopt;
    }
    const int slot = *parsed_slot_no + 1;

    // No log here: the router asks this ahead of the `!!` copy too, and logs
    // the classified event when it presents it.

    // The user has to choose the type, so the text carries the fix. Resume would only be refused
    // again.
    std::vector<helix::RecoveryAction> actions;
    actions.push_back(
        {lv_tr("OK"), "", "ams_backend_snapmaker::not_edit_filament_dismiss", "", false});

    helix::ErrorEvent e = helix::make_ams_fault_event(
        helix::ErrorSource::SNAPMAKER, lv_tr("Filament not set"),
        fmt::format(lv_tr("Slot {} has no filament type set, so the printer will not resume. "
                          "Set its material in the filament panel, then resume the print."),
                    slot),
        std::move(actions));
    // make_ams_fault_event leaves raw_detail empty; the router's cross-source
    // dedup matches on the firmware's untranslated wording, not our sentence.
    e.raw_detail = detail;
    // The resume caller's own report would be the raw firmware words.
    e.command_refusal = true;
    return e;
}

} // namespace helix

#endif // HELIX_HAS_SNAPMAKER
