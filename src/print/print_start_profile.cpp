// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_start_profile.h"

#include "core/data_root_resolver.h"
#include "core/file_io.h"
#include "core/text_io.h"
#include "json_utils.h"
#include "lvgl.h"
#include "sort_small.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cmath>

#include "hv/json.hpp"

using namespace helix;

using json = nlohmann::json;

// ============================================================================
// STATIC HELPERS: Status-signal predicate evaluation
// ============================================================================

/// Resolve a dot-path into an object's status frame as a double, optionally
/// selecting one array element. False when any segment is missing, the path
/// lands on a non-number, or the index is out of range — a rule watching a
/// field the frame does not carry simply does not hold.
static bool resolve_numeric_field(const json& object_status, const std::string& path, int index,
                                  double& out) {
    if (!object_status.is_object() || path.empty()) {
        return false;
    }

    const json* node = &object_status;
    size_t start = 0;
    while (true) {
        const size_t dot = path.find('.', start);
        const std::string segment =
            path.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        if (segment.empty()) {
            return false;
        }
        const auto child = node->find(segment);
        if (child == node->end()) {
            return false;
        }
        node = &*child;
        if (dot == std::string::npos) {
            break;
        }
        start = dot + 1;
    }

    if (index >= 0) {
        if (!node->is_array() || static_cast<size_t>(index) >= node->size()) {
            return false;
        }
        node = &(*node)[static_cast<size_t>(index)];
    }

    if (!node->is_number()) {
        return false;
    }
    out = node->get<double>();
    return true;
}

/// Apply one comparison op. `tolerance` is only read by NEAR.
static bool compare_values(PrintStartProfile::StatusPredicate::Op op, double lhs, double rhs,
                           double tolerance) {
    switch (op) {
    case PrintStartProfile::StatusPredicate::Op::EQ:
        return lhs == rhs;
    case PrintStartProfile::StatusPredicate::Op::NE:
        return lhs != rhs;
    case PrintStartProfile::StatusPredicate::Op::GT:
        return lhs > rhs;
    case PrintStartProfile::StatusPredicate::Op::LT:
        return lhs < rhs;
    case PrintStartProfile::StatusPredicate::Op::NEAR:
        return std::fabs(lhs - rhs) < tolerance;
    }
    return false;
}

// ============================================================================
// FACTORY METHODS
// ============================================================================

std::shared_ptr<PrintStartProfile> PrintStartProfile::load(const std::string& profile_name) {
    std::string path = helix::find_readable("print_start_profiles/" + profile_name + ".json");

    auto text = helix::text_io::read_file(path);
    if (!text) {
        spdlog::warn("[PrintStartProfile] Could not open '{}', falling back to default", path);
        return load_default();
    }

    json j = json::parse(*text, nullptr, false);
    if (j.is_discarded()) {
        spdlog::warn("[PrintStartProfile] JSON parse error in '{}'", path);
        return load_default();
    }

    auto profile = std::make_shared<PrintStartProfile>();
    if (!profile->parse_json(j, path)) {
        spdlog::warn("[PrintStartProfile] Failed to parse '{}', falling back to default", path);
        return load_default();
    }

    spdlog::info("[PrintStartProfile] Loaded profile '{}' from {}", profile->name(), path);
    return profile;
}

std::shared_ptr<PrintStartProfile> PrintStartProfile::load_default() {
    std::string path = helix::find_readable("print_start_profiles/default.json");

    // Try to load from JSON file first
    do {
        auto text = helix::text_io::read_file(path);
        if (!text) {
            break;
        }

        json j = json::parse(*text, nullptr, false);
        if (j.is_discarded()) {
            spdlog::warn("[PrintStartProfile] JSON parse error in default.json");
            break;
        }

        auto profile = std::make_shared<PrintStartProfile>();
        if (profile->parse_json(j, path)) {
            profile->is_default_ = true;
            spdlog::debug("[PrintStartProfile] Loaded default profile from JSON");
            return profile;
        }
        spdlog::warn("[PrintStartProfile] Failed to parse default.json");
    } while (false);

    // Only a broken install lands here. The engine's own signals (HELIX:PHASE,
    // RESPOND, macro variables, heater inference, timeouts) need no patterns.
    spdlog::error(
        "[PrintStartProfile] No readable default.json at '{}', phase text matching is off", path);
    auto profile = std::make_shared<PrintStartProfile>();
    profile->name_ = "Generic";
    profile->is_default_ = true;
    return profile;
}

// ============================================================================
// MATCHING METHODS
// ============================================================================

bool PrintStartProfile::try_match_signal(const std::string& line, MatchResult& result) const {
    for (const auto& fmt : signal_formats_) {
        // Find the prefix anywhere in the line (not just at start)
        // The AD5M wraps state signals as "// State: HOMING..." etc.
        size_t pos = line.find(fmt.prefix);
        if (pos == std::string::npos) {
            continue;
        }

        // Extract the value after the prefix
        std::string value = line.substr(pos + fmt.prefix.size());

        // Trim trailing whitespace
        size_t end = value.find_last_not_of(" \t\n\r");
        if (end != std::string::npos) {
            value = value.substr(0, end + 1);
        }

        // Look up in mappings
        auto it = fmt.mappings.find(value);
        if (it != fmt.mappings.end()) {
            result = it->second;
            spdlog::debug("[PrintStartProfile] Signal match: '{}' -> phase={}, msg='{}'", value,
                          static_cast<int>(result.phase), result.message);
            return true;
        }

        // No match for this prefix's value, but prefix was found
        spdlog::trace("[PrintStartProfile] Prefix '{}' found but value '{}' not in mappings",
                      fmt.prefix, value);
    }
    return false;
}

bool PrintStartProfile::start_block_step_owns(const std::string& command,
                                              const std::string& console_line) const {
    const auto it = start_block_owned_lines_.find(command);
    if (it == start_block_owned_lines_.end()) {
        return false;
    }
    return std::any_of(it->second.begin(), it->second.end(), [&](const std::string& text) {
        return console_line.find(text) != std::string::npos;
    });
}

bool PrintStartProfile::try_match_pattern(const std::string& line, MatchResult& result) const {
    return match_pattern_list(response_patterns_, line, result);
}

bool PrintStartProfile::try_match_tag(const std::string& line, MatchResult& result) const {
    return match_pattern_list(tag_patterns_, line, result);
}

bool PrintStartProfile::announces_print_start(const std::string& line) const {
    return std::any_of(tag_patterns_.begin(), tag_patterns_.end(), [&](const ResponsePattern& rp) {
        helix::RegexMatch match;
        return rp.announces_start && helix::regex_search(line, match, rp.pattern);
    });
}

int PrintStartProfile::percent_from_report(double value) {
    if (!std::isfinite(value) || value < 0.0) {
        return -1;
    }
    const float v = static_cast<float>(value);
    // Bounded before the cast; the result clamps to 100 anyway.
    const float scaled = (v <= 1.5f) ? v * 100.0f : std::min(v, 1000.0f);
    return std::clamp(static_cast<int>(scaled + 0.5f), 0, 100);
}

bool PrintStartProfile::try_match_state(const std::string& state, MatchResult& result) const {
    // A profile that declares a phase object but no state patterns matches its
    // state text with the response patterns instead: both feeds carry the same
    // phase vocabulary, so one list serves both and the generic profile needs
    // no second hand-maintained copy of the same regexes.
    const auto& patterns = state_patterns_.empty() ? response_patterns_ : state_patterns_;
    return match_pattern_list(patterns, state, result);
}

bool PrintStartProfile::match_pattern_list(const std::vector<ResponsePattern>& patterns,
                                           const std::string& text, MatchResult& result) const {
    for (const auto& rp : patterns) {
        helix::RegexMatch match;
        if (helix::regex_search(text, match, rp.pattern)) {
            result.phase = rp.phase;
            // Translate the TEMPLATE, then substitute captures into the
            // translated text. Doing it the other way round looks up the
            // substituted string ("Heating bed to 60°C...") as the key, which
            // never matches — the keys are the literal $1 templates — so
            // capture-bearing messages would stay English in every locale.
            result.message =
                substitute_captures(std::string(lv_tr(rp.message_template.c_str())), match);
            result.progress = rp.weight; // Caller interprets based on progress_mode
            result.hold_seconds = 0;
            result.narrates = rp.narrates;
            result.counts_probes = rp.counts_probes;
            result.reported_percent = -1;
            result.owns = rp.owns;
            if (rp.progress_group > 0 && static_cast<size_t>(rp.progress_group) < match.size()) {
                if (auto value = helix::text_io::parse_double(match[rp.progress_group].view)) {
                    result.reported_percent = percent_from_report(*value);
                }
            }
            if (rp.hold_minutes_group > 0 &&
                static_cast<size_t>(rp.hold_minutes_group) < match.size()) {
                // Firmware prints the number with a '.' whatever the UI locale.
                // A day bounds the seconds well inside an int.
                constexpr double kMaxHoldMinutes = 24.0 * 60.0;
                auto minutes = helix::text_io::parse_double(match[rp.hold_minutes_group].view);
                if (minutes && std::isfinite(*minutes) && *minutes > 0.0) {
                    result.hold_seconds =
                        static_cast<int>(std::lround(std::min(*minutes, kMaxHoldMinutes) * 60.0));
                }
            }
            spdlog::trace("[PrintStartProfile] Pattern match: '{}' -> phase={}, msg='{}'", text,
                          static_cast<int>(result.phase), result.message);
            return true;
        }
    }
    return false;
}

std::string PrintStartProfile::innermost_context(const nlohmann::json& value) {
    if (value.is_string()) {
        return value.get<std::string>();
    }
    if (value.is_array() && !value.empty() && value.back().is_string()) {
        return value.back().get<std::string>();
    }
    return {};
}

std::string PrintStartProfile::qualify_state(const std::string& context, const std::string& state) {
    return context + "/" + state;
}

std::vector<std::string> PrintStartProfile::required_status_objects() const {
    std::vector<std::string> objects;
    if (has_phase_object()) {
        objects.push_back(phase_object_name_);
    }
    for (const auto& rule : status_signals_) {
        if (std::find(objects.begin(), objects.end(), rule.object) == objects.end()) {
            objects.push_back(rule.object);
        }
    }
    return objects;
}

bool PrintStartProfile::evaluate_status_signal(const json& object_status,
                                               const StatusSignalRule& rule,
                                               MatchResult& result) const {
    for (const auto& predicate : rule.when) {
        double lhs = 0.0;
        if (!resolve_numeric_field(object_status, predicate.field, predicate.index, lhs)) {
            return false;
        }
        double rhs = predicate.value;
        if (!predicate.ref_field.empty()) {
            double referenced = 0.0;
            if (!resolve_numeric_field(object_status, predicate.ref_field, -1, referenced)) {
                return false;
            }
            rhs = referenced;
        }
        if (!compare_values(predicate.op, lhs, rhs + predicate.offset, predicate.tolerance)) {
            return false;
        }
    }

    result.phase = rule.phase;
    // Translate the message like a pattern template (no capture groups here).
    result.message = lv_tr(rule.message.c_str());
    result.progress = rule.weight; // Caller interprets based on progress_mode
    result.hold_seconds = 0;
    return true;
}

// ============================================================================
// JSON PARSING
// ============================================================================

bool PrintStartProfile::parse_json(const json& j, const std::string& source_path) {
    // Name (required)
    auto name = json_util::read_field<std::string>(j, "name");
    if (!name) {
        spdlog::warn("[PrintStartProfile] Missing or invalid 'name' in {}", source_path);
        return false;
    }
    name_ = std::move(*name);

    // Description (optional)
    description_ = json_util::read_field<std::string>(j, "description").value_or(description_);

    // Adaptive bed-mesh probing (optional, defaults to false)
    adaptive_meshing_ =
        json_util::read_field<bool>(j, "adaptive_meshing").value_or(adaptive_meshing_);

    // Start sequence inlined in the print file (optional, defaults to false)
    scripted_start_ = json_util::read_field<bool>(j, "scripted_start").value_or(scripted_start_);

    // Console lines a start-block command prints while it runs (optional)
    if (const json* owned_lines = json_util::find_object(j, "start_block_owned_lines")) {
        for (const auto& [command, lines] : owned_lines->items()) {
            if (!lines.is_array()) {
                continue;
            }
            auto& owned = start_block_owned_lines_[helix::text_io::to_upper(command)];
            for (const auto& text : lines) {
                if (text.is_string() && !text.get_ref<const std::string&>().empty()) {
                    owned.push_back(text.get<std::string>());
                }
            }
        }
    }

    // Silent-window position inference (optional, defaults to false)
    position_signals_ =
        json_util::read_field<bool>(j, "position_signals").value_or(position_signals_);

    // Progress mode (optional, defaults to weighted)
    if (auto progress_mode = json_util::read_field<std::string>(j, "progress_mode")) {
        std::string mode_str = helix::text_io::to_upper(*progress_mode);
        if (mode_str == "WEIGHTED") {
            progress_mode_ = ProgressMode::WEIGHTED;
        } else if (mode_str == "SEQUENTIAL") {
            progress_mode_ = ProgressMode::SEQUENTIAL;
        } else {
            spdlog::warn("[PrintStartProfile] Unknown progress_mode '{}' in {}, defaulting to "
                         "weighted",
                         *progress_mode, source_path);
        }
    }

    // Signal formats (optional)
    if (const json* signal_formats = json_util::find_array(j, "signal_formats")) {
        json_util::for_each_element(*signal_formats, [&](const json& sf_json) {
            if (!sf_json.is_object()) {
                spdlog::warn("[PrintStartProfile] Skipping non-object signal_format in {}",
                             source_path);
                return;
            }

            auto prefix = json_util::read_field<std::string>(sf_json, "prefix");
            if (!prefix) {
                spdlog::warn("[PrintStartProfile] Signal format missing 'prefix' in {}",
                             source_path);
                return;
            }

            SignalFormat fmt;
            fmt.prefix = std::move(*prefix);

            if (const json* mappings = json_util::find_object(sf_json, "mappings")) {
                json_util::for_each_member(*mappings, [&](const std::string& key,
                                                          const json& mapping) {
                    if (!mapping.is_object()) {
                        spdlog::warn("[PrintStartProfile] Skipping non-object mapping '{}' in {}",
                                     key, source_path);
                        return;
                    }

                    MatchResult mr;

                    // Parse phase (required)
                    const auto phase = json_util::read_field<std::string>(mapping, "phase");
                    if (!phase) {
                        spdlog::warn("[PrintStartProfile] Mapping '{}' missing 'phase' in {}", key,
                                     source_path);
                        return;
                    }
                    mr.phase = parse_phase_name(*phase);

                    // Parse message (optional, default to key name)
                    mr.message =
                        json_util::read_field<std::string>(mapping, "message").value_or(key);

                    // Parse progress (optional, default 0)
                    mr.progress = json_util::read_field<int>(mapping, "progress").value_or(0);

                    fmt.mappings[key] = std::move(mr);
                });
            }

            signal_formats_.push_back(std::move(fmt));
        });
    }

    // Response patterns (optional)
    if (const json* patterns = json_util::find_array(j, "response_patterns")) {
        parse_pattern_array(*patterns, response_patterns_, "response_pattern", source_path);
    }

    // Tag patterns (optional) — lines that announce a step outright, matched
    // ahead of the response patterns. Same entry shape.
    if (const json* patterns = json_util::find_array(j, "tag_patterns")) {
        parse_pattern_array(*patterns, tag_patterns_, "tag_pattern", source_path);
    }

    // Phase object (optional) — a status object whose field carries structured
    // phase state. Its state strings map to phases through state_patterns and
    // feed the same matching pipeline console lines take. Malformed entries
    // warn and leave the profile without a phase object, which is exactly the
    // behavior of a profile that never declared one.
    if (const json* po_json = json_util::find_object(j, "phase_object")) {
        const auto& po = *po_json;
        auto object = json_util::read_field<std::string>(po, "object");
        auto field = json_util::read_field<std::string>(po, "field");
        if (object && field) {
            phase_object_name_ = std::move(*object);
            phase_object_field_ = std::move(*field);
            if (phase_object_name_.empty() || phase_object_field_.empty()) {
                spdlog::warn("[PrintStartProfile] Empty phase_object name/field in {} - ignored",
                             source_path);
                phase_object_name_.clear();
                phase_object_field_.clear();
            }
            // A bad context qualifier drops the whole phase object: its
            // state_patterns are written against "<context>/<state>" keys, so
            // matching bare states against them would only ever miss.
            if (const json* cf_json = json_util::find_member(po, "context_field")) {
                const auto& cf = *cf_json;
                if (cf.is_string() && !cf.get_ref<const std::string&>().empty()) {
                    phase_object_context_field_ = cf.get<std::string>();
                } else {
                    spdlog::warn("[PrintStartProfile] phase_object context_field must be a "
                                 "non-empty string in {} - phase_object ignored",
                                 source_path);
                    phase_object_name_.clear();
                    phase_object_field_.clear();
                }
            }
            if (phase_object_name_.empty()) {
                phase_object_context_field_.clear();
            }
        } else {
            spdlog::warn(
                "[PrintStartProfile] phase_object needs 'object' and 'field' strings in {} - "
                "ignored",
                source_path);
        }
    }

    // State patterns (optional) — matched against the phase object's state
    // string. Same entry shape as response_patterns.
    if (const json* patterns = json_util::find_array(j, "state_patterns")) {
        parse_pattern_array(*patterns, state_patterns_, "state_pattern", source_path);
    }

    // Status signals (optional) — physical phase-inference rules over status
    // objects. Malformed entries warn and are skipped whole, exactly like the
    // other blocks.
    if (const json* status_signals = json_util::find_array(j, "status_signals")) {
        parse_status_signals(*status_signals, source_path);
    }

    // Silent-phase progression (optional) — time-based phase advancement
    // for firmwares that run cleaning/purge as silent macros (no gcode
    // response between heat-complete and first layer).
    if (const json* silent_progression = json_util::find_array(j, "silent_progression")) {
        json_util::for_each_element(*silent_progression, [&](const json& entry_json) {
            if (!entry_json.is_object()) {
                spdlog::warn(
                    "[PrintStartProfile] Skipping non-object silent_progression entry in {}",
                    source_path);
                return;
            }
            const auto phase = json_util::read_field<std::string>(entry_json, "phase");
            if (!phase) {
                spdlog::warn("[PrintStartProfile] silent_progression entry missing 'phase' in {}",
                             source_path);
                return;
            }
            SilentPhaseEntry e;
            e.phase = parse_phase_name(*phase);
            e.after_temps_ready_seconds =
                json_util::read_field<int>(entry_json, "after_temps_ready_seconds")
                    .value_or(e.after_temps_ready_seconds);
            e.message =
                json_util::read_field<std::string>(entry_json, "message").value_or(e.message);
            silent_progression_.push_back(std::move(e));
        });
        helix::sort_small(silent_progression_.begin(), silent_progression_.end(),
                          [](const SilentPhaseEntry& a, const SilentPhaseEntry& b) {
                              return a.after_temps_ready_seconds < b.after_temps_ready_seconds;
                          });
    }

    spdlog::debug("[PrintStartProfile] Parsed '{}': {} signal_formats, {} response_patterns, "
                  "{} state_patterns, {} silent_progression, {} status_signals",
                  name_, signal_formats_.size(), response_patterns_.size(), state_patterns_.size(),
                  silent_progression_.size(), status_signals_.size());
    return true;
}

void PrintStartProfile::parse_pattern_array(const nlohmann::json& array,
                                            std::vector<ResponsePattern>& out, const char* kind,
                                            const std::string& source_path) {
    json_util::for_each_element(array, [&](const json& rp_json) {
        if (!rp_json.is_object()) {
            spdlog::warn("[PrintStartProfile] Skipping non-object {} in {}", kind, source_path);
            return;
        }

        auto pattern = json_util::read_field<std::string>(rp_json, "pattern");
        if (!pattern) {
            spdlog::warn("[PrintStartProfile] {} missing 'pattern' in {}", kind, source_path);
            return;
        }

        ResponsePattern rp;

        // Case-insensitive unless the entry asks otherwise
        std::string pattern_str = std::move(*pattern);
        // An optional boolean flag: a value of another type is ignored with a warning.
        const auto read_flag = [&](const char* key, bool& out) {
            const json* flag = json_util::find_member(rp_json, key);
            if (!flag) {
                return;
            }
            if (flag->is_boolean()) {
                out = flag->get<bool>();
            } else {
                spdlog::warn("[PrintStartProfile] Ignoring non-boolean {} for {} '{}' in {}", key,
                             kind, pattern_str, source_path);
            }
        };
        bool case_sensitive = false;
        read_flag("case_sensitive", case_sensitive);
        rp.pattern =
            helix::Regex(pattern_str, case_sensitive ? helix::Regex::None : helix::Regex::ICase);
        if (!rp.pattern.ok()) {
            spdlog::warn("[PrintStartProfile] Invalid regex '{}' in {}: {}", pattern_str,
                         source_path, rp.pattern.error());
            return;
        }

        // Parse phase (required)
        const auto phase = json_util::read_field<std::string>(rp_json, "phase");
        if (!phase) {
            spdlog::warn("[PrintStartProfile] {} missing 'phase' for regex '{}' in {}", kind,
                         pattern_str, source_path);
            return;
        }
        rp.phase = parse_phase_name(*phase);

        // Parse message template (optional)
        rp.message_template =
            json_util::read_field<std::string>(rp_json, "message").value_or(rp.message_template);

        // Parse weight (optional, default 0)
        rp.weight = json_util::read_field<int>(rp_json, "weight").value_or(0);

        read_flag("narrates", rp.narrates);
        read_flag("announces_start", rp.announces_start);
        read_flag("counts_probes", rp.counts_probes);

        // Silent minutes the text announces, from a capture group (optional)
        if (const json* group_json = json_util::find_member(rp_json, "hold_minutes_group")) {
            const auto& group = *group_json;
            if (group.is_number_integer() && group.get<int>() >= 1 &&
                static_cast<unsigned>(group.get<int>()) <= rp.pattern.mark_count()) {
                rp.hold_minutes_group = group.get<int>();
            } else {
                spdlog::warn("[PrintStartProfile] Ignoring hold_minutes_group for {} '{}' in {}: "
                             "not a capture group of the pattern",
                             kind, pattern_str, source_path);
            }
        }

        // Progress the text reports, from a capture group (optional)
        if (const json* group_json = json_util::find_member(rp_json, "progress_group")) {
            const auto& group = *group_json;
            if (group.is_number_integer() && group.get<int>() >= 1 &&
                static_cast<unsigned>(group.get<int>()) <= rp.pattern.mark_count()) {
                rp.progress_group = group.get<int>();
            } else {
                spdlog::warn("[PrintStartProfile] Ignoring progress_group for {} '{}' in {}: "
                             "not a capture group of the pattern",
                             kind, pattern_str, source_path);
            }
        }

        // Phases the step this text begins emits signals for (optional)
        if (const json* owns_json = json_util::find_member(rp_json, "owns")) {
            const auto& owns = *owns_json;
            if (!owns.is_array()) {
                spdlog::warn("[PrintStartProfile] Ignoring non-array owns for {} '{}' in {}", kind,
                             pattern_str, source_path);
            } else {
                json_util::for_each_element(owns, [&](const json& name) {
                    std::optional<PrintStartPhase> phase;
                    if (name.is_string()) {
                        phase = helix::print_start_phase_from_name(
                            helix::text_io::to_upper(name.get<std::string>()));
                    }
                    // A step cannot own itself, nothing, or the print starting.
                    if (!phase || *phase == rp.phase || *phase == PrintStartPhase::IDLE ||
                        *phase == PrintStartPhase::COMPLETE) {
                        spdlog::warn("[PrintStartProfile] Ignoring owns entry {} for {} '{}' in {}",
                                     name.dump(), kind, pattern_str, source_path);
                        return;
                    }
                    if (std::find(rp.owns.begin(), rp.owns.end(), *phase) == rp.owns.end()) {
                        rp.owns.push_back(*phase);
                    }
                });
            }
        }

        out.push_back(std::move(rp));
    });
}

void PrintStartProfile::parse_status_signals(const json& array, const std::string& source_path) {
    auto op_from_name = [](const std::string& name, StatusPredicate::Op& op) -> bool {
        if (name == "eq")
            op = StatusPredicate::Op::EQ;
        else if (name == "ne")
            op = StatusPredicate::Op::NE;
        else if (name == "gt")
            op = StatusPredicate::Op::GT;
        else if (name == "lt")
            op = StatusPredicate::Op::LT;
        else if (name == "near")
            op = StatusPredicate::Op::NEAR;
        else
            return false;
        return true;
    };

    json_util::for_each_element(array, [&](const json& rule_json) {
        if (!rule_json.is_object()) {
            spdlog::warn("[PrintStartProfile] Skipping non-object status_signal in {}",
                         source_path);
            return;
        }
        const auto name_field = json_util::read_field<std::string>(rule_json, "name");
        if (!name_field || name_field->empty()) {
            spdlog::warn("[PrintStartProfile] status_signal missing 'name' in {}", source_path);
            return;
        }
        const std::string name = *name_field;
        const auto skip = [&](const char* why) {
            spdlog::warn("[PrintStartProfile] Skipping status_signal '{}' - {} in {}", name, why,
                         source_path);
        };

        auto object = json_util::read_field<std::string>(rule_json, "object");
        if (!object || object->empty()) {
            skip("missing 'object'");
            return;
        }
        const json* when = json_util::find_array(rule_json, "when");
        if (!when || when->empty()) {
            skip("'when' must be a non-empty array");
            return;
        }
        const auto phase_field = json_util::read_field<std::string>(rule_json, "phase");
        if (!phase_field) {
            skip("missing 'phase'");
            return;
        }
        // A rule targeting IDLE has nothing to say — the phase stream starts
        // at INITIALIZING — so it is a malformed target, not a mapping.
        const std::string phase_name = *phase_field;
        if (helix::text_io::to_upper(phase_name) == "IDLE") {
            skip("phase may not be IDLE");
            return;
        }
        if (std::any_of(
                status_signals_.begin(), status_signals_.end(),
                [&name](const StatusSignalRule& existing) { return existing.name == name; })) {
            skip("duplicate name (the name is the edge-trigger latch key)");
            return;
        }

        StatusSignalRule rule;
        rule.name = name;
        rule.object = std::move(*object);
        rule.phase = parse_phase_name(phase_name);

        bool predicates_ok = true;
        json_util::any_element(*when, [&](const json& predicate_json) {
            if (!predicate_json.is_object()) {
                skip("'when' contains a non-object predicate");
                predicates_ok = false;
                return true;
            }
            StatusPredicate predicate;
            auto field = json_util::read_field<std::string>(predicate_json, "field");
            if (!field || field->empty()) {
                skip("predicate missing 'field'");
                predicates_ok = false;
                return true;
            }
            predicate.field = std::move(*field);

            if (const json* index = json_util::find_member(predicate_json, "index")) {
                if (!index->is_number_integer()) {
                    skip("predicate 'index' must be an integer");
                    predicates_ok = false;
                    return true;
                }
                predicate.index = index->get<int>();
                if (predicate.index < 0) {
                    skip("predicate 'index' must be >= 0");
                    predicates_ok = false;
                    return true;
                }
            }

            const auto op = json_util::read_field<std::string>(predicate_json, "op");
            if (!op || !op_from_name(*op, predicate.op)) {
                skip("predicate 'op' must be one of eq/ne/gt/lt/near");
                predicates_ok = false;
                return true;
            }

            const auto value = json_util::read_field<double>(predicate_json, "value");
            auto ref_field = json_util::read_field<std::string>(predicate_json, "ref_field");
            const bool has_value = value.has_value();
            const bool has_ref = ref_field && !ref_field->empty();
            if (has_value && has_ref) {
                skip("predicate has both 'value' and 'ref_field'");
                predicates_ok = false;
                return true;
            }
            if (!has_value && !has_ref) {
                skip("predicate needs a 'value' or a 'ref_field'");
                predicates_ok = false;
                return true;
            }
            if (has_value) {
                predicate.value = *value;
            } else {
                predicate.ref_field = std::move(*ref_field);
            }

            if (const json* offset = json_util::find_member(predicate_json, "offset")) {
                if (!offset->is_number()) {
                    skip("predicate 'offset' must be a number");
                    predicates_ok = false;
                    return true;
                }
                predicate.offset = offset->get<double>();
            }

            if (predicate.op == StatusPredicate::Op::NEAR) {
                const auto tolerance = json_util::read_field<double>(predicate_json, "tolerance");
                if (!tolerance || *tolerance <= 0.0) {
                    skip("'near' needs a positive 'tolerance'");
                    predicates_ok = false;
                    return true;
                }
                predicate.tolerance = *tolerance;
            }

            rule.when.push_back(std::move(predicate));
            return false;
        });
        if (!predicates_ok || rule.when.empty()) {
            return;
        }

        rule.message =
            json_util::read_field<std::string>(rule_json, "message").value_or(rule.message);
        rule.weight = json_util::read_field<int>(rule_json, "weight").value_or(rule.weight);
        if (const json* after_heat = json_util::find_member(rule_json, "after_heat")) {
            if (after_heat->is_boolean()) {
                rule.after_heat = after_heat->get<bool>();
            } else {
                spdlog::warn("[PrintStartProfile] Ignoring non-boolean after_heat for status "
                             "signal '{}' in {}",
                             rule.name, source_path);
            }
        }

        status_signals_.push_back(std::move(rule));
    });
}

PrintStartPhase PrintStartProfile::parse_phase_name(const std::string& name) {
    // Profiles are hand-written JSON, so the spelling is case-folded before the
    // canonical lookup; the lookup itself is exact.
    if (const auto phase = helix::print_start_phase_from_name(helix::text_io::to_upper(name))) {
        return *phase;
    }

    spdlog::warn("[PrintStartProfile] Unknown phase name: '{}'", name);
    return PrintStartPhase::IDLE;
}

std::string PrintStartProfile::substitute_captures(const std::string& tmpl,
                                                   const helix::RegexMatch& match) {
    std::string result;
    result.reserve(tmpl.size() + 32);

    for (size_t i = 0; i < tmpl.size(); ++i) {
        if (tmpl[i] == '$' && (i + 1) < tmpl.size() &&
            std::isdigit(static_cast<unsigned char>(tmpl[i + 1]))) {
            // Parse the group number (supports multi-digit: $1, $2, ..., $12, etc.)
            size_t start = i + 1;
            size_t end = start;
            while (end < tmpl.size() && std::isdigit(static_cast<unsigned char>(tmpl[end]))) {
                ++end;
            }
            int group =
                helix::text_io::parse_leading<int>(tmpl.substr(start, end - start)).value_or(-1);

            if (group >= 0 && static_cast<size_t>(group) < match.size()) {
                result += match[group].str();
            }
            // Skip past the digits
            i = end - 1;
        } else {
            result += tmpl[i];
        }
    }

    return result;
}
