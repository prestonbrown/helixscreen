// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_indx.h"

#include "ams_device_action_value.h"
#include "ams_device_sections.h"
#include "ams_error.h"
#include "ams_fault_event.h"
#include "app_constants.h"
#include "core/text_io.h"
#include "display_numbering.h"
#include "filament_op_slot_resolver.h"
#include "i_moonraker_api.h"
#include "klipper_extruder_naming.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "lvgl.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "toolchanger_addon.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <any>
#include <cmath>
#include <memory>
#include <utility>

namespace helix {

AmsBackendIndx::AmsBackendIndx(IMoonrakerAPI* api, helix::IMoonrakerClient* client)
    : AmsBackendToolChanger(api, client) {
    system_info_.type = AmsType::INDX;
    system_info_.type_name = "INDX"; // i18n: do not translate - product name
}

nlohmann::json AmsBackendIndx::required_status_objects(const helix::PrinterDiscovery& hw) {
    return indx::required_status_objects(hw);
}

void AmsBackendIndx::set_discovery(const helix::PrinterDiscovery& discovery) {
    contract_ = indx::check_contract(discovery);
    macros_set_active_spool_ = indx::macros_set_active_spool(discovery);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        offset_reader_ = tool_offsets::resolve_reader(discovery);
        offsets_readable_ = tool_offsets::reads_axis(discovery, Axis::Z);
    }
    for (int i = 0; i < indx::kMaxTools; ++i) {
        tool_macros_[static_cast<size_t>(i)] = indx::has_tool_macro(discovery, i);
    }
    tool_macros_read_ = true;

    // The swap is INDX's own T<n>/CHANGE_TOOL, never SELECT_TOOL: marking the
    // commands present gives the base the G-code-rewrite remap and park.
    toolchanger_addon::ToolCommands commands;
    commands.present = true;
    commands.provider_name = "INDX"; // i18n: do not translate - product name
    commands.select_prefix = "T";
    commands.unselect = indx::park_gcode();
    set_tool_commands(std::move(commands));

    if (!contract_.recognized) {
        spdlog::warn("{} INDX macros not recognized (missing: {}); nothing will be sent",
                     backend_log_tag(), indx::missing_text(contract_));
        size_tools(0);
        return;
    }
    spdlog::info("{} INDX macros recognized: {} tools from config, load={}, measured load={}, "
                 "own spool macros={}",
                 backend_log_tag(), indx::config_tool_count(), contract_.has_load_filament,
                 contract_.has_measured_load, macros_set_active_spool_);
    size_tools(indx::config_tool_count());
}

void AmsBackendIndx::size_tools(int count) {
    count = std::clamp(count, 0, indx::kMaxTools);
    if (count == sized_tool_count_) {
        return;
    }
    sized_tool_count_ = count;
    std::vector<std::string> names;
    for (int i = 0; i < count; ++i) {
        names.push_back(helix::ui::tool_label(i));
    }
    set_discovered_tools(std::move(names));
    std::lock_guard<std::mutex> lock(mutex_);
    if (!system_info_.units.empty()) {
        system_info_.units[0].name = "INDX"; // i18n: do not translate - product name
        // Every tool prints through the Smart Head's one extruder.
        for (auto& slot : system_info_.units[0].slots) {
            slot.extruder_name = helix::extruder_name_for_tool(0);
        }
    }
}

AmsError AmsBackendIndx::additional_start_checks() {
    // Starts with no tools on purpose: an unrecognized macro set renders its
    // error, and a config without variable_tool_count sizes on the first frame.
    return AmsErrorHelper::success();
}

void AmsBackendIndx::handle_status(const nlohmann::json& status) {
    auto update = indx::read_status(status);
    std::optional<int> resize;
    bool changed = false;
    const bool paused = update && print_paused();
    if (update) {
        std::lock_guard<std::mutex> lock(mutex_);
        const indx::Reading before = state_;
        indx::merge(state_, *update);
        changed = !(state_ == before);
        track_stop_locked(before, paused);
        changed |= apply_seat_fault_locked();
        if (contract_.recognized && update->tool_count &&
            *update->tool_count != sized_tool_count_) {
            resize = *update->tool_count;
        }
    }
    if (resize) {
        size_tools(*resize);
    }
    // After any resize, so a frame that sizes the tools also files their offsets.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        changed |= merge_offsets_locked(status);
    }
    if (!update) {
        if (changed) {
            emit_event(EVENT_STATE_CHANGED);
        }
        return;
    }
    if (!changed && !resize) {
        // Moonraker resends unchanged macro state; nothing on screen moves.
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_.active_tool) {
            const int tool = *state_.active_tool;
            if (tool < -1 || tool >= sized_tool_count_) {
                // A tool the printer has not configured: not a reading to act on.
                if (!warned_out_of_range_) {
                    spdlog::warn("{} active_tool {} is outside the {} configured tools; "
                                 "treating the mounted tool as unknown",
                                 backend_log_tag(), tool, sized_tool_count_);
                    warned_out_of_range_ = true;
                }
            } else {
                warned_out_of_range_ = false;
                toolchanger_addon::ToolReading reading;
                reading.current_tool = tool;
                apply_tool_sensor_locked(reading);
            }
        }

        std::set<int> stated;
        for (const auto& [tool, id] : update->tool_spool_ids) {
            stated.insert(tool);
        }
        if (update->tools) {
            for (int tool = 0; tool < static_cast<int>(update->tools->size()); ++tool) {
                stated.insert(tool);
            }
        }
        ingest_tool_records_locked(stated);

        if (!system_info_.units.empty()) {
            auto& slots = system_info_.units[0].slots;
            for (size_t i = 0; i < slots.size(); ++i) {
                apply_resolved_lane(slots[i], static_cast<int>(i));
            }
        }
    }
    emit_event(EVENT_STATE_CHANGED);
}

std::optional<AmsBackendIndx::MaterialWrite>
AmsBackendIndx::set_material_line_locked(int slot_index, const SlotInfo& before,
                                         const SlotInfo& info) const {
    if (!contract_.recognized || !contract_.has_set_material || !indx::screen_api(state_)) {
        return std::nullopt;
    }
    const bool color_set = ams::is_declarable_color(info.color_rgb);
    const bool color_moved =
        color_set && (before.color_rgb & 0xFFFFFFu) != (info.color_rgb & 0xFFFFFFu);
    if (info.material.empty() || (info.material == before.material && !color_moved)) {
        // Recording a tool empty changes how INDX closes the latch on it, so
        // an edit never does: that stays INDX_UNLOAD's or the user's at the printer.
        return std::nullopt;
    }
    MaterialWrite write;
    // A preset INDX knows sets the load temperature itself; any other
    // material carries the spool's own. INDX records the type upper-cased.
    std::optional<int> temp;
    if (const auto preset =
            indx::preset_for_material(info.material, state_.presets.value_or(indx::Presets{}))) {
        write.type = *preset;
    } else {
        const auto word = indx::material_word(info.material, {});
        if (!word) {
            return write; // no line: the type cannot go on one
        }
        write.type = *word;
        if (info.nozzle_print_temp() > 0) {
            temp = info.nozzle_print_temp();
        }
    }
    write.line = indx::set_material_gcode(
        slot_index, write.type,
        color_set ? std::optional<std::uint32_t>(info.color_rgb) : std::nullopt, temp);
    return write;
}

AmsError AmsBackendIndx::apply_user_edit(int slot_index, const SlotInfo& info) {
    std::optional<int> macro_link;
    std::optional<MaterialWrite> material_line;
    helix::SharedCallback<void(const MoonrakerError&)> on_refused;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const SlotInfo* slot = system_info_.get_slot_global(slot_index)) {
            on_refused = undo_edit_if_rejected(begin_edit_undo_locked(slot_index, *slot, info));
            if (!naming_load_material_) {
                material_line = set_material_line_locked(slot_index, *slot, info);
            }
        }
        const auto it = state_.tool_spool_ids.find(slot_index);
        if (it != state_.tool_spool_ids.end()) {
            macro_link = it->second;
        } else if (contract_.has_set_spool) {
            // INDX keeps the record; a tool it has never been told about holds none.
            macro_link = 0;
        }
    }
    AmsError err = AmsBackendToolChanger::apply_user_edit(slot_index, info);
    if (!err.success() && !err.partially_applied) {
        return err;
    }
    if (material_line && material_line->line.empty()) {
        // INDX takes no such type, so only its record of the tool is left as
        // it was; the rest of the edit stands.
        spdlog::warn("{} Tool {} material '{}' cannot be recorded in INDX; the edit is saved "
                     "without it",
                     backend_log_tag(), slot_index, info.material);
        if (err.success()) {
            err = AmsErrorHelper::material_not_sendable(info.material, /*rest_saved=*/true,
                                                        /*one_word=*/true);
        }
        material_line.reset();
    }
    if (material_line) {
        // The edit's echo is the type as INDX records it.
        restate_pending_as_stored(slot_index, std::nullopt, material_line->type);
        AmsError sent = execute_gcode(material_line->line, nullptr, on_refused);
        if (!sent.success()) {
            sent.partially_applied = true;
            return sent;
        }
    }
    const int link = info.spoolman_id > 0 ? info.spoolman_id : 0;
    if (!macro_link || *macro_link == link) {
        return err;
    }
    // The same two writes Mainsail's spool dialog makes for a tool, so either
    // client reads the other's link: the macro variable, then its
    // save_variables copy (t<n>__spool_id) that survives a restart. None is
    // "no spool", the variable's own default.
    if (contract_.has_set_spool) {
        AmsError sent = execute_gcode(indx::set_spool_gcode(slot_index, link), nullptr, on_refused);
        if (!sent.success()) {
            sent.partially_applied = true;
            return sent;
        }
        return err;
    }
    const std::string value = link > 0 ? std::to_string(link) : std::string("None");
    AmsError sent = execute_gcode(
        fmt::format("SET_GCODE_VARIABLE MACRO=T{} VARIABLE=spool_id VALUE={}\n"
                    "SAVE_VARIABLE VARIABLE=t{}__spool_id VALUE={}",
                    slot_index, value, slot_index, value), // DISPLAY_NUMBERING_OK: gcode names
        nullptr, on_refused);
    if (!sent.success()) {
        sent.partially_applied = true;
        return sent;
    }
    return err;
}

void AmsBackendIndx::ingest_tool_records_locked(const std::set<int>& tools) {
    for (const int tool : tools) {
        if (tool < 0 || tool >= system_info_.total_slots) {
            continue;
        }
        // One firmware reading per lane, replaced whole: the spool INDX (or a
        // T<n> macro) links and what INDX records the tool holds. A tool INDX
        // records empty states no material, so the lane record still shows.
        ams::Observation reading(ams::ObservationSource::Firmware);
        if (const auto it = state_.tool_spool_ids.find(tool); it != state_.tool_spool_ids.end()) {
            reading.spoolman_id = it->second > 0 ? it->second : 0;
        }
        if (state_.tools && tool < static_cast<int>(state_.tools->size())) {
            const indx::ToolRecord& rec = (*state_.tools)[static_cast<size_t>(tool)];
            if (!rec.material.empty()) {
                reading.material = rec.material;
            }
            if (rec.color_rgb) {
                reading.color_rgb = *rec.color_rgb;
            }
        }
        ams::ingest(lane_id(tool), reading);
    }
}

void AmsBackendIndx::track_stop_locked(const indx::Reading& before, bool paused) {
    if (live_stop_) {
        // Moved on: a tool reached or left the head, a pickup passed its
        // check, or a print started or ended. The tool change count is no
        // sign: INDX can save an earlier pickup's count after the stop.
        const bool head_moved =
            before.active_tool && state_.active_tool && *before.active_tool != *state_.active_tool;
        const bool pickup_passed = state_.last_pickup && state_.last_pickup != before.last_pickup &&
                                   state_.last_pickup->tool >= 0 && state_.last_pickup->ok;
        const bool print_edge =
            before.printing && state_.printing && *before.printing != *state_.printing;
        // The frame that carried a connect-time stop can be read before
        // the printer's own pause is; any frame after it is not.
        const bool connect_stop_unpaused = stop_from_connect_ && before.stop && !paused;
        if (head_moved || pickup_passed || print_edge || connect_stop_unpaused) {
            spdlog::info("{} INDX stop retired: {}", backend_log_tag(),
                         head_moved      ? "the tool on the head changed"
                         : pickup_passed ? "a later pickup passed its check"
                         : print_edge    ? "a print started or ended"
                                         : "it predates this connection");
            live_stop_.reset();
        }
    }
    if (!state_.stop || state_.stop == before.stop) {
        return;
    }
    const indx::StopRecord& stop = *state_.stop;
    if (stop.none()) {
        live_stop_.reset();
        return;
    }
    // The first reading on a connection can be a stop from long ago; it is
    // news only while the pause it caused still holds.
    stop_from_connect_ = !before.stop;
    if (stop_from_connect_) {
        spdlog::info("{} INDX's last stop came with the connection and stands only while the "
                     "print is paused: {}",
                     backend_log_tag(), stop.reason);
    } else {
        spdlog::warn("{} INDX stopped (check '{}', source '{}', tool {}): {}", backend_log_tag(),
                     stop.check, stop.source, stop.tool, stop.reason);
    }
    if (state_.last_pickup && state_.last_pickup->tool >= 0) {
        spdlog::info("{} Last pickup: tool {} {} {}", backend_log_tag(), state_.last_pickup->tool,
                     state_.last_pickup->ok ? "ok" : "failed", state_.last_pickup->reason);
    }
    if (state_.last_park && state_.last_park->tool >= 0) {
        spdlog::info("{} Last park: tool {} {}", backend_log_tag(), state_.last_park->tool,
                     state_.last_park->ok ? "ok" : "failed");
    }
    live_stop_ = stop;
}

bool AmsBackendIndx::apply_seat_fault_locked() {
    const bool fault = contract_.recognized && indx::fault_tool(state_) >= 0;
    if (fault) {
        const std::string detail = indx::fault_reason(state_);
        if (seat_fault_raised_ && system_info_.action == AmsAction::ERROR &&
            system_info_.operation_detail == detail) {
            return false;
        }
        if (!seat_fault_raised_) {
            spdlog::warn("{} {}", backend_log_tag(), detail);
        }
        seat_fault_raised_ = true;
        system_info_.action = AmsAction::ERROR;
        system_info_.operation_detail = detail;
        return true;
    }
    if (!seat_fault_raised_) {
        return false;
    }
    seat_fault_raised_ = false;
    spdlog::info("{} Tool fault cleared", backend_log_tag());
    if (system_info_.action == AmsAction::ERROR) {
        system_info_.action = AmsAction::IDLE;
        system_info_.operation_detail.clear();
    }
    return true;
}

bool AmsBackendIndx::merge_offsets_locked(const nlohmann::json& status) {
    if (!offsets_readable_) {
        return false;
    }
    // Absent is no news: a frame without a key keeps the value held. The
    // Suite's null is news: INDX holds no saved offset, so neither does the screen.
    bool changed = false;
    for (int tool = 0; tool < std::max(sized_tool_count_, 0); ++tool) {
        for (Axis axis : kAllAxes) {
            const auto fresh =
                tool_offsets::read_tool_offset_microns(offset_reader_, status, axis, tool, "");
            if (!fresh) {
                if (indx::screen_tool_offset_cleared(status, tool, axis_letter(axis)) &&
                    tool_offsets_um_.erase(std::make_pair(tool, axis)) > 0) {
                    changed = true;
                }
                continue;
            }
            auto [it, inserted] = tool_offsets_um_.try_emplace(std::make_pair(tool, axis), *fresh);
            if (inserted || it->second != *fresh) {
                it->second = *fresh;
                changed = true;
            }
        }
    }
    const auto global = tool_offsets::read_global_z_offset_microns(offset_reader_, status);
    if (global && global != global_z_offset_um_) {
        global_z_offset_um_ = global;
        changed = true;
    } else if (!global && global_z_offset_um_ && indx::screen_global_z_offset_cleared(status)) {
        global_z_offset_um_.reset();
        changed = true;
    }
    return changed;
}

std::string AmsBackendIndx::nozzle_heat_blocked_reason() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool tool_known =
        state_.active_tool && *state_.active_tool >= 0 && *state_.active_tool < sized_tool_count_;
    // INDX's hint first, for the mounted tool where INDX names it, then the
    // rule INDX's own M104 applies: the hint is silent while INDX does not
    // know what is on the head, and INDX Macros has no hint at all.
    if (const auto* heat = indx::screen_action(state_, indx::Op::Heat)) {
        const indx::ActionHint hint =
            tool_known ? indx::hint_for_tool(*heat, *state_.active_tool) : heat->hint;
        if (auto reason = indx::hint_reason(hint); !reason.empty()) {
            return reason;
        }
    }
    if (!state_.active_tool || *state_.active_tool >= sized_tool_count_) {
        // No usable reading: the macros have not said what is on the head, or
        // named a tool this printer does not have.
        return {};
    }
    return indx::heat_blocked_reason(*state_.active_tool,
                                     state_.no_heat_tools.value_or(std::set<int>{}));
}

std::optional<std::string> AmsBackendIndx::nozzle_target_gcode(const std::string& heater,
                                                               double celsius) const {
    // Turning the heater off, or a target that rounds to off, goes through no
    // rule that could refuse it.
    if (!std::isfinite(celsius) || std::lround(celsius) <= 0 ||
        heater != helix::extruder_name_for_tool(0)) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const indx::ScreenAction* heat = indx::screen_action(state_, indx::Op::Heat);
    if (!contract_.recognized || heat == nullptr) {
        return std::nullopt;
    }
    // The user already chose this target, so INDX's confirmed line when it
    // publishes one. Whether INDX's plain heat line asks a question of its own
    // is pending Bondtech's confirmation.
    const std::string& tmpl = heat->confirmed ? *heat->confirmed : heat->cmd;
    if (tmpl.find("{temp}") == std::string::npos) {
        // A line that does not carry the target cannot set it.
        spdlog::warn("{} INDX heat action '{}' names no {{temp}}; heating with the heater command",
                     backend_log_tag(), tmpl);
        return std::nullopt;
    }
    indx::ActionParams params;
    params.temp = static_cast<int>(std::lround(celsius));
    if (state_.active_tool && *state_.active_tool >= 0 && *state_.active_tool < sized_tool_count_) {
        params.tool = *state_.active_tool;
    }
    auto line = screen_line_locked(indx::Op::Heat, params, /*user_asked=*/true);
    if (line && !line->empty()) {
        spdlog::info("{} Nozzle target {}: {}", backend_log_tag(), *params.temp, *line);
    }
    return line;
}

bool AmsBackendIndx::print_paused() const {
    return api_ && api_->printer_state().print_state().get_print_lifecycle() == PrintState::Paused;
}

namespace {

/// Why a swap is refused while a print is paused: the print resumes with
/// whatever nozzle is mounted.
std::string paused_swap_reason() {
    return lv_tr("Resuming would print with a different nozzle. Change tools after the print.");
}

} // namespace

std::string AmsBackendIndx::motion_blocked_reason() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return indx::motion_blocked_reason(contract_, state_);
}

void AmsBackendIndx::refresh_translated_texts() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (seat_fault_raised_ && system_info_.action == AmsAction::ERROR) {
        system_info_.operation_detail = indx::fault_reason(state_);
    }
}

std::optional<helix::ErrorEvent> AmsBackendIndx::current_error() const {
    const bool paused = print_paused();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!contract_.recognized) {
        return helix::make_ams_fault_event(
            helix::ErrorSource::TOOLCHANGER, lv_tr("INDX macros not recognized"),
            fmt::format(fmt::runtime(lv_tr("This printer's INDX macros are missing: {}")),
                        indx::missing_text(contract_)),
            {});
    }
    if (state_.seat_suspect.value_or(-1) >= 0) {
        return helix::make_ams_fault_event(
            helix::ErrorSource::TOOLCHANGER, lv_tr("Tool may be half seated"),
            indx::seat_fault_reason(state_), build_recovery_actions());
    }
    if (indx::fault_tool(state_) >= 0) {
        return helix::make_ams_fault_event(helix::ErrorSource::TOOLCHANGER,
                                           lv_tr("Check the tool on the head"),
                                           indx::fault_reason(state_), build_recovery_actions());
    }
    if (live_stop_ && (paused || !stop_from_connect_)) {
        // INDX's own sentence; an extension that stopped it is named first.
        const indx::StopRecord& stop = *live_stop_;
        std::string detail = stop.reason;
        if (detail.empty() && state_.last_pickup && state_.last_pickup->tool == stop.tool &&
            !state_.last_pickup->ok) {
            detail = state_.last_pickup->reason;
        }
        if (detail.empty()) {
            detail = lv_tr("INDX stopped without saying why. Check the console.");
        }
        if (!stop.source.empty() && stop.source != "indx") {
            detail = fmt::format("{}: {}", stop.source, detail);
        }
        helix::ErrorEvent e = helix::make_ams_fault_event(helix::ErrorSource::TOOLCHANGER,
                                                          lv_tr("INDX stopped"), detail, {});
        e.raw_detail = stop.reason;
        return e;
    }
    return std::nullopt;
}

std::vector<helix::RecoveryAction> AmsBackendIndx::build_recovery_actions() const {
    const int tool = indx::fault_tool(state_);
    const bool offered =
        indx::offers(state_, indx::Op::SeatByHand, contract_.has_manual_tool_recovery) &&
        indx::offers(state_, indx::Op::ReleaseByHand, contract_.has_manual_tool_recovery);
    if (!offered || tool < 0) {
        return {};
    }
    // Each button asks first, so the release skips INDX's own question.
    const auto seat_line =
        screen_line_locked(indx::Op::SeatByHand, {tool, {}, {}, {}}, /*user_asked=*/true);
    const auto release_line = screen_line_locked(indx::Op::ReleaseByHand, {}, /*user_asked=*/true);
    if ((seat_line && seat_line->empty()) || (release_line && release_line->empty())) {
        return {};
    }
    // Both are hands-on: the user holds the tool while the latch moves.
    helix::RecoveryAction seat;
    seat.label = lv_tr("Tool is seated");
    seat.gcode = seat_line.value_or(indx::manual_seat_gcode(tool));
    seat.log_tag = "indx::manual_tool_seat";
    seat.style = "primary";
    seat.confirm_message = indx::seat_confirm_message(tool);

    helix::RecoveryAction remove;
    remove.label = lv_tr("Remove tool");
    remove.gcode = release_line.value_or(indx::manual_remove_gcode());
    remove.log_tag = "indx::manual_tool_remove";
    remove.style = "danger";
    remove.confirm_message = indx::remove_confirm_message(tool);
    return {seat, remove};
}

HeadFilamentOps AmsBackendIndx::head_filament_ops(int head) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return head_filament_ops_locked(head);
}

std::optional<std::string> AmsBackendIndx::screen_line_locked(indx::Op op,
                                                              const indx::ActionParams& params,
                                                              bool user_asked) const {
    const indx::ScreenAction* action = indx::screen_action(state_, op);
    if (action == nullptr) {
        return std::nullopt;
    }
    auto line = indx::action_line(*action, params, user_asked);
    if (!line) {
        spdlog::warn("{} INDX action '{}' could not be filled; nothing sent", backend_log_tag(),
                     user_asked && action->confirmed ? *action->confirmed : action->cmd);
        return std::string();
    }
    return line;
}

bool AmsBackendIndx::unload_is_manual() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return indx::screen_action(state_, indx::Op::Unload) == nullptr;
}

HeadFilamentOps AmsBackendIndx::head_filament_ops_locked(int head) const {
    HeadFilamentOps ops;
    ops.unload = FilamentOpSupport::Manual;
    ops.unload_reason = lv_tr("Pick up the tool, heat it, and pull the filament out");
    if (indx::screen_action(state_, indx::Op::Unload) != nullptr) {
        ops.unload = FilamentOpSupport::Automatic;
        ops.unload_reason.clear();
    }
    const bool no_heat = state_.no_heat_tools && state_.no_heat_tools->count(head) > 0;
    if (no_heat) {
        // Shown beside the tool's own name (a picker row, a slot's menu), so
        // it does not repeat it.
        const std::string reason = lv_tr("No hotend");
        ops.load = FilamentOpSupport::Unavailable;
        ops.load_reason = reason;
        ops.unload = FilamentOpSupport::Unavailable;
        ops.unload_reason = reason;
    } else if (!indx::offers(state_, indx::Op::Load, contract_.has_load_filament)) {
        ops.load = FilamentOpSupport::Manual;
        ops.load_reason = lv_tr("This printer has no INDX LOAD_FILAMENT macro");
    }
    return ops;
}

int AmsBackendIndx::max_heads_per_filament_op() const {
    if (!contract_.has_load_filament) {
        return 1;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return std::max(sized_tool_count_, 1);
}

std::vector<AmsBackend::FeedSlotSignal> AmsBackendIndx::feed_slot_signals() const {
    std::lock_guard<std::mutex> lock(mutex_);
    FeedSlotSignal signal{"save_variables", {"variables", "active_tool"}, {}};
    for (int tool = 0; tool < sized_tool_count_; ++tool) {
        signal.value_slots.emplace_back(std::to_string(tool), tool);
    }
    if (signal.value_slots.empty()) {
        return {};
    }
    return {signal};
}

AmsError AmsBackendIndx::do_change_tool(int tool_number) {
    std::optional<std::string> screen_cmd;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        AmsError slot_valid = validate_slot_index_locked(tool_number);
        if (!slot_valid) {
            return slot_valid;
        }
        const std::string blocked =
            indx::motion_blocked_reason(contract_, state_, indx::Op::Change, tool_number);
        if (!blocked.empty()) {
            return AmsError(AmsResult::WRONG_STATE, "INDX tool change refused", blocked, "");
        }
        if (system_info_.current_slot == tool_number) {
            return AmsErrorHelper::success();
        }
        screen_cmd = screen_line_locked(indx::Op::Change, {tool_number, {}, {}, {}}, false);
    }
    if (print_paused()) {
        return AmsError(AmsResult::WRONG_STATE, "INDX tool change refused while paused",
                        paused_swap_reason(), "");
    }
    if (screen_cmd && screen_cmd->empty()) {
        return AmsErrorHelper::not_supported("INDX change action");
    }
    if (!screen_cmd && (!tool_macros_read_ || tool_number < 0 || tool_number >= indx::kMaxTools)) {
        return AmsErrorHelper::not_supported("INDX tool " + std::to_string(tool_number));
    }
    std::string cmd =
        screen_cmd
            ? *screen_cmd
            : indx::change_tool_gcode(tool_macros_[static_cast<size_t>(tool_number)], tool_number);
    spdlog::info("{} Changing to tool {}: {}", backend_log_tag(), tool_number, cmd);
    return dispatch_operation(std::move(cmd), AmsAction::SELECTING);
}

AmsError AmsBackendIndx::do_park_active_tool() {
    std::optional<std::string> screen_cmd;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::string blocked = indx::motion_blocked_reason(contract_, state_, indx::Op::Park);
        if (!blocked.empty()) {
            return AmsError(AmsResult::WRONG_STATE, "INDX park refused", blocked, "");
        }
        if (system_info_.current_tool < 0) {
            return AmsErrorHelper::not_loaded();
        }
        screen_cmd = screen_line_locked(indx::Op::Park, {}, false);
    }
    if (print_paused()) {
        return AmsError(AmsResult::WRONG_STATE, "INDX park refused while paused",
                        paused_swap_reason(), "");
    }
    if (screen_cmd && screen_cmd->empty()) {
        return AmsErrorHelper::not_supported("INDX park action");
    }
    std::string cmd = screen_cmd.value_or(indx::park_gcode());
    spdlog::info("{} Parking the current tool: {}", backend_log_tag(), cmd);
    return dispatch_operation(std::move(cmd), AmsAction::UNLOADING);
}

AmsError AmsBackendIndx::load_refusal_locked(int slot) const {
    AmsError slot_valid = validate_slot_index_locked(slot);
    if (!slot_valid) {
        return slot_valid;
    }
    const std::string blocked =
        indx::motion_blocked_reason(contract_, state_, indx::Op::Load, slot);
    if (!blocked.empty()) {
        return AmsError(AmsResult::WRONG_STATE, "INDX load refused", blocked, "");
    }
    if (state_.no_heat_tools && state_.no_heat_tools->count(slot) > 0) {
        // A refusal stands alone, so it names the tool.
        return AmsError(AmsResult::NOT_SUPPORTED, "INDX load unavailable",
                        indx::heat_blocked_reason(slot, {slot}), "");
    }
    const HeadFilamentOps ops = head_filament_ops_locked(slot);
    if (ops.load != FilamentOpSupport::Automatic) {
        return AmsError(AmsResult::NOT_SUPPORTED, "INDX load unavailable", ops.load_reason, "");
    }
    // LOAD_FILAMENT picks its tool up first: only the mounted one can be
    // loaded without swapping nozzles under a paused print.
    if (slot != system_info_.current_slot && print_paused()) {
        return AmsError(AmsResult::WRONG_STATE, "INDX load of a docked tool while paused",
                        paused_swap_reason(), "");
    }
    return AmsErrorHelper::success();
}

namespace {

/// The temperature a load of @p slot uses when its material names no preset.
int load_temp_c(int slot_index, const SlotInfo& slot) {
    return helix::ui::resolve_load_preheat_material(slot_index, &slot, nullptr)
        .value_or(helix::ui::PreheatTarget{app_constants::ams::kDefaultLoadPreheatTemp, ""})
        .temp_c;
}

/// Whether @p state is the INDX Suite's, which models each tool's heater from
/// the TYPE its load states.
bool load_states_type(const indx::Reading& state) {
    return state.tools.has_value() || indx::screen_api(state);
}

/// The word a Suite load of @p slot_index states as TYPE: the lane's material,
/// else INDX's record of the tool; nullopt when neither can go on a G-code line.
std::optional<std::string> load_type(int slot_index, const SlotInfo& slot,
                                     const indx::Reading& state) {
    // INDX's own word is sent as it stands: the family match that finds a
    // preset for a lane's material would rename it.
    const auto held = indx::material_word(indx::recorded_material(state, slot_index), {});
    const auto type = indx::material_word(slot.material, state.presets.value_or(indx::Presets{}));
    if (!type || (held && helix::text_io::to_upper(slot.material) == *held)) {
        return held;
    }
    return type;
}

/// The load line for @p slot of @p state; nullopt when the Suite has no TYPE to
/// be given.
///
/// INDX Macros load by LOAD_FILAMENT with the preset or a temperature. The Suite
/// gets its load action's confirmed line for an empty tool, since the user chose
/// Load here. It refuses that line for a tool with a material recorded, and
/// whether to unload first is a question the user has not been asked, so the
/// action's own line has INDX ask it. @p measure takes neither: MEASURE=1 is not
/// refused. A Suite load records its TYPE and COLOR for the tool, and records a
/// color left out as none.
std::optional<std::string> load_line(int slot_index, const SlotInfo& slot,
                                     const indx::Reading& state, bool measure = false) {
    const auto presets = state.presets.value_or(indx::Presets{});
    std::optional<std::string> line;
    if (load_states_type(state)) {
        const auto type = load_type(slot_index, slot, state);
        if (!type) {
            return std::nullopt;
        }
        const indx::ScreenAction* action = indx::screen_action(state, indx::Op::Load);
        if (!measure && action != nullptr) {
            const bool ask = !indx::recorded_material(state, slot_index).empty();
            line = indx::action_line(*action, {slot_index, *type, {}, {}},
                                     /*user_asked=*/!ask);
        }
        if (!line) {
            line = fmt::format("LOAD_FILAMENT TOOL={} TYPE={}", slot_index, *type);
        }
        if (presets.count(*type) == 0) {
            // INDX knows no temperature for a material without a preset.
            *line += fmt::format(" TEMP={}", load_temp_c(slot_index, slot));
        }
    } else {
        line = indx::load_gcode(slot_index, slot.material, load_temp_c(slot_index, slot), presets);
    }
    if (indx::screen_api(state) && ams::is_declarable_color(slot.color_rgb)) {
        *line += fmt::format(" COLOR={:06x}", slot.color_rgb & 0xFFFFFFu);
    }
    if (measure) {
        *line += " MEASURE=1";
    }
    return line;
}

/// Why a Suite load of @p slot_index with no TYPE is not sent.
AmsError no_load_material(int slot_index) {
    return AmsError(
        AmsResult::WRONG_STATE, "INDX load without a material",
        fmt::format(
            fmt::runtime(lv_tr("{} has no material set. Load it on its own to choose one.")),
            helix::ui::active_head_label_for_tool(slot_index, helix::ui::ToolLabelForm::Full)),
        "");
}

} // namespace

bool AmsBackendIndx::load_needs_material(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    // A load refused for another reason says so instead.
    if (!load_states_type(state_) || !load_refusal_locked(slot_index)) {
        return false;
    }
    const SlotInfo* lane = system_info_.get_slot_global(slot_index);
    return !load_type(slot_index, lane ? *lane : SlotInfo{}, state_);
}

AmsError AmsBackendIndx::name_load_material(int slot_index, const SlotInfo& info) {
    const SlotInfo before = get_slot_info(slot_index);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        naming_load_material_ = true;
    }
    AmsError err = commit_user_edit(slot_index, before, info);
    std::lock_guard<std::mutex> lock(mutex_);
    naming_load_material_ = false;
    return err;
}

AmsError AmsBackendIndx::do_load_filament(int slot_index) {
    std::string cmd;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (AmsError refused = load_refusal_locked(slot_index); !refused) {
            return refused;
        }
        SlotInfo slot;
        if (const SlotInfo* lane = system_info_.get_slot_global(slot_index)) {
            slot = *lane;
        }
        const auto line = load_line(slot_index, slot, state_);
        if (!line) {
            return no_load_material(slot_index);
        }
        cmd = *line;
    }
    spdlog::info("{} Loading tool {}: {}", backend_log_tag(), slot_index, cmd);
    return dispatch_operation(std::move(cmd), AmsAction::LOADING);
}

AmsError AmsBackendIndx::do_load_filament_measured(int slot_index) {
    if (!supports_measured_load()) {
        return AmsErrorHelper::not_supported("INDX measured load");
    }
    std::string cmd;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (AmsError refused = load_refusal_locked(slot_index); !refused) {
            return refused;
        }
        SlotInfo slot;
        if (const SlotInfo* lane = system_info_.get_slot_global(slot_index)) {
            slot = *lane;
        }
        const auto line = load_line(slot_index, slot, state_, /*measure=*/true);
        if (!line) {
            return no_load_material(slot_index);
        }
        cmd = *line;
    }
    spdlog::info("{} Loading and measuring tool {}: {}", backend_log_tag(), slot_index, cmd);
    return dispatch_operation(std::move(cmd), AmsAction::LOADING);
}

AmsError AmsBackendIndx::do_unload_filament(int slot_index) {
    std::optional<std::string> cmd;
    int tool = slot_index;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // An external spool (or any other negative slot but "the mounted
        // tool" and "clear the toolhead") is not INDX's: the base answers it.
        const bool mounted = tool == -1 || tool == kClearToolheadSlot;
        if (indx::screen_action(state_, indx::Op::Unload) != nullptr && (tool >= 0 || mounted)) {
            if (mounted) {
                tool = system_info_.current_slot;
            }
            if (tool < 0) {
                return AmsErrorHelper::not_loaded();
            }
            if (AmsError slot_valid = validate_slot_index_locked(tool); !slot_valid) {
                return slot_valid;
            }
            const std::string blocked =
                indx::motion_blocked_reason(contract_, state_, indx::Op::Unload, tool);
            if (!blocked.empty()) {
                return AmsError(AmsResult::WRONG_STATE, "INDX unload refused", blocked, "");
            }
            // INDX_UNLOAD picks its tool up first, which would swap nozzles
            // under a paused print.
            if (tool != system_info_.current_slot && print_paused()) {
                return AmsError(AmsResult::WRONG_STATE, "INDX unload of a docked tool while paused",
                                paused_swap_reason(), "");
            }
            // The user chose Unload here, as with Load: INDX's confirmed line,
            // so the run is the tracked operation rather than a question that
            // returns at once and leaves INDX to move after the screen is idle.
            cmd = screen_line_locked(indx::Op::Unload, {tool, {}, {}, {}}, /*user_asked=*/true);
        }
    }
    if (!cmd) {
        return AmsBackendToolChanger::do_unload_filament(slot_index);
    }
    if (cmd->empty()) {
        return AmsErrorHelper::not_supported("INDX unload action");
    }
    spdlog::info("{} Unloading tool {}: {}", backend_log_tag(), tool, *cmd);
    return dispatch_operation(std::move(*cmd), AmsAction::UNLOADING);
}

AmsError AmsBackendIndx::do_filament_batch(const std::vector<int>& slots, bool load) {
    if (!load) {
        return AmsError(AmsResult::NOT_SUPPORTED, "INDX batch unload",
                        lv_tr("Pick up the tool, heat it, and pull the filament out"), "");
    }
    if (slots.empty()) {
        return AmsErrorHelper::invalid_parameter("INDX batch load of no tools");
    }
    std::string script;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (int slot : slots) {
            if (AmsError refused = load_refusal_locked(slot); !refused) {
                return refused;
            }
            // INDX asks before it loads such a tool, one question at a time.
            if (indx::screen_action(state_, indx::Op::Load) != nullptr &&
                !indx::recorded_material(state_, slot).empty()) {
                return AmsError(AmsResult::WRONG_STATE, "INDX batch load of a recorded tool",
                                fmt::format(fmt::runtime(lv_tr(
                                                "{} already has filament recorded. Load it on its "
                                                "own.")),
                                            helix::ui::tool_label(slot)),
                                "");
            }
        }
        for (int slot : slots) {
            const SlotInfo* lane = system_info_.get_slot_global(slot);
            const auto line = load_line(slot, lane ? *lane : SlotInfo{}, state_);
            if (!line) {
                return no_load_material(slot);
            }
            script += (script.empty() ? "" : "\n") + *line;
        }
    }
    spdlog::info("{} Loading {} tools: {}", backend_log_tag(), slots.size(), script);
    return dispatch_operation(std::move(script), AmsAction::LOADING,
                              static_cast<uint32_t>(slots.size()) *
                                  IMoonrakerAPI::kAmsOperationTimeoutMs);
}

// Device actions

namespace {

constexpr const char* kSpeedModeAction = "speed_mode";
constexpr const char* kSeatByHandAction = "seat_by_hand";
constexpr const char* kCalibrateHeaterAction = "calibrate_heater";
constexpr const char* kCalibrateFanAction = "calibrate_fan";
constexpr const char* kCycleAllAction = "cycle_all";

/// The INDX Suite's actions that are plain buttons: the device action id and
/// the screen action it sends.
struct PlainAction {
    const char* id;
    indx::Op op;
};
constexpr PlainAction kPlainActions[] = {
    {"indx_setup", indx::Op::Setup},
    {"support_bundle", indx::Op::SupportBundle},
    {"indx_status", indx::Op::Status},
};

std::optional<indx::Op> plain_action_op(const std::string& action_id) {
    for (const auto& a : kPlainActions) {
        if (action_id == a.id) {
            return a.op;
        }
    }
    return std::nullopt;
}

/// "X 0.120  Y -0.045  Z 0.030 mm", each unknown axis "-"; "-" when none is known.
std::string offsets_text(const std::map<std::pair<int, Axis>, int>& offsets, int tool) {
    std::string text;
    bool any = false;
    for (Axis axis : kAllAxes) {
        auto it = offsets.find(std::make_pair(tool, axis));
        std::string value = "-";
        if (it != offsets.end()) {
            value = fmt::format("{:.3f}", it->second / 1000.0);
            any = true;
        }
        text += fmt::format("{}{} {}", text.empty() ? "" : "  ",
                            static_cast<char>(axis_letter(axis) - 'a' + 'A'), value);
    }
    return any ? text + " mm" : "-";
}

std::optional<indx::HeaterCalibration> calibration_for(const std::string& action_id) {
    if (action_id == kCalibrateHeaterAction) {
        return indx::HeaterCalibration::Heater;
    }
    if (action_id == kCalibrateFanAction) {
        return indx::HeaterCalibration::Fan;
    }
    return std::nullopt;
}

} // namespace

std::string AmsBackendIndx::flow_gcode(const std::string& action_id, bool user_asked) const {
    const auto which = calibration_for(action_id);
    const indx::Op op = which ? indx::calibration_op(*which) : indx::Op::TestAllTools;
    std::optional<std::string> screen_cmd;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        screen_cmd = screen_line_locked(op, {}, user_asked);
    }
    if (screen_cmd) {
        return *screen_cmd;
    }
    return which ? indx::calibration_gcode(*which) : indx::cycle_all_gcode();
}

double AmsBackendIndx::nozzle_target_c() const {
    if (!api_) {
        return 0.0;
    }
    return lv_subject_get_int(
               api_->printer_state().temperature_state().get_active_extruder_target_subject()) /
           10.0;
}

std::vector<helix::printer::DeviceSection> AmsBackendIndx::get_device_sections() const {
    auto sections = AmsBackendToolChanger::get_device_sections();
    const auto actions = get_device_actions();
    const auto has = [&actions](const char* section) {
        return std::any_of(actions.begin(), actions.end(),
                           [section](const auto& a) { return a.section == section; });
    };
    using helix::printer::device_section;
    if (has("speed")) {
        sections.push_back(
            device_section("speed", 0, TR_NOOP("How fast the head moves while changing tools")));
    }
    if (has("setup")) {
        sections.push_back(device_section("setup", 1, TR_NOOP("INDX's own guided setup")));
    }
    if (has("calibration")) {
        sections.push_back(
            device_section("calibration", 2, TR_NOOP("Fit the induction heater's safety model")));
    }
    if (has("maintenance")) {
        sections.push_back(
            device_section("maintenance", 3, TR_NOOP("Dock checks and diagnostics")));
    }
    if (has("tool_offsets")) {
        sections.push_back(
            device_section("tool_offsets", 4, TR_NOOP("Measured offsets, read-only")));
    }
    return sections;
}

std::vector<helix::printer::DeviceAction> AmsBackendIndx::get_device_actions() const {
    using DA = helix::printer::DeviceAction;
    auto actions = AmsBackendToolChanger::get_device_actions();
    if (!contract_.recognized) {
        return actions;
    }
    const double target_c = nozzle_target_c();
    const bool printing = print_holds_printer();

    std::lock_guard<std::mutex> lock(mutex_);
    const indx::ScreenAction* speed = indx::screen_action(state_, indx::Op::Speed);
    if (speed != nullptr && state_.speed_modes && !state_.speed_modes->empty()) {
        // INDX's own list, race included where the install has it.
        std::any current;
        std::vector<std::string> options;
        for (const auto& mode : *state_.speed_modes) {
            options.push_back(indx::speed_mode_display(mode));
            if (state_.speed_mode && helix::text_io::to_lower(*state_.speed_mode) == mode) {
                current = options.back();
            }
        }
        DA dropdown = DA::dropdown("speed_mode", "Tool change speed", "speed", options, current,
                                   "speed", "Stealth is quiet, Sport is fastest");
        dropdown.disable_reason = indx::hint_reason(speed->hint);
        dropdown.enabled = dropdown.disable_reason.empty();
        actions.push_back(std::move(dropdown));
    } else if (indx::offers(state_, indx::Op::Speed, contract_.has_speed_modes) &&
               !indx::screen_api(state_)) {
        std::any current;
        if (state_.speed_mode) {
            if (auto mode = indx::parse_speed_mode(*state_.speed_mode)) {
                current = std::string(indx::speed_mode_option(*mode));
            }
        }
        std::vector<std::string> options;
        for (auto mode : indx::kSpeedModes) {
            options.emplace_back(indx::speed_mode_option(mode));
        }
        actions.push_back(DA::dropdown("speed_mode", "Tool change speed", "speed", options, current,
                                       "speed", "Stealth is quiet, Sport is fastest"));
    }

    // One device action on the printer at a time: the rest grey until it ends.
    const std::string running_reason =
        device_action_running() ? lv_tr("Wait for the current operation to complete") : "";
    const auto gate = [&running_reason](DA& action, std::string reason) {
        action.disable_reason = reason.empty() ? running_reason : std::move(reason);
        action.enabled = action.disable_reason.empty();
    };
    const auto add_calibration = [&](indx::HeaterCalibration which, DA action) {
        if (!indx::offers(state_, indx::calibration_op(which), true)) {
            return;
        }
        // On the Suite the calibration is INDX's guided step: it may fetch a
        // tool or drive to the purge lane, and its own dialogs say so and run
        // it. The screen sends the step and leaves the rest to them.
        if (indx::screen_action(state_, indx::calibration_op(which)) == nullptr) {
            action.guided_flow = which == indx::HeaterCalibration::Heater
                                     ? "indx_heater_calibration"
                                     : "indx_fan_calibration";
        }
        gate(action, indx::calibration_blocked_reason(contract_, state_, which, target_c));
        actions.push_back(std::move(action));
    };
    add_calibration(indx::HeaterCalibration::Heater,
                    DA::button("calibrate_heater", "Calibrate heater", "calibration", "fire",
                               "Fit the heater model with the part fan off")
                        .with_machine_motion());
    add_calibration(indx::HeaterCalibration::Fan,
                    DA::button("calibrate_fan", "Calibrate part fan", "calibration", "fan",
                               "Fit how the part fan cools the nozzle")
                        .with_machine_motion());

    if (const auto* seat_action = indx::screen_action(state_, indx::Op::SeatByHand);
        seat_action != nullptr || (!indx::screen_api(state_) && contract_.has_manual_tool_seat)) {
        DA seat = DA::button("seat_by_hand", "Seat a tool by hand", "calibration", "lock",
                             "For a first Z home: claim the tool you put on the head")
                      .with_machine_motion();
        seat.guided_flow = indx::kSeatByHandFlowId;
        // Never greyed by the macro contract's faults: seating is how they get
        // unstuck. INDX's own hint (another tool on the head) still applies.
        gate(seat, seat_action != nullptr ? indx::hint_reason(seat_action->hint) : std::string());
        actions.push_back(std::move(seat));
    }

    if (indx::offers(state_, indx::Op::TestAllTools, contract_.has_cycle_all)) {
        DA cycle = DA::button("cycle_all", "Cycle every tool", "maintenance", "swap_horizontal",
                              "Pick up and park each tool in turn")
                       .with_machine_motion();
        cycle.guided_flow = "indx_cycle_all";
        gate(cycle, indx::motion_blocked_reason(contract_, state_, indx::Op::TestAllTools));
        actions.push_back(std::move(cycle));
    }

    // INDX's guided setup, support bundle and status report send INDX's line
    // and nothing more: INDX's own dialogs ask and run the rest.
    if (const auto* setup = indx::screen_action(state_, indx::Op::Setup)) {
        DA action = DA::button("indx_setup", "Run INDX setup", "setup", "cog",
                               "Docks, offsets and heater, step by step in INDX's dialogs")
                        .with_machine_motion();
        gate(action, indx::hint_reason(setup->hint));
        actions.push_back(std::move(action));
    }
    if (const auto* bundle = indx::screen_action(state_, indx::Op::SupportBundle)) {
        DA action = DA::button("support_bundle", "Save a support bundle", "maintenance", "bug",
                               "INDX gathers its logs and settings for Bondtech support");
        // Gathering logs and settings is no work for a printer mid-job.
        gate(action, printing ? AmsErrorHelper::busy_with_print().user_msg
                              : indx::hint_reason(bundle->hint));
        actions.push_back(std::move(action));
    }
    if (const auto* status = indx::screen_action(state_, indx::Op::Status)) {
        DA action = DA::button("indx_status", "Report INDX status", "maintenance", "info_outline",
                               "INDX writes its state to the console");
        gate(action, indx::hint_reason(status->hint));
        actions.push_back(std::move(action));
    }

    if (offsets_readable_) {
        for (int tool = 0; tool < std::max(sized_tool_count_, 0); ++tool) {
            DA row = DA::info("tool_offset", "Offset", "tool_offsets",
                              offsets_text(tool_offsets_um_, tool));
            row.tool_index = tool;
            actions.push_back(std::move(row));
        }
        actions.push_back(DA::info("global_z_offset", "Global Z offset", "tool_offsets",
                                   global_z_offset_um_
                                       ? fmt::format("{:.3f} mm", *global_z_offset_um_ / 1000.0)
                                       : std::string("-")));
    }
    return actions;
}

AmsError AmsBackendIndx::do_execute_device_action(const std::string& action_id,
                                                  const std::any& value) {
    if (action_id == kSeatByHandAction) {
        const auto [tool, err] = printer::device_action_value<int>(value, "tool");
        if (!err) {
            return err;
        }
        std::optional<std::string> screen_cmd;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (tool < 0 || tool >= sized_tool_count_) {
                return AmsErrorHelper::invalid_parameter("INDX tool " + std::to_string(tool));
            }
            // The guided flow asked; INDX has no line that skips its own question.
            screen_cmd =
                screen_line_locked(indx::Op::SeatByHand, {tool, {}, {}, {}}, /*user_asked=*/true);
        }
        if (screen_cmd && screen_cmd->empty()) {
            return AmsErrorHelper::not_supported("INDX seat_by_hand action");
        }
        std::string cmd = screen_cmd.value_or(indx::manual_seat_gcode(tool));
        spdlog::info("{} Seating tool {} by hand: {}", backend_log_tag(), tool, cmd);
        return execute_gcode(cmd);
    }
    if (action_id == kSpeedModeAction) {
        const auto [text, err] = printer::device_action_value<std::string>(value, "speed mode");
        if (!err) {
            return err;
        }
        std::optional<std::string> screen_cmd;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (const auto* speed = indx::screen_action(state_, indx::Op::Speed)) {
                const std::string mode = helix::text_io::to_lower(text);
                const auto& modes = state_.speed_modes.value_or(std::vector<std::string>{});
                if (std::find(modes.begin(), modes.end(), mode) == modes.end()) {
                    return AmsErrorHelper::invalid_parameter("INDX speed mode '" + text + "'");
                }
                if (auto reason = indx::hint_reason(indx::hint_for_mode(*speed, mode));
                    !reason.empty()) {
                    return AmsError(AmsResult::WRONG_STATE, "INDX speed mode refused", reason, "");
                }
                // A dropdown asks nothing: race mode gets INDX's own question.
                screen_cmd =
                    screen_line_locked(indx::Op::Speed, {{}, {}, {}, mode}, /*user_asked=*/false);
            }
        }
        if (screen_cmd) {
            if (screen_cmd->empty()) {
                return AmsErrorHelper::not_supported("INDX speed action");
            }
            spdlog::info("{} Speed mode: {}", backend_log_tag(), *screen_cmd);
            return execute_gcode(*screen_cmd);
        }
        const auto mode = indx::parse_speed_mode(text);
        if (!mode) {
            return AmsErrorHelper::invalid_parameter("INDX speed mode '" + text + "'");
        }
        spdlog::info("{} Speed mode {}", backend_log_tag(), indx::speed_mode_option(*mode));
        return execute_gcode(indx::speed_mode_gcode(*mode));
    }
    if (const auto op = plain_action_op(action_id)) {
        if (*op == indx::Op::SupportBundle && print_holds_printer()) {
            return AmsErrorHelper::busy_with_print();
        }
        // Nothing here asked, so INDX's own dialogs run.
        std::optional<std::string> cmd;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            cmd = screen_line_locked(*op, {}, /*user_asked=*/false);
        }
        if (!cmd || cmd->empty()) {
            return AmsErrorHelper::not_supported("INDX " + action_id);
        }
        spdlog::info("{} {}: {}", backend_log_tag(), action_id, *cmd);
        return execute_gcode(*cmd);
    }
    if (action_id == kCycleAllAction || calibration_for(action_id)) {
        // Untracked: nothing here asked, so INDX's own question runs.
        const std::string cmd = flow_gcode(action_id, /*user_asked=*/false);
        if (cmd.empty()) {
            return AmsErrorHelper::not_supported("INDX " + action_id);
        }
        return execute_gcode(cmd);
    }
    return AmsBackendToolChanger::do_execute_device_action(action_id, value);
}

AmsError AmsBackendIndx::do_run_device_action(const std::string& action_id, const std::any& value,
                                              DeviceActionDone on_done) {
    if (action_id != kCycleAllAction && !calibration_for(action_id)) {
        return AmsBackendToolChanger::do_run_device_action(action_id, value, std::move(on_done));
    }
    // The guided flow asked first.
    const std::string cmd = flow_gcode(action_id, /*user_asked=*/true);
    if (cmd.empty()) {
        return AmsErrorHelper::not_supported("INDX " + action_id);
    }
    if (!begin_tracked_run()) {
        return AmsErrorHelper::busy("a device action");
    }
    spdlog::info("{} Running {} (tracked)", backend_log_tag(), cmd);
    emit_event(EVENT_STATE_CHANGED);
    // The macros home themselves. Both answers arrive on the main thread,
    // behind the backend's lifetime token, so `this` is alive when they run.
    auto done = std::make_shared<DeviceActionDone>(std::move(on_done));
    AmsError sent = ensure_homed_then(
        cmd,
        [this, done]() {
            end_tracked_run();
            emit_event(EVENT_STATE_CHANGED);
            if (*done) {
                (*done)(AmsErrorHelper::success());
            }
        },
        [this, done, cmd](const MoonrakerError& err) {
            end_tracked_run();
            emit_event(EVENT_STATE_CHANGED);
            if (!*done) {
                return;
            }
            // No answer is not a failure: the macro may still be running.
            if (err.type == MoonrakerErrorType::TIMEOUT ||
                err.type == MoonrakerErrorType::CONNECTION_LOST) {
                (*done)(AmsErrorHelper::timeout(cmd));
                return;
            }
            // Klipper's own words, so a screen tracking the run can say why.
            AmsError failed = AmsErrorHelper::command_failed(cmd, err.message);
            failed.user_msg = err.localized_message();
            (*done)(failed);
        },
        indx::kCalibrationTimeoutMs, /*skip_homing=*/true, /*silent=*/true,
        /*caller_surfaces_errors=*/false);
    if (!sent) {
        end_tracked_run();
    }
    return sent;
}

// Edit follow-up: the heater model after a material edit

AmsError AmsBackendIndx::follow_up_refusal_locked(int slot_index, const SlotInfo& before,
                                                  const SlotInfo& after, std::string& preset_key,
                                                  indx::FilamentPreset& values) const {
    const auto refuse = [](const char* why) {
        return AmsError(AmsResult::WRONG_STATE, std::string("INDX heater model update: ") + why,
                        lv_tr("Not available now"), "");
    };
    if (!contract_.recognized || !contract_.has_set_tool_filament) {
        return AmsErrorHelper::not_supported("SET_TOOL_FILAMENT");
    }
    if (AmsError slot_valid = validate_slot_index_locked(slot_index); !slot_valid) {
        return slot_valid;
    }
    const auto presets = state_.presets.value_or(std::map<std::string, indx::FilamentPreset>{});
    const auto preset = indx::preset_for_material(after.material, presets);
    if (!preset) {
        return AmsErrorHelper::invalid_parameter("material '" + after.material + "'");
    }
    if (indx::preset_for_material(before.material, presets) == preset) {
        return refuse("the preset did not change");
    }
    if (state_.no_heat_tools && state_.no_heat_tools->count(slot_index) > 0) {
        return refuse("the tool has no hotend");
    }
    // SET_TOOL_FILAMENT also loads the values into the live heater model,
    // which belongs to whatever tool is on the head.
    const int mounted = state_.active_tool.value_or(-2);
    if (mounted != slot_index && mounted != -1) {
        return refuse("another tool is mounted");
    }
    const auto it = presets.find(*preset);
    if (it == presets.end()) {
        return AmsErrorHelper::invalid_parameter("material '" + after.material + "'");
    }
    preset_key = *preset;
    values = it->second;
    return AmsErrorHelper::success();
}

std::optional<EditFollowUp> AmsBackendIndx::edit_follow_up(int slot_index, const SlotInfo& before,
                                                           const SlotInfo& after) const {
    if (print_holds_printer()) {
        return std::nullopt;
    }
    std::string preset;
    indx::FilamentPreset values;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!follow_up_refusal_locked(slot_index, before, after, preset, values)) {
            return std::nullopt;
        }
    }
    EditFollowUp offer;
    offer.title = lv_tr("Update heater model?");
    offer.message = fmt::format(
        fmt::runtime(lv_tr("Update the INDX heater model too? {} now holds {}: density {:.2f}, "
                           "heat capacity {:.2f}.")),
        indx::tool_text(slot_index), preset, values.density, values.heat_capacity);
    offer.confirm_label = lv_tr("Update");
    return offer;
}

AmsError AmsBackendIndx::do_run_edit_follow_up(int slot_index, const SlotInfo& before,
                                               const SlotInfo& after) {
    std::string preset;
    indx::FilamentPreset values;
    {
        // Asked again: the head or the presets may have changed while the
        // dialog was up.
        std::lock_guard<std::mutex> lock(mutex_);
        if (AmsError refused = follow_up_refusal_locked(slot_index, before, after, preset, values);
            !refused) {
            return refused;
        }
    }
    std::string cmd = indx::set_tool_filament_gcode(slot_index, values);
    spdlog::info("{} Updating the heater model: {}", backend_log_tag(), cmd);
    return execute_gcode(cmd);
}

} // namespace helix
