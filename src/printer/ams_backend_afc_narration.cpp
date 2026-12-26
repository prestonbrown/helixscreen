// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The step bar: a tool change's phases, and the phase each line AFC prints stands for.

#include "ams_backend_afc.h"
#include "core/text_io.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <optional>
#include <vector>

namespace helix {

std::vector<AmsBackend::ToolchangePhase>
AmsBackendAfc::toolchange_phase_template(StepOperationType op) const {
    // The order AFC's CHANGE_TOOL runs, by first occurrence: the brush runs again after the kick,
    // and the bar only advances. Cut, tip, purge, brush and kick show only where their [AFC] flag
    // is on; a hub cut never does, because AFC prints nothing for it. FILAMENT_BACKEND_AFC.md §
    // "Order of a tool change" has the sources.
    TipConfig tip;
    ServiceStepConfig service;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tip = unload_tip_steps_locked();
        if (service_step_config_)
            service = *service_step_config_;
    }
    const auto with_service_steps = [service](std::vector<ToolchangePhase> phases) {
        const auto drop = [&phases](const char* id) {
            phases.erase(std::remove_if(phases.begin(), phases.end(),
                                        [id](const ToolchangePhase& p) { return p.id == id; }),
                         phases.end());
        };
        if (!service.poop)
            drop("poop");
        if (!service.wipe)
            drop("brush");
        if (!service.kick)
            drop("kick");
        return phases;
    };
    const auto with_tip = [tip](std::vector<ToolchangePhase> phases) {
        const auto unload = std::find_if(phases.begin(), phases.end(),
                                         [](const ToolchangePhase& p) { return p.id == "unload"; });
        if (unload == phases.end())
            return phases;
        std::vector<ToolchangePhase> before;
        if (tip.tool_cut)
            before.push_back({"cut", "Cut tip", true});
        if (tip.form_tip)
            before.push_back({"form_tip", "Form tip", true});
        phases.insert(unload, before.begin(), before.end());
        return phases;
    };
    switch (op) {
    case StepOperationType::LOAD_SWAP:
        return with_tip(with_service_steps({
            {"heat", "Heat nozzle", false},
            {"unload", "Unload filament", false},
            {"feed", "Feed filament", false},
            {"poop", "Purge to bucket", true},
            {"brush", "Brush nozzle", true},
            {"kick", "Kick away", true},
            {"load", "Load complete", false},
        }));
    case StepOperationType::LOAD_FRESH:
        return with_service_steps({
            {"heat", "Heat nozzle", false},
            {"feed", "Feed filament", false},
            {"poop", "Purge to bucket", true},
            {"brush", "Brush nozzle", true},
            {"kick", "Kick away", true},
            {"load", "Load complete", false},
        });
    case StepOperationType::UNLOAD:
        return with_tip({
            {"heat", "Heat nozzle", false},
            {"unload", "Retract filament", false},
        });
    }
    return {};
}

std::optional<std::string>
AmsBackendAfc::match_narration_phase(const std::string& narration) const {
    if (narration.empty())
        return std::nullopt;

    // Lowercase words joined by single spaces, so AFC may change punctuation and separators.
    std::string s;
    s.reserve(narration.size());
    for (unsigned char c : narration) {
        if (std::isalnum(c) != 0) {
            s.push_back(static_cast<char>(std::tolower(c)));
        } else if (!s.empty() && s.back() != ' ') {
            s.push_back(' ');
        }
    }
    while (!s.empty() && s.back() == ' ')
        s.pop_back();
    if (s.empty())
        return std::nullopt;

    auto has = [&](const char* needle) { return s.find(needle) != std::string::npos; };
    // Order matters: more specific phrases first.
    if (has("is now loaded in toolhead") || has("load complete") || has("loaded in toolhead"))
        return "load";
    // Before "feed": "unloading lane1" contains "loading lane".
    if (has("unload"))
        return "unload";
    // "Clean Nozzle" at AFC's default verbosity, "Move to Brush" above it.
    if (has("clean nozzle") || has("cleaning nozzle") || has("brush"))
        return "brush";
    // The poop macro IS the purge; it says "Starting poop" at verbose 1 and
    // "Move To Purge Location" at verbose>1. One phase, both spellings.
    if (has("purg") || has("poop"))
        return "poop";
    if (has("kick"))
        return "kick";
    // Every AFC_Cut line is part of the cut, "Performing Quick Tip Form" included, so this
    // precedes the tip-forming needle.
    if (s.rfind("afc cut ", 0) == 0)
        return "cut";
    // AFC_form_tip.py prefixes every step "AFC-TIP-FORM:", its retraction step included, so
    // this precedes the retract needle.
    if (has("tip form"))
        return "form_tip";
    // Before the retract needle: AFC_Cut says "Retract Filament for Cut", which
    // is part of the cut, not the old filament coming out of the toolhead.
    if (has("cut"))
        return "cut";
    if (has("retract")) // UNLOAD ends on this step; keep it reachable (#1046)
        return "unload";
    if (has("to hub") || has("feed") || has("loading lane"))
        return "feed";
    if (has("heat"))
        return "heat";
    return std::nullopt;
}

namespace {

/// Lowercase, split on whitespace. Punctuation stays attached, so `t:0` and `lane3` are one word
/// each and the count is an anchor.
std::vector<std::string> split_lower_words(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    for (unsigned char c : line) {
        if (std::isspace(c) != 0) {
            if (!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    if (!cur.empty())
        out.push_back(cur);
    return out;
}

} // namespace

std::optional<std::string>
AmsBackendAfc::match_bare_narration_phase(const std::string& line) const {
    // This reads the open console, where M105 replies and the user's file names land too, so each
    // shape is anchored on fixed words and on their place and count. The lines and the steps they
    // light: FILAMENT_BACKEND_AFC.md § "Channel 1".
    const std::vector<std::string> t = split_lower_words(line);
    if (t.size() < 2)
        return std::nullopt;

    // Exactly the verb plus the lane name. AFC emits `'Loading ' + lane.name`,
    // so any trailing words mean this is somebody else's line.
    if (t.size() == 2) {
        if (t[0] == "loading")
            return "feed";
        if (t[0] == "unloading")
            return unload_first_phase();
    }

    // AFC_form_tip.tip_form() prefixes every step, its cooldown wait and its
    // re-heat included; "Done" ends it and TOOL_UNLOAD retracts next.
    if (t[0] == "afc-tip-form:")
        return t.size() == 2 && t[1] == "done" ? "unload" : "form_tip";

    // Five fixed words in fixed positions after the lane name. The trailing
    // `t:<n>` is optional so pre-toolchanger AFC builds still match.
    if (t.size() >= 6 && t[1] == "is" && t[2] == "now" && t[3] == "loaded" && t[4] == "in" &&
        t[5] == "toolhead")
        return "load";

    if (t.size() >= 4 && t[0] == "lane" && t[2] == "unload" && t[3] == "done")
        return "unload";

    static const std::vector<std::string> kHeatWaitTail = {
        "and", "waiting", "for", "extruder", "to", "reach", "temperature"};
    if (t.size() == 5 + kHeatWaitTail.size() && t[0] == "setting" && t[1] == "extruder" &&
        t[2] == "temperature" && t[3] == "to" &&
        std::equal(kHeatWaitTail.begin(), kHeatWaitTail.end(), t.begin() + 5))
        return std::string(kHeatPhaseId);

    return std::nullopt;
}

std::optional<int> AmsBackendAfc::narrated_heat_target_deci(const std::string& line) const {
    if (match_bare_narration_phase(line) != std::optional<std::string>(kHeatPhaseId))
        return std::nullopt;
    // "Setting extruder temperature to <T> and waiting ...": T is the fifth word.
    const std::vector<std::string> t = split_lower_words(line);
    const auto celsius = helix::text_io::parse_double(t[4]);
    if (!celsius || *celsius <= 0)
        return std::nullopt;
    return static_cast<int>(*celsius * 10.0 + 0.5);
}

std::optional<StepOperationType> AmsBackendAfc::firmware_step_operation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // Before v1.2.0 AFC leaves next_lane naming the lane CHANGE_TOOL loaded, so
    // unloading that very lane is a TOOL_UNLOAD of its own.
    const bool stale_next_lane =
        system_info_.action == AmsAction::UNLOADING && next_lane_ == toolhead_lane_;
    if (toolchange_in_progress_ && !stale_next_lane)
        return StepOperationType::LOAD_SWAP;
    switch (system_info_.action) {
    case AmsAction::UNLOADING:
        return StepOperationType::UNLOAD;
    case AmsAction::LOADING:
        return StepOperationType::LOAD_FRESH;
    default:
        return std::nullopt;
    }
}

std::string AmsBackendAfc::unload_first_phase() const {
    // AFC names the lane, then cuts, forms the tip and retracts. The bar only advances, so the lane
    // line lights the first of those the config has on. AFC_Cut prints nothing when it ends.
    std::lock_guard<std::mutex> lock(mutex_);
    const TipConfig tip = unload_tip_steps_locked();
    if (tip.tool_cut)
        return "cut";
    if (tip.form_tip)
        return "form_tip";
    return "unload";
}

bool AmsBackendAfc::is_narration_drift_candidate(const std::string& line) const {
    const std::string s = helix::text_io::to_lower(line);

    // Looser than the matchers on purpose: the hint exists for lines AFC reworded.
    if (s.find("afc") == std::string::npos && s.find("lane") == std::string::npos)
        return false;

    // ...minus the lines AFC emits every toolchange that have no phase by design.
    // Without this the log would report them as drift forever.
    static constexpr const char* kKnownPhaseless[] = {
        "tool change",
        "toolchange",
        "already loaded",
        "total change time",
        "rotation distance reset",
    };
    for (const char* known : kKnownPhaseless) {
        if (s.find(known) != std::string::npos)
            return false;
    }
    return true;
}

} // namespace helix
