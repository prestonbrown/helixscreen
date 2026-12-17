// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "probe_preparation.h"

#include "app_globals.h"
#include "core/text_io.h"
#include "json_utils.h"
#include "printer_discovery.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>

namespace helix::probe_prep {

namespace {

/**
 * Evaluate one `when` entry. Returns false for anything this build does not
 * understand — an unrecognised predicate must never read as "no objection",
 * because a rule firing on the wrong printer sends g-code to real hardware.
 */
bool predicate_holds(const nlohmann::json& pred,
                     const std::unordered_set<std::string>& macros_upper,
                     const std::vector<std::string>& objects) {
    if (!pred.is_object()) {
        return false;
    }
    const std::string type = helix::json_util::safe_string(pred, "type");
    const std::string pattern = helix::json_util::safe_string(pred, "pattern");
    if (pattern.empty()) {
        return false;
    }

    if (type == "macro_match") {
        return macros_upper.count(helix::text_io::to_upper(pattern)) > 0;
    }

    // Same semantics as the detection heuristic: substring, '^'/'$' anchors.
    // Commands registered by register_mux_command (e.g. a load cell's tare)
    // never appear as gcode_macro objects, so macro_match cannot see them;
    // the module object that publishes them can.
    if (type == "object_exists") {
        return helix::has_pattern(objects, pattern);
    }

    spdlog::debug("[ProbePrep] Unknown predicate type '{}' — rule cannot match", type);
    return false;
}

/// Read `gcode` as either a string or an array of strings. Empty on any other
/// shape, which makes the rule a non-match.
std::string read_gcode(const nlohmann::json& rule) {
    const nlohmann::json* it = helix::json_util::find_member(rule, "gcode");
    if (it == nullptr) {
        return "";
    }
    if (it->is_string()) {
        return it->get<std::string>();
    }
    if (!it->is_array()) {
        return "";
    }
    std::string joined;
    for (const auto& line : *it) {
        if (!line.is_string()) {
            return "";
        }
        if (!joined.empty()) {
            joined += "\n";
        }
        joined += line.get<std::string>();
    }
    return joined;
}

bool lists_operation(const nlohmann::json& rule, Operation op) {
    auto* it = helix::json_util::find_array(rule, "operations");
    if (it == nullptr) {
        return false;
    }
    const std::string key = operation_key(op);
    bool listed = false;
    helix::json_util::for_each_element(*it, [&](const nlohmann::json& entry) {
        if (entry.is_string() && entry.get<std::string>() == key) {
            listed = true;
        }
    });
    return listed;
}

bool suppressed_by_resolved_macro(const nlohmann::json& rule, const std::string& resolved_macro) {
    if (resolved_macro.empty()) {
        return false;
    }
    auto* it = helix::json_util::find_array(rule, "skip_if_macro_in");
    if (it == nullptr) {
        return false;
    }
    const std::string wanted = helix::text_io::to_upper(resolved_macro);
    bool listed = false;
    helix::json_util::for_each_element(*it, [&](const nlohmann::json& entry) {
        if (entry.is_string() && helix::text_io::to_upper(entry.get<std::string>()) == wanted) {
            listed = true;
        }
    });
    return listed;
}

} // namespace

const char* operation_key(Operation op) {
    switch (op) {
    case Operation::ScrewsTilt:
        return "screws_tilt";
    case Operation::BedMesh:
        return "bed_mesh";
    case Operation::ProbeAccuracy:
        return "probe_accuracy";
    case Operation::ZOffsetCalibrate:
        return "z_offset_calibrate";
    }
    return "";
}

Preparation resolve_from_rules(const nlohmann::json& rules,
                               const std::unordered_set<std::string>& macros_upper,
                               const std::vector<std::string>& objects, Operation op,
                               const std::string& resolved_macro) {
    if (!rules.is_array()) {
        return {};
    }

    for (const auto& rule : rules) {
        if (!rule.is_object()) {
            continue;
        }
        if (!helix::json_util::safe_bool(rule, "enabled", true)) {
            continue;
        }
        if (!lists_operation(rule, op)) {
            continue;
        }

        // Fail closed: a rule with no predicates does not match everything.
        const auto* when = helix::json_util::find_array(rule, "when");
        if (when == nullptr || when->empty()) {
            spdlog::debug("[ProbePrep] Rule '{}' has no usable 'when' — skipping",
                          helix::json_util::safe_string(rule, "id", "?"));
            continue;
        }
        bool all_hold = true;
        helix::json_util::for_each_element(*when, [&](const nlohmann::json& p) {
            if (all_hold && !predicate_holds(p, macros_upper, objects)) {
                all_hold = false;
            }
        });
        if (!all_hold) {
            continue;
        }

        if (suppressed_by_resolved_macro(rule, resolved_macro)) {
            spdlog::debug("[ProbePrep] Rule '{}' stands down: '{}' prepares itself",
                          helix::json_util::safe_string(rule, "id", "?"), resolved_macro);
            continue;
        }

        Preparation prep;
        prep.gcode = read_gcode(rule);
        if (prep.gcode.empty()) {
            spdlog::warn("[ProbePrep] Rule '{}' matched but has no usable 'gcode' — skipping",
                         helix::json_util::safe_string(rule, "id", "?"));
            continue;
        }
        prep.label = helix::json_util::safe_string(rule, "label");
        prep.rule_id = helix::json_util::safe_string(rule, "id");
        if (const auto timeout = helix::json_util::read_field<double>(rule, "timeout_s")) {
            const double seconds = *timeout;
            if (seconds > 0.0) {
                prep.extra_timeout_ms = static_cast<uint32_t>(seconds * 1000.0);
            }
        }

        spdlog::info("[ProbePrep] {} prepared by rule '{}'", operation_key(op), prep.rule_id);
        return prep;
    }

    return {};
}

Preparation resolve(const PrinterDiscovery& hw, Operation op, const std::string& resolved_macro) {
    return resolve_from_rules(database_rules(), hw.get_macros(), hw.printer_objects(), op,
                              resolved_macro);
}

uint32_t append_preparation(std::string& script, Operation op, const std::string& resolved_macro) {
    const Preparation prep = resolve(get_printer_state().get_discovery(), op, resolved_macro);
    if (prep.empty()) {
        return 0;
    }
    script += prep.gcode;
    script += "\n";
    spdlog::info("[ProbePrep] {} prepared by rule '{}' (+{} ms budget)", operation_key(op),
                 prep.rule_id, prep.extra_timeout_ms);
    return prep.extra_timeout_ms;
}

} // namespace helix::probe_prep
