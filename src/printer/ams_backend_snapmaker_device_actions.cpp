// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_SNAPMAKER

#include "ams_backend_snapmaker_internal.h"
#include "ams_device_action_value.h"
#include "ams_device_sections.h"
#include "ams_error.h"
#include "core/text_io.h"
#include "json_utils.h"
#include "lane_translation.h"
#include "settings_manager.h"
#include "snapmaker_nozzle_properties.h"
#include "snapmaker_status_parse.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <lvgl.h>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace helix {

namespace {
bool head_is_soft(const std::vector<bool>& soft, size_t head) {
    return head < soft.size() && soft[head];
}

/// The saved list for the toolheads the firmware reports. A soft head goes out as 0, since the end
/// macro trusts the firmware's own soft flag; the saved bit stays for a later rigid spool.
std::vector<bool> end_unload_list(const snapmaker::PrintPreferences& p,
                                  const std::vector<bool>& soft) {
    std::vector<bool> list(p.end_unload_filament.size());
    for (size_t t = 0; t < list.size(); ++t) {
        list[t] = SettingsManager::instance().get_end_of_print_unload_tool(static_cast<int>(t)) &&
                  !head_is_soft(soft, t);
    }
    return list;
}

constexpr std::string_view kEndUnloadPrefix = "snapmaker_end_unload_t";

/// The tool number at the end of an action id that starts with @p prefix;
/// nullopt when the id has another prefix or no number.
std::optional<size_t> tool_from_action_id(std::string_view prefix, const std::string& action_id) {
    if (action_id.rfind(prefix, 0) != 0) {
        return std::nullopt;
    }
    const std::string suffix = action_id.substr(prefix.size());
    // Malformed ids stop here: a suffix that is not a parsable index names
    // no tool.
    if (!is_parsable_index(suffix)) {
        return std::nullopt;
    }
    const auto parsed = helix::text_io::parse_leading<unsigned long>(suffix);
    if (!parsed) {
        return std::nullopt;
    }
    return static_cast<size_t>(*parsed);
}

} // namespace

std::vector<bool> AmsBackendSnapmaker::soft_heads() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<bool> soft(kNumTools, false);
    for (int i = 0; i < kNumTools; ++i) {
        const auto idx = static_cast<size_t>(i);
        const SlotInfo* slot =
            system_info_.units.empty() ? nullptr : system_info_.units[0].get_slot(i);
        soft[idx] = (idx < print_preferences_.filament_soft.size() &&
                     print_preferences_.filament_soft[idx]) ||
                    (slot != nullptr && is_soft_material(slot->material));
    }
    return soft;
}

std::vector<helix::printer::DeviceSection> AmsBackendSnapmaker::get_device_sections() const {
    using helix::printer::DeviceSection;
    std::vector<DeviceSection> out;
    // Nothing reported yet - an empty section is worse than none.
    if (!print_preferences().empty() || auto_load_reported()) {
        out.push_back(helix::printer::device_section(kPrintPrefsSection, 50, ""));
    }
    return out;
}

std::vector<helix::printer::DeviceAction> AmsBackendSnapmaker::get_device_actions() const {
    using helix::printer::ActionType;
    using helix::printer::DeviceAction;

    // A copy taken under mutex_: every status frame rewrites the member.
    const auto p = print_preferences();
    std::vector<DeviceAction> out;

    auto add_toggle = [&](const char* id, const char* label, bool value) {
        out.push_back(DeviceAction::toggle(id, label, kPrintPrefsSection, value));
    };

    // Only settings the firmware has reported become actions: a toggle whose
    // state is unknown renders off and invites "changing" it to its own value.
    if (p.replenish_ignore_color) {
        add_toggle("snapmaker_replenish_ignore_color", TR_NOOP("Replenish ignores color"),
                   *p.replenish_ignore_color);
    }
    if (p.filament_entangle_detect) {
        add_toggle("snapmaker_entangle_detect", TR_NOOP("Detect filament tangles"),
                   *p.filament_entangle_detect);
    }
    if (p.filament_entangle_sen) {
        out.push_back(DeviceAction::dropdown("snapmaker_entangle_sen", "Tangle sensitivity",
                                             kPrintPrefsSection, {"low", "medium", "high"},
                                             std::string(*p.filament_entangle_sen)));
    }
    if (p.end_led_turn_off) {
        add_toggle("snapmaker_end_led_off", TR_NOOP("Turn LED off when the print ends"),
                   *p.end_led_turn_off);
    }
    // The firmware's list says how many heads there are; the values are the
    // saved choice, because the firmware clears its own when a print ends.
    const auto soft = soft_heads();
    const auto saved = end_unload_list(p, soft);
    for (size_t t = 0; t < saved.size(); ++t) {
        // Copy out as bool: indexing a const vector<bool> yields a standard-library
        // proxy type on some platforms, not bool, and the UI casts the value back to bool.
        const bool unload = saved[t];
        const int tool = static_cast<int>(t);
        DeviceAction a = DeviceAction::toggle("snapmaker_end_unload_t" + std::to_string(t),
                                              "Unload at end", kPrintPrefsSection, unload);
        a.slot_index = static_cast<int>(t);
        a.tool_index = tool;
        if (head_is_soft(soft, t)) {
            a.enabled = false;
            a.disable_reason = TR_NOOP("Soft filament is never unloaded");
        }
        out.push_back(std::move(a));
    }

    append_auto_load_actions(out);

    return out;
}

std::string AmsBackendSnapmaker::build_preference_gcode(const std::string& action_id,
                                                        const std::any& value) const {
    snapmaker::PrintPreferences changes;

    // A value of the wrong type reads as absent and is refused.
    if (action_id == "snapmaker_replenish_ignore_color") {
        const auto [v, err] = printer::device_action_value<bool>(value, "setting");
        if (!err) {
            return {};
        }
        changes.replenish_ignore_color = v;
    } else if (action_id == "snapmaker_entangle_detect") {
        const auto [v, err] = printer::device_action_value<bool>(value, "setting");
        if (!err) {
            return {};
        }
        changes.filament_entangle_detect = v;
    } else if (action_id == "snapmaker_end_led_off") {
        const auto [v, err] = printer::device_action_value<bool>(value, "setting");
        if (!err) {
            return {};
        }
        changes.end_led_turn_off = v;
    } else if (action_id == "snapmaker_entangle_sen") {
        const auto [v, err] = printer::device_action_value<std::string>(value, "sensitivity");
        if (!err) {
            return {};
        }
        changes.filament_entangle_sen = v;
    } else if (const auto tool = tool_from_action_id(kEndUnloadPrefix, action_id)) {
        // The command takes the whole list. The firmware's own lags a tap behind and is cleared
        // when a print ends, so the saved one is sent.
        const auto prefs = print_preferences();
        // A tool past the reported list is a stale id from before the firmware
        // reported fewer toolheads.
        if (*tool >= prefs.end_unload_filament.size()) {
            return {};
        }
        const auto [v, err] = printer::device_action_value<bool>(value, "setting");
        // The end macro skips a soft-filament head, so turning it on would
        // promise an unload that never happens.
        const auto soft = soft_heads();
        if (!err || (v && head_is_soft(soft, *tool))) {
            return {};
        }
        auto list = end_unload_list(prefs, soft);
        list[*tool] = v;
        changes.end_unload_filament = std::move(list);
    } else if (const auto head = tool_from_action_id(kAutoLoadActionPrefix, action_id)) {
        return auto_load_gcode(*head, value);
    } else {
        return {};
    }
    return snapmaker::write_print_preferences_gcode(changes);
}

AmsError AmsBackendSnapmaker::do_execute_device_action(const std::string& action_id,
                                                       const std::any& value) {
    const std::string gcode = build_preference_gcode(action_id, value);
    if (gcode.empty()) {
        return AmsErrorHelper::not_supported(action_id);
    }
    if (const auto tool = tool_from_action_id(kEndUnloadPrefix, action_id)) {
        // The saved choice is what every print start sends, so it is written
        // whether or not the firmware can take it now.
        SettingsManager::instance().set_end_of_print_unload_tool(
            static_cast<int>(*tool), printer::device_action_value<bool>(value, "setting").first);
        // The firmware refuses END_UNLOAD_FILAMENT while printing or paused
        // unless FORCE=1, which we do not pass; the next print start carries it.
        bool heads_free = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            heads_free = heads_free_locked();
        }
        if (!heads_free) {
            spdlog::info("[AMS Snapmaker] Unload at end for T{} saved; sent at the next print "
                         "start",
                         *tool);
            return AmsErrorHelper::success();
        }
    }
    return execute_gcode(gcode);
}

namespace {

/// The failure a nozzle change that was answered reports. @p reason is the
/// firmware's or the transport's words, empty when neither gave any.
AmsError nozzle_refusal(const std::string& reason) {
    AmsError error = AmsErrorHelper::command_failed(snapmaker::nozzle::kMethod, reason);
    error.user_msg = reason.empty()
                         ? std::string(lv_tr("Nozzle not changed: the printer did not confirm it"))
                         : fmt::format(fmt::runtime(lv_tr("Nozzle not changed: {}")), reason);
    error.suggestion.clear();
    return error;
}

} // namespace

AmsError AmsBackendSnapmaker::change_nozzle(const nlohmann::json& params,
                                            DeviceActionDone on_done) {
    namespace nozzle = snapmaker::nozzle;
    if (!client_) {
        return AmsErrorHelper::not_connected("No Moonraker client");
    }
    const int head = helix::json_util::safe_int(params, "extruder", -1);
    if (head < 0 || static_cast<size_t>(head) >= nozzle_change_in_flight_.size()) {
        return AmsErrorHelper::not_supported(nozzle::kMethod);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (nozzle_change_in_flight_[static_cast<size_t>(head)]) {
            return AmsErrorHelper::busy("a nozzle change");
        }
        nozzle_change_in_flight_[static_cast<size_t>(head)] = true;
    }
    emit_event(EVENT_STATE_CHANGED);
    spdlog::info("[AMS Snapmaker] Changing T{}'s nozzle: {}", head, params.dump());

    // Both callbacks run on the main thread, and not at all once the backend is gone.
    client_->send_jsonrpc(
        nozzle::kMethod, params,
        lifetime_.bg_cb("AmsBackendSnapmaker::nozzle_change.reply",
                        [this, head, params, on_done](const nlohmann::json& response) {
                            const nozzle::Reply reply = nozzle::read_reply(response);
                            finish_nozzle_change(head);
                            switch (reply.kind) {
                            case nozzle::ReplyKind::Accepted:
                                spdlog::info("[AMS Snapmaker] Nozzle change accepted for T{}",
                                             head);
                                if (on_done) {
                                    on_done(AmsErrorHelper::success());
                                }
                                break;
                            case nozzle::ReplyKind::Refused:
                                nozzle_change_failed(nozzle_refusal(reply.message), on_done);
                                break;
                            case nozzle::ReplyKind::Unexpected:
                                spdlog::warn("[AMS Snapmaker] Unexpected nozzle change reply: {}",
                                             response.dump());
                                nozzle_change_failed(nozzle_refusal({}), on_done);
                                break;
                            }
                        }),
        lifetime_.bg_cb("AmsBackendSnapmaker::nozzle_change.error",
                        [this, head, on_done](const MoonrakerError& err) {
                            finish_nozzle_change(head);
                            const bool no_answer = err.type == MoonrakerErrorType::TIMEOUT ||
                                                   err.type == MoonrakerErrorType::CONNECTION_LOST;
                            nozzle_change_failed(no_answer
                                                     ? AmsErrorHelper::timeout(nozzle::kMethod)
                                                     : nozzle_refusal(err.message),
                                                 on_done);
                        }),
        nozzle::kTimeoutMs, /*silent=*/true);
    return AmsErrorHelper::success();
}

void AmsBackendSnapmaker::finish_nozzle_change(int head) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        nozzle_change_in_flight_[static_cast<size_t>(head)] = false;
    }
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendSnapmaker::nozzle_change_failed(const AmsError& error,
                                               const DeviceActionDone& on_done) {
    if (on_done) {
        on_done(error);
    } else {
        helix::ui::notify_ams_error(error);
    }
    emit_event(EVENT_STATE_CHANGED);
}

helix::printer::EndlessSpoolCapabilities
AmsBackendSnapmaker::get_endless_spool_capabilities() const {
    using namespace helix::printer;
    // The firmware's auto-replenish picks the backup head itself; until it has
    // reported the flag, the feature's state is unknown and nothing is offered.
    const auto replenish = print_preferences().auto_replenish;
    if (!replenish) {
        return {};
    }
    return {.availability = EndlessSpoolAvailability::Available,
            .enabled = *replenish ? EndlessSpoolEnabled::On : EndlessSpoolEnabled::Off,
            .editability = EndlessSpoolEditability::ReadOnly,
            .restriction = EndlessSpoolRestriction::FirmwareManaged,
            .switchable = true};
}

AmsError AmsBackendSnapmaker::apply_endless_spool_enabled(bool enabled) {
    snapmaker::PrintPreferences changes;
    changes.auto_replenish = enabled;
    return execute_gcode(snapmaker::write_print_preferences_gcode(changes));
}

std::string AmsBackendSnapmaker::end_unload_gcode(bool print_running) const {
    // Before the firmware reports its list, neither the head count nor its support is known.
    const auto prefs = print_preferences();
    if (prefs.end_unload_filament.empty()) {
        return {};
    }
    snapmaker::PrintPreferences changes;
    changes.end_unload_filament = end_unload_list(prefs, soft_heads());
    changes.force = print_running;
    return snapmaker::write_print_preferences_gcode(changes);
}

std::string AmsBackendSnapmaker::standing_print_gcode() const {
    // A running print refuses SET_PRINT_EXTRUDER_MAP and SET_PRINT_USED_EXTRUDERS
    // outright, so only the unload choice can still be applied.
    return end_unload_gcode(/*print_running=*/true);
}

} // namespace helix

#endif // HELIX_HAS_SNAPMAKER
