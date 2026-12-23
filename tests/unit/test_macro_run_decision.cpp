// SPDX-License-Identifier: GPL-3.0-or-later

// decide_macro_run(): the rule that turns a macro click into run, confirm or prompt, for the macro
// panel, the favorite-macro widget, the filament router and the quick buttons.

#include "macro_executor.h"

#include <initializer_list>
#include <map>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::CachedMacroInfo;
using helix::decide_macro_run;
using helix::MacroParam;
using helix::MacroParamKnowledge;
using helix::MacroRunAction;
using helix::MacroRunRequest;

namespace {

CachedMacroInfo no_params() {
    CachedMacroInfo cached;
    cached.knowledge = MacroParamKnowledge::KNOWN_NO_PARAMS;
    return cached;
}

CachedMacroInfo unknown_params() {
    return CachedMacroInfo{}; // default knowledge is UNKNOWN
}

CachedMacroInfo params(std::initializer_list<std::string> names) {
    CachedMacroInfo cached;
    cached.knowledge = MacroParamKnowledge::KNOWN_PARAMS;
    for (const std::string& name : names) {
        MacroParam param;
        param.name = name;
        cached.params.push_back(param);
    }
    return cached;
}

/// MacrosPanel: always willing to prompt; the Safety toggle gates a plain run.
MacroRunRequest panel_click(bool dangerous, bool safety_setting) {
    MacroRunRequest req;
    req.dangerous = dangerous;
    req.confirm_plain_run = safety_setting;
    return req;
}

/// MacrosPanel after the dangerous-macro dialog's Run button.
MacroRunRequest panel_after_dangerous(bool safety_setting) {
    MacroRunRequest req = panel_click(true, safety_setting);
    req.dangerous_confirmed = true;
    return req;
}

/// FavoriteMacroWidget first tap. The per-widget "Require Confirmation?"
/// opt-out clears both the param modal and the plain-run confirm.
MacroRunRequest widget_click(bool dangerous, bool require_confirmation, bool safety_setting) {
    MacroRunRequest req;
    req.dangerous = dangerous;
    req.prompt_for_params = require_confirmation;
    req.confirm_plain_run = require_confirmation && safety_setting;
    return req;
}

/// FavoriteMacroWidget after the dangerous dialog: require_confirmation_ and
/// the Safety toggle no longer apply.
MacroRunRequest widget_after_dangerous() {
    MacroRunRequest req;
    req.dangerous = true;
    req.dangerous_confirmed = true;
    return req;
}

/// Filament router: never dangerous, never plain-confirmed; the prefill comes
/// from the printer's live state.
MacroRunRequest router_click(bool suppress, std::map<std::string, std::string> known = {}) {
    MacroRunRequest req;
    req.prompt_for_params = !suppress;
    req.known_values = std::move(known);
    return req;
}

/// Quick buttons: no param modal ever; the Safety toggle is the only gate.
MacroRunRequest quick_button(bool safety_setting) {
    MacroRunRequest req;
    req.prompt_for_params = false;
    req.confirm_plain_run = safety_setting;
    return req;
}

/// A caller's request with the per-macro saved defaults applied: the record's
/// values ride along, and its ask_for_params flag ANDs into the caller's own
/// willingness to prompt.
MacroRunRequest with_saved(MacroRunRequest req, bool ask,
                           std::map<std::string, std::string> values = {}) {
    req.prompt_for_params = req.prompt_for_params && ask;
    req.saved_values = std::move(values);
    return req;
}

/// MacrosPanel while a print, running or paused, holds the machine.
MacroRunRequest panel_click_held(bool dangerous, bool safety_setting) {
    MacroRunRequest req = panel_click(dangerous, safety_setting);
    req.job_holds_machine = true;
    return req;
}

/// MacrosPanel after the held-job dialog's Run button.
MacroRunRequest panel_after_held(bool safety_setting) {
    MacroRunRequest req = panel_click_held(false, safety_setting);
    req.held_job_confirmed = true;
    return req;
}

/// The router never passes dangerous; forced to pin the ordering.
MacroRunRequest dangerous_router_click() {
    MacroRunRequest req = router_click(false, {{"TEMP", "210"}});
    req.dangerous = true;
    return req;
}

/// The held-job dialog passed, then the dangerous one.
MacroRunRequest held_after_dangerous() {
    MacroRunRequest req = panel_click_held(true, false);
    req.dangerous_confirmed = true;
    return req;
}

MacroRunRequest held_print_control(bool safety_setting) {
    MacroRunRequest req = panel_click_held(false, safety_setting);
    req.print_control = true;
    return req;
}

} // namespace

TEST_CASE("decide_macro_run picks how a click proceeds and what it sends",
          "[macro][run_decision][held_job]") {
    using A = MacroRunAction;
    using Values = std::map<std::string, std::string>;
    const Values temp{{"TEMP", "210"}};
    const Values both{{"SPEED", "50"}, {"TEMP", "210"}};
    const Values hot{{"SPEED", "50"}, {"TEMP", "215"}};
    const Values purge{{"PURGE", "1"}};
    const Values temp_purge{{"PURGE", "1"}, {"TEMP", "210"}};
    const Values none{};
    CachedMacroInfo takes_tool = params({"T"});
    takes_tool.params[0].default_value = "0";
    takes_tool.params[0].default_kind = helix::MacroDefaultKind::Literal;
    const auto tool_unknown = [](MacroRunRequest req) {
        req.needs_tool = true;
        return req;
    };
    const auto for_tool = [](MacroRunRequest req, int number) {
        req.tool_number = number;
        return req;
    };

    struct Row {
        const char* name;
        CachedMacroInfo known;
        MacroRunRequest request;
        A action;
        Values sent;
    };
    const Row rows[] = {
        // An unconfirmed dangerous macro beats everything else.
        {"dangerous, no params", no_params(), panel_click(true, false), A::ConfirmDangerous, none},
        {"dangerous, full prefill", params({"TEMP"}), dangerous_router_click(), A::ConfirmDangerous,
         none},
        {"dangerous, unknown", unknown_params(), panel_click(true, true), A::ConfirmDangerous,
         none},
        {"dangerous, widget opt-out", params({"TEMP"}), widget_click(true, false, false),
         A::ConfirmDangerous, none},
        {"dangerous, widget opt-out, no params", no_params(), widget_click(true, false, false),
         A::ConfirmDangerous, none},

        // No parameters: a plain confirm only when asked and not already confirmed.
        {"plain", no_params(), panel_click(false, false), A::Run, none},
        {"safety on", no_params(), panel_click(false, true), A::ConfirmRun, none},
        {"dangerous confirmed, safety on", no_params(), panel_after_dangerous(true), A::Run, none},

        // No prompt wanted.
        {"router suppressed, full set", params({"TEMP", "SPEED"}), router_click(true, both), A::Run,
         both},
        {"suppressed, the tool is sent",
         takes_tool,
         for_tool(router_click(true), 3),
         A::Run,
         {{"T", "3"}}},
        {"the tool beats a saved one",
         takes_tool,
         for_tool(with_saved(quick_button(false), true, {{"T", "1"}}), 3),
         A::Run,
         {{"T", "3"}}},
        {"no tool known, not sent", takes_tool, tool_unknown(router_click(true)), A::NeedsTool,
         none},
        {"no tool known, before Run X?", takes_tool, tool_unknown(quick_button(true)), A::NeedsTool,
         none},
        {"no tool known, a saved one",
         takes_tool,
         tool_unknown(with_saved(quick_button(false), true, {{"T", "1"}})),
         A::Run,
         {{"T", "1"}}},
        {"no tool known, asks", takes_tool, tool_unknown(router_click(false)), A::Prompt, none},
        {"quick button, nothing offered", params({"TEMP", "SPEED"}), quick_button(false), A::Run,
         none},
        {"quick button, unknown", unknown_params(), quick_button(false), A::Run, none},
        {"quick button, safety on", params({"TEMP"}), quick_button(true), A::ConfirmRun, none},
        {"quick button, unknown, safety on", unknown_params(), quick_button(true), A::ConfirmRun,
         none},

        // Declared parameters: the prefill is restricted to their names.
        {"prefill covers all", params({"TEMP", "SPEED"}), router_click(false, both), A::Run, both},
        {"prefill covers one", params({"TEMP", "SPEED"}), router_click(false, temp), A::Prompt,
         temp},
        {"undeclared name filtered", params({"TEMP", "SPEED"}), router_click(false, temp_purge),
         A::Prompt, temp},
        {"only undeclared names", params({"TEMP"}), router_click(false, purge), A::Prompt, none},
        {"panel offers no prefill", params({"TEMP"}), panel_click(false, true), A::Prompt, none},
        {"widget offers no prefill", params({"TEMP"}), widget_click(false, true, true), A::Prompt,
         none},

        // Saved values prefill the prompt and never complete it.
        {"full saved set still prompts", params({"TEMP", "SPEED"}),
         with_saved(panel_click(false, false), true, both), A::Prompt, both},
        {"saved undeclared name filtered", params({"TEMP"}),
         with_saved(panel_click(false, false), true, temp_purge), A::Prompt, temp},
        {"computed value beats saved", params({"TEMP", "SPEED"}),
         with_saved(router_click(false, {{"TEMP", "215"}}), true, both), A::Prompt, hot},
        {"computed values complete the run", params({"TEMP", "SPEED"}),
         with_saved(router_click(false, hot), true, temp), A::Run, hot},

        // Ask off runs with the saved values.
        {"ask off", params({"TEMP", "SPEED"}),
         with_saved(panel_click(false, false), false,
                    {{"TEMP", "210"}, {"SPEED", "50"}, {"PURGE", "1"}}),
         A::Run, both},
        {"ask off, unknown sends all", unknown_params(),
         with_saved(panel_click(false, false), false, temp_purge), A::Run, temp_purge},
        {"ask off, unknown never computed", unknown_params(),
         with_saved(router_click(false, {{"TEMP", "250"}}), false, purge), A::Run, purge},
        {"widget opt-out, unknown", unknown_params(),
         with_saved(widget_click(false, false, false), true, purge), A::Run, purge},
        {"ask off, no params ignores saved", no_params(),
         with_saved(panel_click(false, false), false, temp), A::Run, none},
        {"no record", params({"TEMP"}), with_saved(panel_click(false, false), true), A::Prompt,
         none},
        {"widget opt-out sends saved", params({"TEMP"}),
         with_saved(widget_click(false, false, false), true, temp), A::Run, temp},
        {"widget opt-out, safety on", params({"TEMP"}),
         with_saved(widget_click(false, false, true), true, temp), A::Run, temp},
        {"quick button sends saved", params({"TEMP"}), with_saved(quick_button(false), true, temp),
         A::Run, temp},
        {"ask off keeps the computed temperature",
         params({"TEMP", "LENGTH"}),
         with_saved(router_click(false, {{"TEMP", "250"}}), false,
                    {{"LENGTH", "100"}, {"TEMP", "200"}}),
         A::Run,
         {{"LENGTH", "100"}, {"TEMP", "250"}}},
        {"confirm carries saved", params({"TEMP"}),
         with_saved(panel_click(false, true), false, temp_purge), A::ConfirmRun, temp},

        // Unknown parameters: a free-form prompt, prefilled with saved values only.
        {"unknown ignores computed", unknown_params(), router_click(false, temp), A::PromptUnknown,
         none},
        {"unknown prefilled with saved", unknown_params(),
         with_saved(router_click(false, {{"TEMP", "250"}}), true, purge), A::PromptUnknown, purge},

        // Favorite widget, with confirmation on and past the dangerous dialog.
        {"widget, safety on", no_params(), widget_click(false, true, true), A::ConfirmRun, none},
        {"widget, safety off", no_params(), widget_click(false, true, false), A::Run, none},
        {"widget, params", params({"TEMP"}), widget_click(false, true, false), A::Prompt, none},
        {"widget, unknown", unknown_params(), widget_click(false, true, true), A::PromptUnknown,
         none},
        {"widget confirmed, no params", no_params(), widget_after_dangerous(), A::Run, none},
        {"widget confirmed, params", params({"TEMP"}), widget_after_dangerous(), A::Prompt, none},
        {"widget confirmed, unknown", unknown_params(), widget_after_dangerous(), A::PromptUnknown,
         none},

        // A print holds the machine: confirm before anything runs or prompts, and only once.
        {"held, no params", no_params(), panel_click_held(false, false), A::ConfirmHeldJob, none},
        {"held, params", params({"TEMP"}), panel_click_held(false, false), A::ConfirmHeldJob, none},
        {"held, unknown", unknown_params(), panel_click_held(false, true), A::ConfirmHeldJob, none},
        {"held confirmed, safety on", no_params(), panel_after_held(true), A::Run, none},
        {"held confirmed, params still prompt", params({"TEMP"}), panel_after_held(false),
         A::Prompt, none},
        {"held, dangerous", no_params(), panel_click_held(true, false), A::ConfirmDangerous, none},
        {"held, dangerous confirmed", no_params(), held_after_dangerous(), A::Run, none},
        {"held, print control", no_params(), held_print_control(false), A::Run, none},
        {"held, print control, safety on", no_params(), held_print_control(true), A::ConfirmRun,
         none},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto decision = decide_macro_run(row.known, row.request);
        CHECK(decision.action == row.action);
        CHECK(decision.params == row.sent);
    }
}

TEST_CASE("saved defaults are offered for declared and free-form parameters only",
          "[macro][run_decision]") {
    CHECK(helix::macro_takes_saved_defaults(MacroParamKnowledge::KNOWN_PARAMS));
    CHECK(helix::macro_takes_saved_defaults(MacroParamKnowledge::UNKNOWN));
    CHECK_FALSE(helix::macro_takes_saved_defaults(MacroParamKnowledge::KNOWN_NO_PARAMS));
}
