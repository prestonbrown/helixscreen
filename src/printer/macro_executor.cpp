// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "macro_executor.h"

#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "core/gcode_params.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "device_display_name.h"
#include "filament_database.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "lvgl.h"
#include "moonraker_error.h"
#include "notice.h"
#include "printer_calibration_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "toolhead_homing.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "hv/json.hpp"

namespace helix {

namespace {

// Split by what the host does afterwards, because that is what the user is told.
// A restart comes back on its own; a halt sits there until someone intervenes.
const std::unordered_set<std::string> kRestartingMacros = {
    "SAVE_CONFIG",
    "FIRMWARE_RESTART",
    "RESTART",
};

const std::unordered_set<std::string> kHaltingMacros = {
    "SHUTDOWN",
    "M112",
    "EMERGENCY_STOP",
};

// Klipper's own LED commands (SET_LED) and the klipper-led_effect plugin's.
const std::unordered_set<std::string> kLedCommands = {
    "SET_LED",
    "SET_LED_EFFECT",
    "STOP_LED_EFFECTS",
};

// The union, and still the set that decides whether to confirm before running:
// both families are equally worth a confirmation, they differ only in what is
// said once the rpc comes back dropped.
const std::unordered_set<std::string> kDangerousMacros = [] {
    std::unordered_set<std::string> all = kRestartingMacros;
    all.insert(kHaltingMacros.begin(), kHaltingMacros.end());
    return all;
}();

/// Commands a macro body issues, uppercased, in command position only.
///
/// Command position is what keeps this honest: ZMOD's own SAVE_CONFIG override
/// carries `RESPOND PREFIX="info" MSG="SAVE_CONFIG..."`, and a body scan that
/// matched anywhere would read that line as a config save. So: skip comments,
/// step over any leading Jinja tag, and take the first token of what is left.
/// Plain string walking rather than std::regex, which overflows the stack on
/// the MIPS targets (same constraint MacroFanAnalyzer works under).
std::vector<std::string> command_tokens(const std::string& gcode) {
    std::vector<std::string> tokens;
    size_t line_start = 0;
    while (line_start <= gcode.size()) {
        size_t line_end = gcode.find('\n', line_start);
        if (line_end == std::string::npos) {
            line_end = gcode.size();
        }
        size_t pos = line_start;
        // Step over leading whitespace and any number of Jinja tags, so
        // `{% if x %} SAVE_CONFIG {% endif %}` still reports SAVE_CONFIG.
        while (pos < line_end) {
            while (pos < line_end && std::isspace(static_cast<unsigned char>(gcode[pos]))) {
                pos++;
            }
            if (pos + 1 < line_end && gcode[pos] == '{' &&
                (gcode[pos + 1] == '%' || gcode[pos + 1] == '#')) {
                size_t close = gcode.find('}', pos);
                if (close == std::string::npos || close >= line_end) {
                    pos = line_end; // Tag spans lines; nothing callable here.
                    break;
                }
                pos = close + 1;
                continue;
            }
            break;
        }
        if (pos < line_end && gcode[pos] != '#' && gcode[pos] != ';' && gcode[pos] != '{') {
            size_t tok_end = pos;
            while (tok_end < line_end &&
                   !std::isspace(static_cast<unsigned char>(gcode[tok_end]))) {
                tok_end++;
            }
            tokens.push_back(helix::text_io::to_upper(gcode.substr(pos, tok_end - pos)));
        }
        line_start = line_end + 1;
    }
    return tokens;
}

} // namespace

std::string build_macro_gcode(const std::string& macro_name, const MacroParamResult& result) {
    std::string gcode;
    for (const auto& [key, value] : result.variables) {
        std::string var_lower = key;
        var_lower = helix::text_io::to_lower(var_lower);
        gcode += "SET_GCODE_VARIABLE MACRO=" + macro_name + " VARIABLE=" + var_lower +
                 " VALUE=" + value + "\n";
    }

    gcode += macro_name;
    for (const auto& [key, value] : result.params) {
        const auto arg = helix::gcode::gcode_param_arg(macro_name, key, value);
        if (!arg) {
            spdlog::warn("[MacroExecutor] Skipping {}={} for {}: a traditional command takes "
                         "only a number",
                         key, value, macro_name);
            continue;
        }
        gcode += " " + *arg;
    }

    return gcode;
}

namespace {

/// One gcode send that runs @p macro_name, with the reporting every macro send shares.
MachineGcode macro_gcode_command(const std::string& macro_name, const MacroParamResult& result,
                                 const PrinterDiscovery& hw) {
    MachineGcode cmd;
    cmd.gcode = build_macro_gcode(macro_name, result);
    cmd.log_name = macro_name;
    cmd.display_name = helix::get_display_name(macro_name, helix::DeviceType::MACRO);
    // Resolved before the send, not inside the callback: the callback runs on
    // the WebSocket thread, and PrinterDiscovery is not ours to read from there.
    cmd.host_effect = macro_host_effect(macro_name, hw);
    return cmd;
}

} // namespace

void execute_machine_gcode(IMoonrakerAPI* api, const MachineGcode& cmd, const char* caller_tag) {
    if (!api) {
        spdlog::warn("{} No API available — cannot execute {}", caller_tag, cmd.log_name);
        if (cmd.on_finished) {
            cmd.on_finished();
        }
        return;
    }
    spdlog::info("{} Executing: {}", caller_tag, cmd.gcode);

    const std::string gcode = cmd.gcode;
    const std::string macro_copy = cmd.log_name;
    const std::string tag_copy = caller_tag;
    const std::string display_name = cmd.display_name;
    const MacroHostEffect host_effect = cmd.host_effect;
    const auto finished = [on_finished = cmd.on_finished]() {
        if (on_finished) {
            helix::ui::queue_update("macro_executor::on_finished", on_finished);
        }
    };
    api->execute_gcode(
        gcode,
        [tag_copy, macro_copy, display_name, finished]() {
            spdlog::info("{} {} executed successfully", tag_copy, macro_copy);
            std::string msg = display_name + " sent";
            helix::ui::queue_update("macro_executor::execute_macro_gcode", [msg]() {
                publish_notice({NoticeSeverity::SUCCESS, msg, 2000});
            });
            finished();
        },
        [api, tag_copy, macro_copy, display_name, host_effect, long_running = cmd.long_running,
         finished](const MoonrakerError& err) {
            finished();
            const MacroFailureReport report = classify_macro_rpc_failure(host_effect, err);
            if (report == MacroFailureReport::ExpectedHalt) {
                // The macro did what it said: the printer is stopped. Absorbed
                // like a restart, but WITHOUT begin_expected_klippy_restart() -
                // that suppresses the recovery dialog, and a halted printer needs
                // it promptly. No toast either; the dialog is a full-screen modal
                // that says more than a 3s INFO line could, and says it about a
                // machine that is not coming back on its own.
                spdlog::info("{} {} halted the host, so its rpc was dropped ({}) - "
                             "leaving the recovery dialog to report it",
                             tag_copy, macro_copy, err.message);
                return;
            }
            if (report == MacroFailureReport::ExpectedRestart) {
                spdlog::info("{} {} restarted the host, so its rpc was dropped ({}) - "
                             "reporting the restart rather than a failure",
                             tag_copy, macro_copy, err.message);
                // Armed HERE rather than before the send, because this is when
                // the restart actually happens. The suppression window is 15s
                // and a wrapping macro can run for minutes (a full bed level),
                // so arming it at send time would have expired long before
                // Klipper went down and suppressed nothing. Also completes the
                // contract: the klippy-READY observer says "Printer ready" when
                // it comes back, and the recovery dialog still appears if it
                // does not.
                publish_ui_request({UiRequestKind::ExpectKlippyRestart, -1, api});
                return;
            }
            // A long macro's limit expiring with the printer still busy is the
            // macro still running. The busy flag is a subject, so it is read
            // on the main thread, where the notice would be published.
            const bool timed_out = long_running && err.type == MoonrakerErrorType::TIMEOUT;
            spdlog::log(timed_out ? spdlog::level::warn : spdlog::level::err, "{} {} {}: {}",
                        tag_copy, macro_copy, timed_out ? "reached its time limit" : "failed",
                        err.message);
            std::string msg = display_name + " failed";
            helix::ui::queue_update(
                "macro_executor::execute_macro_gcode", [msg, tag_copy, macro_copy, timed_out]() {
                    if (timed_out &&
                        lv_subject_get_int(get_printer_state()
                                               .calibration_state()
                                               .get_idle_timeout_printing_subject()) == 1) {
                        spdlog::info("{} {} is still running past its limit", tag_copy, macro_copy);
                        return;
                    }
                    publish_notice({NoticeSeverity::ERROR, msg, 4000});
                });
        },
        cmd.timeout_ms ? cmd.timeout_ms : IMoonrakerAPI::kMacroTimeoutMs);
}

void execute_macro_gcode(IMoonrakerAPI* api, const std::string& macro_name,
                         const MacroParamResult& result, const char* caller_tag,
                         const PrinterDiscovery& hw) {
    execute_machine_gcode(api, macro_gcode_command(macro_name, result, hw), caller_tag);
}

void start_calibration_gcode(IMoonrakerAPI* api, const MachineGcode& cmd, bool needs_home,
                             const char* caller_tag) {
    // A print can start while a confirmation is open (Mainsail, the job queue).
    if (lv_subject_get_int(
            get_printer_state().print_state().get_machine_motion_blocked_subject()) != 0) {
        publish_notice({NoticeSeverity::WARNING, lv_tr("Cannot calibrate while printing"), 3000});
        if (cmd.on_finished) {
            cmd.on_finished();
        }
        return;
    }
    if (!api) {
        spdlog::warn("{} No API available — cannot start {}", caller_tag, cmd.log_name);
        if (cmd.on_finished) {
            cmd.on_finished();
        }
        return;
    }
    if (!needs_home) {
        execute_machine_gcode(api, cmd, caller_tag);
        return;
    }
    // The homing continuation can outlive any caller, so it is owned here.
    static AsyncLifetimeGuard homing_lifetime;
    const std::string tag = caller_tag;
    ensure_homed_then(
        api, homing_lifetime, [api, cmd, tag]() { execute_machine_gcode(api, cmd, tag.c_str()); },
        [cmd, tag](const MoonrakerError& err) {
            spdlog::error("{} Homing before {} failed: {}", tag, cmd.log_name, err.message);
            publish_notice({NoticeSeverity::ERROR, cmd.display_name + " failed", 4000});
            if (cmd.on_finished) {
                cmd.on_finished();
            }
        });
}

MaterialPreheatPlan plan_material_preheat(const filament::MaterialOverride* override,
                                          const PrinterDiscovery& hw, PrintState lifecycle) {
    if (!override || !override->names_a_macro()) {
        return {MaterialPreheatMode::TEMPERATURES, ""};
    }
    const std::string& macro = *override->preheat_macro;
    // Until the printer reports its objects, an empty macro list is no
    // observation: the preset cannot be judged yet.
    if (!hw.objects_reported()) {
        return {MaterialPreheatMode::MACRO_UNCONFIRMED, macro};
    }
    if (!hw.has_macro(macro)) {
        return {MaterialPreheatMode::MACRO_MISSING, macro};
    }
    if (job_holds_machine(lifecycle)) {
        return {MaterialPreheatMode::MACRO_HELD_BY_JOB, macro};
    }
    return {override->macro_heats() ? MaterialPreheatMode::MACRO_ONLY
                                    : MaterialPreheatMode::TEMPERATURES_THEN_MACRO,
            macro};
}

namespace {

/// The preheat macros sent and not yet answered, each under the number of
/// the send that put it there. UI thread only.
std::unordered_map<std::string, uint64_t>& preheat_macros_in_flight() {
    static std::unordered_map<std::string, uint64_t> in_flight;
    return in_flight;
}

} // namespace

void MaterialPreheatTestAccess::forget_macros_in_flight() {
    preheat_macros_in_flight().clear();
}

void execute_material_preheat(IMoonrakerAPI* api, const MaterialPreheatPlan& plan,
                              const std::function<void()>& set_temperatures, const char* caller_tag,
                              const PrinterDiscovery& hw) {
    if (!api) {
        spdlog::warn("{} No API available — cannot preheat material", caller_tag);
        return;
    }

    const bool sends_macro = plan.mode == MaterialPreheatMode::MACRO_ONLY ||
                             plan.mode == MaterialPreheatMode::TEMPERATURES_THEN_MACRO;
    // A tap while the macro is still running would send it a second time. The
    // hold lasts until the send is over: at the pre-start limit, twenty
    // minutes, it lifts even if the macro is still running, and a tap after
    // that sends the macro again.
    uint64_t send = 0;
    if (sends_macro && preheat_macros_in_flight().count(plan.macro) != 0) {
        spdlog::info("{} Preheat macro '{}' is still running; not sent again", caller_tag,
                     plan.macro);
        return;
    }
    if (sends_macro) {
        static uint64_t sends = 0;
        send = ++sends;
        preheat_macros_in_flight().emplace(plan.macro, send);
    }

    switch (plan.mode) {
    case MaterialPreheatMode::TEMPERATURES:
        set_temperatures();
        return;
    case MaterialPreheatMode::MACRO_MISSING:
        spdlog::warn("{} Preheat macro '{}' is not on this printer; nothing was sent", caller_tag,
                     plan.macro);
        publish_notice(
            {NoticeSeverity::WARNING,
             fmt::format(lv_tr("Macro {} is not on this printer, so the preset did not run"),
                         plan.macro)});
        return;
    case MaterialPreheatMode::MACRO_UNCONFIRMED:
        spdlog::info("{} Preheat macro '{}' not judged yet: the printer has not reported its "
                     "objects; nothing was sent",
                     caller_tag, plan.macro);
        publish_notice({NoticeSeverity::WARNING, lv_tr("Printer is not ready")});
        return;
    case MaterialPreheatMode::MACRO_HELD_BY_JOB:
        spdlog::info("{} Preheat macro '{}' not sent: a job holds the machine", caller_tag,
                     plan.macro);
        set_temperatures();
        publish_notice(
            {NoticeSeverity::INFO, lv_tr("Macro skipped while a job holds the printer"), 3000});
        return;
    case MaterialPreheatMode::TEMPERATURES_THEN_MACRO:
        set_temperatures();
        break;
    case MaterialPreheatMode::MACRO_ONLY:
        break;
    }
    MachineGcode cmd = macro_gcode_command(plan.macro, MacroParamResult{}, hw);
    cmd.timeout_ms = IMoonrakerAPI::kPreStartMacroTimeoutMs;
    cmd.long_running = true;
    // The send is over, however it ended: the macro may be sent again.
    cmd.on_finished = [macro = plan.macro, send]() {
        auto& in_flight = preheat_macros_in_flight();
        if (const auto it = in_flight.find(macro); it != in_flight.end() && it->second == send) {
            in_flight.erase(it);
        }
    };
    execute_machine_gcode(api, cmd, caller_tag);
    spdlog::info("{} Preheat via macro '{}' (handles_heating={})", caller_tag, plan.macro,
                 plan.mode == MaterialPreheatMode::MACRO_ONLY);
}

const std::unordered_set<std::string>& dangerous_command_names() {
    return kDangerousMacros;
}

namespace {

/// The call-graph walk both public analyzers share, seeded with whichever
/// command family is being looked for. One body, so the restart and halt answers
/// cannot drift in how they propagate.
std::unordered_set<std::string>
analyze_macros_reaching(const nlohmann::json& config_settings,
                        const std::unordered_set<std::string>& seed) {
    std::unordered_set<std::string> flagged;
    if (!config_settings.is_object()) {
        return flagged;
    }

    static constexpr const char* PREFIX = "gcode_macro ";
    static constexpr size_t PREFIX_LEN = 12; // strlen(PREFIX)
    std::unordered_map<std::string, std::vector<std::string>> calls;

    for (const auto& [section, values] : config_settings.items()) {
        if (section.rfind(PREFIX, 0) != 0 || !values.is_object()) {
            continue;
        }
        const auto gcode = helix::json_util::read_field<std::string>(values, "gcode");
        if (!gcode) {
            continue;
        }
        std::string name = helix::text_io::to_upper(section.substr(PREFIX_LEN));
        std::vector<std::string> tokens = command_tokens(*gcode);
        for (const auto& token : tokens) {
            if (seed.count(token) > 0) {
                flagged.insert(name);
                break;
            }
        }
        calls.emplace(std::move(name), std::move(tokens));
    }

    // Propagate: calling a flagged macro flags the caller. Iterate to a
    // fixpoint rather than recursing - mutual recursion between macros is legal
    // config, it only fails when Klipper runs it, and a DFS would not return.
    // Each round can only add, so the chain length bounds the rounds.
    for (size_t round = 0; round <= calls.size(); ++round) {
        bool changed = false;
        for (const auto& [name, tokens] : calls) {
            if (flagged.count(name) > 0) {
                continue;
            }
            for (const auto& token : tokens) {
                if (flagged.count(token) > 0) {
                    flagged.insert(name);
                    changed = true;
                    break;
                }
            }
        }
        if (!changed) {
            break;
        }
    }

    return flagged;
}

} // namespace

std::unordered_set<std::string>
analyze_host_restarting_macros(const nlohmann::json& config_settings) {
    return analyze_macros_reaching(config_settings, kRestartingMacros);
}

std::unordered_set<std::string> analyze_host_halting_macros(const nlohmann::json& config_settings) {
    return analyze_macros_reaching(config_settings, kHaltingMacros);
}

std::unordered_set<std::string> analyze_led_driving_macros(const nlohmann::json& config_settings) {
    return analyze_macros_reaching(config_settings, kLedCommands);
}

const std::unordered_set<std::string>& host_restarting_command_names() {
    return kRestartingMacros;
}

const std::unordered_set<std::string>& host_halting_command_names() {
    return kHaltingMacros;
}

bool is_dangerous_macro(const std::string& name) {
    return kDangerousMacros.count(helix::text_io::to_upper(name)) > 0;
}

bool is_dangerous_macro(const std::string& name, const PrinterDiscovery& hw) {
    return is_dangerous_macro(name) || hw.macro_restarts_host(name);
}

namespace {

/// @p req's known_values plus its tool, under each parameter that picks one.
std::map<std::string, std::string> known_with_tool(const CachedMacroInfo& cached,
                                                   const MacroRunRequest& req) {
    std::map<std::string, std::string> known = req.known_values;
    if (req.tool_number) {
        for (const auto& param : cached.params) {
            if (selects_tool(param)) {
                known.insert_or_assign(param.name, std::to_string(*req.tool_number));
            }
        }
    }
    return known;
}

/// Params a plain run (no param modal) sends: the saved values overlaid by the
/// caller's known_values — the computed one wins where both name a parameter —
/// each filtered to the names this macro declares. Saved and known keys are
/// spelled the way the macro declares them, so an exact-name match is the
/// filter; undeclared names belong to some other macro's signature. An
/// UNKNOWN macro declares nothing to filter by, so it sends its saved values
/// as typed and no known_values: those were computed for a declared name.
std::map<std::string, std::string> plain_run_params(const CachedMacroInfo& cached,
                                                    const MacroRunRequest& req) {
    std::map<std::string, std::string> out;
    if (cached.knowledge == MacroParamKnowledge::UNKNOWN) {
        // Nothing to filter against: the user typed these for this macro.
        return req.saved_values;
    }
    if (cached.knowledge != MacroParamKnowledge::KNOWN_PARAMS) {
        return out;
    }
    const auto known_values = known_with_tool(cached, req);
    for (const auto& param : cached.params) {
        if (auto it = req.saved_values.find(param.name); it != req.saved_values.end()) {
            out.emplace(param.name, it->second);
        }
        if (auto it = known_values.find(param.name); it != known_values.end()) {
            out.insert_or_assign(param.name, it->second);
        }
    }
    return out;
}

} // namespace

MacroRunDecision decide_macro_run(const CachedMacroInfo& cached, const MacroRunRequest& req) {
    if (req.dangerous && !req.dangerous_confirmed) {
        return {MacroRunAction::ConfirmDangerous, {}};
    }
    if (req.job_holds_machine && !req.held_job_confirmed && !req.dangerous && !req.print_control) {
        return {MacroRunAction::ConfirmHeldJob, {}};
    }

    // A click that will raise no param modal - the caller never allows one, or
    // the macro takes no parameters. A saved record rides along with the
    // caller's known_values overlaid on it (both filtered to the declared
    // names), so an ask-off filament load still heats with the temp the
    // surface computed.
    if (!req.prompt_for_params || cached.knowledge == MacroParamKnowledge::KNOWN_NO_PARAMS) {
        // A dangerous or held-job confirm already ran; a second "Run X?" on
        // top of it would ask the same question twice. The confirmed run still sends
        // the same params.
        std::map<std::string, std::string> params = plain_run_params(cached, req);
        if (req.needs_tool &&
            std::any_of(cached.params.begin(), cached.params.end(), [&](const MacroParam& p) {
                return selects_tool(p) && params.count(p.name) == 0;
            })) {
            return {MacroRunAction::NeedsTool, {}};
        }
        if (req.confirm_plain_run && !req.dangerous && !req.held_job_confirmed) {
            return {MacroRunAction::ConfirmRun, std::move(params)};
        }
        return {MacroRunAction::Run, std::move(params)};
    }

    if (cached.knowledge == MacroParamKnowledge::KNOWN_PARAMS) {
        // Only names the macro declares can be prefilled; anything else in
        // known_values or saved_values belongs to some other macro's signature.
        const auto known_values = known_with_tool(cached, req);
        std::map<std::string, std::string> known;
        std::map<std::string, std::string> prefill;
        for (const auto& param : cached.params) {
            if (auto it = known_values.find(param.name); it != known_values.end()) {
                known.emplace(param.name, it->second);
                prefill.emplace(param.name, it->second); // caller-computed wins
            } else if (auto it = req.saved_values.find(param.name); it != req.saved_values.end()) {
                prefill.emplace(param.name, it->second);
            }
        }
        // Saved values deliberately do not count toward this check: they
        // prefill the modal, they never skip it.
        if (known.size() == cached.params.size()) {
            return {MacroRunAction::Run, std::move(known)};
        }
        return {MacroRunAction::Prompt, std::move(prefill)};
    }

    return {MacroRunAction::PromptUnknown, req.saved_values};
}

bool macro_takes_saved_defaults(MacroParamKnowledge knowledge) {
    return knowledge == MacroParamKnowledge::KNOWN_PARAMS ||
           knowledge == MacroParamKnowledge::UNKNOWN;
}

void require_tool_number(std::vector<MacroParam>& params) {
    for (auto& param : params) {
        if (selects_tool(param)) {
            param.default_value.clear();
            param.default_kind = MacroDefaultKind::Absent;
            param.number_required = true;
        }
    }
}

MacroParamResult macro_param_result_from_values(const std::vector<MacroParam>& params,
                                                const std::map<std::string, std::string>& values) {
    MacroParamResult result;
    for (const auto& [name, value] : values) {
        const std::string& key = name; // a structured binding is not capturable in C++17
        const bool is_variable =
            std::any_of(params.begin(), params.end(),
                        [&](const MacroParam& p) { return p.name == key && p.is_variable; });
        if (is_variable) {
            result.variables[name] = value;
        } else {
            result.params[name] = value;
        }
    }
    return result;
}

MacroHostEffect macro_host_effect(const std::string& name, const PrinterDiscovery& hw) {
    const std::string upper = helix::text_io::to_upper(name);
    // Halts first: a macro reaching both leaves the host down, and that is the
    // answer the user has to be given.
    if (kHaltingMacros.count(upper) > 0 || hw.macro_halts_host(name)) {
        return MacroHostEffect::Halts;
    }
    if (kRestartingMacros.count(upper) > 0 || hw.macro_restarts_host(name)) {
        return MacroHostEffect::Restarts;
    }
    return MacroHostEffect::None;
}

MacroFailureReport classify_macro_rpc_failure(MacroHostEffect effect, const MoonrakerError& err) {
    if (effect == MacroHostEffect::None) {
        return MacroFailureReport::Error;
    }

    const MacroFailureReport expected = effect == MacroHostEffect::Halts
                                            ? MacroFailureReport::ExpectedHalt
                                            : MacroFailureReport::ExpectedRestart;

    switch (err.type) {
    case MoonrakerErrorType::CONNECTION_LOST:
    case MoonrakerErrorType::TIMEOUT:
    case MoonrakerErrorType::NOT_READY:
        // The socket, the reply, or Klipper itself went away. Nothing here can
        // be Klipper's opinion of the macro.
        return expected;
    default:
        break;
    }

    // Moonraker fails the pending request with 503 "Klippy Disconnected" when
    // the host it was talking to restarts, and that arrives as a JSON-RPC error
    // like any other. Klipper's OWN rejections come through the same channel
    // carrying its complaint ("Unknown command", "Must home axis first"), so the
    // text is what separates them.
    if (err.is_klippy_disconnect()) {
        return expected;
    }
    return MacroFailureReport::Error;
}

} // namespace helix
