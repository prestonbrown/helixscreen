// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "home_macro_run.h"

#include "ui_modal.h"

#include "app_globals.h"
#include "device_display_name.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "macro_executor.h"
#include "macro_param_cache.h"
#include "macro_param_defaults.h"
#include "macro_param_overlay.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "safety_settings_manager.h"
#include "standard_macros.h"
#include "system/usage_actions.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

namespace helix {

namespace {

// Everything a dialog callback needs, by value: the control that asked may be destroyed
// while the dialog is open.
struct MacroExecCtx {
    std::string macro_name;
    IMoonrakerAPI* api;
    lv_obj_t* parent_screen;
    MacroParamDefaultRecord defaults;
    std::string log_tag;
    std::function<bool()> still_allowed;
};

void execute(IMoonrakerAPI* api, const std::string& name, const MacroParamResult& params,
             const std::string& log_tag, const std::function<bool()>& still_allowed) {
    if (still_allowed && !still_allowed()) {
        return;
    }
    helix::usage::count(helix::usage::Action::MacroRunHome);
    execute_macro_gcode(api, name, params, log_tag.c_str(), get_printer_state().get_discovery());
}

// Reached after the dangerous-macro dialog, or from a run headed for the parameter panel,
// so it never asks "Run X?": the control's setting and the Safety toggle do not apply
// here, and the decision weighs parameters alone.
void run_macro_after_confirm(MacroExecCtx ctx) {
    auto cached = MacroParamCache::instance().get(ctx.macro_name);

    MacroRunRequest req;
    req.prompt_for_params = ctx.defaults.ask_for_params;
    req.saved_values = ctx.defaults.values;

    const MacroRunDecision decision = decide_macro_run(cached, req);

    if (decision.action == MacroRunAction::Run) {
        execute(ctx.api, ctx.macro_name,
                macro_param_result_from_values(cached.params, decision.params), ctx.log_tag,
                ctx.still_allowed);
        return;
    }
    if (!ctx.parent_screen) {
        return;
    }

    auto on_result = [api = ctx.api, name = ctx.macro_name, log_tag = ctx.log_tag,
                      still_allowed = ctx.still_allowed](const MacroParamResult& result) {
        execute(api, name, result, log_tag, still_allowed);
    };
    if (decision.action == MacroRunAction::Prompt) {
        get_macro_param_overlay().show_for_macro(ctx.parent_screen, ctx.macro_name, cached.params,
                                                 std::move(on_result), decision.params);
    } else {
        get_macro_param_overlay().show_for_unknown_params(ctx.parent_screen, ctx.macro_name,
                                                          std::move(on_result), decision.params);
    }
}

void run_home_macro_from(IMoonrakerAPI* api, const HomeMacroRun& run, bool held_job_confirmed);

} // namespace

void run_home_macro(IMoonrakerAPI* api, const HomeMacroRun& run) {
    run_home_macro_from(api, run, /*held_job_confirmed=*/false);
}

namespace {

void run_home_macro_from(IMoonrakerAPI* api, const HomeMacroRun& run, bool held_job_confirmed) {
    const std::string log_tag = fmt::format("[{}]", run.caller_tag ? run.caller_tag : "HomeMacro");
    if (!api) {
        spdlog::warn("{} No API available", log_tag);
        return;
    }
    const std::string& macro_name = run.macro_name;
    auto cached = MacroParamCache::instance().get(macro_name);

    // Saved defaults: with confirmation off the control runs the macro outright, so it
    // sends the saved values; with it on, ask must also be on for the param panel.
    const MacroParamDefaultRecord defaults = MacroParamDefaults::instance().get(macro_name);

    MacroRunRequest req;
    req.dangerous = is_dangerous_macro(macro_name, get_printer_state().get_discovery());
    req.prompt_for_params = run.require_confirmation && defaults.ask_for_params;
    req.confirm_plain_run = run.require_confirmation &&
                            SafetySettingsManager::instance().get_macro_require_confirmation();
    req.saved_values = defaults.values;
    req.job_holds_machine =
        job_holds_machine(get_printer_state().print_state().get_print_lifecycle());
    req.held_job_confirmed = held_job_confirmed;
    req.print_control = StandardMacros::instance().is_print_control_macro(macro_name);

    const MacroRunDecision decision = decide_macro_run(cached, req);
    const MacroRunAction action = decision.action;

    // A print on the bed: one confirmation, which the control's own opt-out cannot
    // disarm. Past it the run goes on as if the control had asked nothing.
    if (action == MacroRunAction::ConfirmHeldJob) {
        ui::confirm_macro_during_print(get_display_name(macro_name, DeviceType::MACRO), [api, run] {
            run_home_macro_from(api, run,
                                /*held_job_confirmed=*/true);
        });
        return;
    }

    // A dangerous macro is always confirmed: a home-screen control is one accidental tap
    // away from EMERGENCY_STOP / FIRMWARE_RESTART (#925). The control's opt-out cannot
    // disarm it.
    if (action == MacroRunAction::ConfirmDangerous) {
        if (!run.parent_screen) {
            spdlog::warn("{} No parent screen for dangerous-macro confirm", log_tag);
            return;
        }
        spdlog::warn("{} Dangerous macro requested: {}", log_tag, macro_name);
        const std::string display = get_display_name(macro_name, DeviceType::MACRO);
        const std::string msg =
            fmt::format(lv_tr("{} may cause unintended changes. Are you sure?"), display);
        ui::ConfirmOptions opts;
        opts.on_cancel = [macro_name, log_tag] {
            spdlog::debug("{} Dangerous macro cancelled: {}", log_tag, macro_name);
        };
        ui::modal_confirm(
            lv_tr("Run Dangerous Macro?"), msg.c_str(), ::ModalSeverity::Warning, lv_tr("Run"),
            [macro_name, api, parent = run.parent_screen, defaults, log_tag,
             still_allowed = run.still_allowed] {
                run_macro_after_confirm(
                    {macro_name, api, parent, defaults, log_tag, still_allowed});
            },
            opts);
        return;
    }

    // One tap runs the macro with no dialog: the control's "Require Confirmation?" opt-out
    // suppresses the Safety confirmation as well as the parameter panel. A run
    // confirmation with no parent screen also lands here, since there is nowhere to hang
    // the dialog. Either way the saved values go with it.
    if (action == MacroRunAction::Run ||
        (action == MacroRunAction::ConfirmRun && !run.parent_screen)) {
        execute(api, macro_name, macro_param_result_from_values(cached.params, decision.params),
                log_tag, run.still_allowed);
        return;
    }

    // The Settings > Safety run confirmation, for a run without a parameter panel.
    if (action == MacroRunAction::ConfirmRun) {
        const MacroParamResult params =
            macro_param_result_from_values(cached.params, decision.params);
        const std::string display = get_display_name(macro_name, DeviceType::MACRO);
        const std::string msg = fmt::format(lv_tr("Run {}?"), display);
        ui::modal_confirm(lv_tr("Run Macro?"), msg.c_str(), ::ModalSeverity::Info, lv_tr("Run"),
                          [macro_name, api, params, log_tag, still_allowed = run.still_allowed] {
                              execute(api, macro_name, params, log_tag, still_allowed);
                          });
        return;
    }

    // Parameters known or unknown: the parameter panel is itself the confirmation step.
    run_macro_after_confirm(
        {macro_name, api, run.parent_screen, defaults, log_tag, run.still_allowed});
}

} // namespace

} // namespace helix
