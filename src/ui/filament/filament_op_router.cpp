// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "filament_op_router.h"

#include "ui_error_reporting.h"

#include "active_material_provider.h"
#include "ams_backend.h"
#include "ams_print_routing.h"
#include "app_globals.h"
#include "filament_op_slot_resolver.h"
#include "macro_executor.h"
#include "macro_param_defaults.h"
#include "max_flow.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "tool_state.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <lvgl.h>

namespace helix::ui {

namespace {

/// Storage for the installed prompter. Empty means "use the shared modal".
ParamPrompter& prompter_slot() {
    static ParamPrompter prompter;
    return prompter;
}

void show_shared_param_modal(const std::string& macro_name, const helix::CachedMacroInfo& cached,
                             const std::map<std::string, std::string>& prefill,
                             helix::MacroExecuteCallback on_execute) {
    if (cached.knowledge == helix::MacroParamKnowledge::KNOWN_PARAMS) {
        helix::get_macro_param_modal().show_for_macro(lv_screen_active(), macro_name, cached.params,
                                                      std::move(on_execute), prefill);
        return;
    }
    helix::get_macro_param_modal().show_for_unknown_params(lv_screen_active(), macro_name,
                                                           std::move(on_execute), prefill);
}

/// The request a filament dispatch of @p macro_name decides on.
helix::MacroRunRequest macro_request(const std::string& macro_name, ParamPolicy policy,
                                     int tool_index,
                                     const std::map<std::string, std::string>& known_values) {
    // Saved defaults: ask off runs with the saved values, ask on prefills the
    // modal with them. Either way the surface's own policy still applies.
    const helix::MacroParamDefaultRecord defaults =
        helix::MacroParamDefaults::instance().get(macro_name);

    helix::MacroRunRequest req;
    req.prompt_for_params = policy == ParamPolicy::Prompt && defaults.ask_for_params;
    // Suppress must keep sending exactly what it did before saved defaults:
    // the saved values only, and nothing without a record. Passing the
    // computed values through would make it a sender it never was.
    req.known_values =
        policy == ParamPolicy::Suppress ? std::map<std::string, std::string>{} : known_values;
    req.saved_values = defaults.values;
    req.tool_number = ToolState::instance().gcode_tool_number(tool_index);
    req.needs_tool = ToolState::instance().tool_numbers_pick_heads();
    return req;
}

void notify_needs_tool(const std::string& macro_name) {
    spdlog::warn("[FilamentRouter] '{}' picks a tool and none is known: not sent", macro_name);
    NOTIFY_WARNING(lv_tr("Can't tell which tool {} is for, so it was not run"), macro_name);
}

} // namespace

void set_filament_param_prompter(ParamPrompter prompter) {
    prompter_slot() = std::move(prompter);
}

bool dispatch_filament_macro(const std::string& macro_name, ParamPolicy policy, int tool_index,
                             helix::MacroExecuteCallback run,
                             const std::map<std::string, std::string>& known_values,
                             const std::function<void()>& on_refused) {
    if (!run) {
        spdlog::error("[FilamentRouter] No run callback for macro '{}'", macro_name);
        return false;
    }

    helix::CachedMacroInfo cached = helix::MacroParamCache::instance().get(macro_name);

    const helix::MacroRunRequest req = macro_request(macro_name, policy, tool_index, known_values);

    const helix::MacroRunDecision decision = helix::decide_macro_run(cached, req);

    if (decision.action == helix::MacroRunAction::NeedsTool) {
        notify_needs_tool(macro_name);
        if (on_refused) {
            on_refused();
        }
        return false;
    }

    if (decision.action == helix::MacroRunAction::Run) {
        if (decision.params.empty()) {
            // KNOWN_NO_PARAMS, or a surface that must not stack a second modal —
            // run straight through with an empty result.
            spdlog::debug("[FilamentRouter] Executing '{}' with no parameters (policy={})",
                          macro_name, policy == ParamPolicy::Suppress ? "suppress" : "no-params");
            run({});
        } else if (req.prompt_for_params) {
            // A prompting surface lands here only when its computed values
            // covered every declared parameter.
            spdlog::info("[FilamentRouter] Every parameter of '{}' is known — running without a "
                         "prompt",
                         macro_name);
            run(helix::macro_param_result_from_values(cached.params, decision.params));
        } else {
            spdlog::info("[FilamentRouter] '{}' runs with no param prompt (Ask off or suppressed) "
                         "— {} value(s) from saved defaults and computed state",
                         macro_name, decision.params.size());
            run(helix::macro_param_result_from_values(cached.params, decision.params));
        }
        return false;
    }

    spdlog::info("[FilamentRouter] Macro '{}' takes parameters — prompting ({} prefilled)",
                 macro_name, decision.params.size());
    if (req.needs_tool && !req.tool_number) {
        helix::require_tool_number(cached.params);
    }
    const ParamPrompter& prompter = prompter_slot();
    if (prompter) {
        prompter(macro_name, cached, decision.params, std::move(run));
    } else {
        show_shared_param_modal(macro_name, cached, decision.params, std::move(run));
    }
    return true;
}

bool refuse_macro_without_tool(const std::string& macro_name, ParamPolicy policy, int tool_index) {
    const auto decision =
        helix::decide_macro_run(helix::MacroParamCache::instance().get(macro_name),
                                macro_request(macro_name, policy, tool_index, {}));
    if (decision.action != helix::MacroRunAction::NeedsTool) {
        return false;
    }
    notify_needs_tool(macro_name);
    return true;
}

std::map<std::string, std::string> nozzle_temp_prefill(FilamentMacroOp op, int extruder_target_c,
                                                       std::optional<int> material_temp_c,
                                                       int min_extrude_c, int max_nozzle_c) {
    const int temp_c = filament_op_nozzle_temp(material_temp_c.value_or(0), extruder_target_c);
    if (temp_c <= 0 || temp_c <= min_extrude_c || temp_c > max_nozzle_c) {
        return {};
    }
    const std::string value = std::to_string(temp_c);
    switch (op) {
    case FilamentMacroOp::Purge:
        return {{"PURGE_TEMP", value}};
    case FilamentMacroOp::Load:
    case FilamentMacroOp::Unload:
        break;
    }
    return {{"EXTRUDER_TEMP", value}, {"NOZZLE_TEMP", value}, {"TEMP", value}};
}

std::string filament_load_fallback_gcode() {
    // Fast move through bowden (56mm at 20mm/s) then slow push into the melt
    // zone (24mm at 5mm/s).
    constexpr int kLoadFastMm = 56;
    constexpr int kLoadFastSpeed = 20 * 60; // 20 mm/s → 1200 mm/min
    constexpr int kLoadSlowMm = 24;
    constexpr int kLoadSlowSpeed = 5 * 60; // 5 mm/s → 300 mm/min
    return fmt::format("M83\nG1 E{} F{}\nG1 E{} F{}", kLoadFastMm, kLoadFastSpeed, kLoadSlowMm,
                       kLoadSlowSpeed);
}

std::string filament_unload_fallback_gcode() {
    // Tip-shape (push 3mm, quick pull 5mm, dwell) then retract 80mm.
    constexpr int kUnloadMm = 80;
    constexpr int kUnloadSpeed = 20 * 60;  // 20 mm/s → 1200 mm/min
    constexpr int kTipPushSpeed = 5 * 60;  // 5 mm/s → 300 mm/min
    constexpr int kTipPullSpeed = 60 * 60; // 60 mm/s → 3600 mm/min
    return fmt::format("M83\nG1 E3 F{}\nG1 E-5 F{}\nG4 P500\nG1 E-{} F{}", kTipPushSpeed,
                       kTipPullSpeed, kUnloadMm, kUnloadSpeed);
}

std::string filament_purge_fallback_gcode(const AmsBackend* backend) {
    // The limit of what is loaded now, on the head that is active: that is the
    // nozzle a bare G1 E moves. Unknown material: no limit, today's speed.
    float limit_mm3_s = 0.0f;
    if (const auto loaded = helix::get_active_material()) {
        limit_mm3_s = helix::max_flow::limit_for(loaded->material_name, loaded->catalog_id,
                                                 ToolState::instance().active_tool_index())
                          .mm3_s;
    }
    return filament_purge_fallback_gcode(
        backend, limit_mm3_s, get_printer_state().get_discovery().filament_diameter_mm());
}

std::string filament_purge_fallback_gcode(const AmsBackend* backend, float max_flow_mm3_s,
                                          float filament_diameter_mm) {
    constexpr int kPurgeFallbackMm = 50;
    constexpr int kWantedSpeedMmMin = 10 * 60; // 10 mm/s → 600 mm/min
    const int purge_speed_mm_min = helix::max_flow::hold_feed_rate_mm_min(
        kWantedSpeedMmMin, max_flow_mm3_s, filament_diameter_mm);
    if (const IPrintRouting* routing = backend ? backend->as<IPrintRouting>() : nullptr) {
        std::string wrapped = routing->manual_purge_gcode(kPurgeFallbackMm, purge_speed_mm_min);
        if (!wrapped.empty()) {
            return wrapped;
        }
    }
    return extrude_gcode(kPurgeFallbackMm, purge_speed_mm_min);
}

std::string extrude_gcode(int mm, int speed_mm_min) {
    return fmt::format("M83\nG1 E{} F{}", mm, speed_mm_min);
}

} // namespace helix::ui
