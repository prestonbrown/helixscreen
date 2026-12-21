// SPDX-License-Identifier: GPL-3.0-or-later

#include "indx_contract.h"

#include "ams_backend.h"
#include "color_utils.h"
#include "core/text_io.h"
#include "display_numbering.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "lvgl.h"
#include "macro_param_cache.h"
#include "printer_discovery.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <array>

namespace helix::indx {
namespace {

using json = nlohmann::json;

constexpr const char* kToolPositions = "TOOL_POSITIONS";
constexpr const char* kToolchangeVars = "_TOOLCHANGE_VARS";
constexpr const char* kChangeTool = "CHANGE_TOOL";
constexpr const char* kParkTool = "PARK_TOOL";
constexpr const char* kSuiteApi = "indx_api";
constexpr const char* kLoadFilament = "LOAD_FILAMENT";
/// The Suite's load under its own name, which its LOAD_FILAMENT calls.
constexpr const char* kInnerLoad = "_INDX_FIL_LOAD";
constexpr const char* kCycleAll = "TC_CYCLE_ALL";
constexpr const char* kManualRemove = "MANUAL_TOOL_REMOVE";
constexpr const char* kManualSeat = "MANUAL_TOOL_SEAT";
constexpr const char* kSetToolFilament = "SET_TOOL_FILAMENT";
constexpr const char* kSetSpool = "INDX_SET_SPOOL";
constexpr const char* kSetMaterial = "INDX_SET_MATERIAL";
constexpr std::array<const char*, 3> kModeMacros = {"MODE_STEALTH", "MODE_NORMAL", "MODE_SPORT"};

/// A strict int: Klipper serializes these variables as JSON ints, and a
/// float or string here is a macro set this module does not understand.
std::optional<int> strict_int(const json& obj, const char* key) {
    const auto it = helix::json_util::read_integer_field(obj, key);
    if (!it) {
        return std::nullopt;
    }
    return *it;
}

/// The macro name a status key or object name refers to, upper-case; empty
/// when it is not a gcode_macro.
std::string macro_of(const std::string& key) {
    static constexpr std::string_view kPrefix = "gcode_macro ";
    if (key.size() <= kPrefix.size() ||
        helix::text_io::to_lower(std::string_view(key).substr(0, kPrefix.size())) != kPrefix) {
        return {};
    }
    return helix::text_io::to_upper(std::string_view(key).substr(kPrefix.size()));
}

/// `T<n>` -> n for 0 <= n < kMaxTools, else nullopt.
std::optional<int> tool_macro_index(const std::string& upper_macro) {
    if (upper_macro.size() < 2 || upper_macro[0] != 'T') {
        return std::nullopt;
    }
    const std::string_view digits = std::string_view(upper_macro).substr(1);
    if (!std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        return std::nullopt;
    }
    auto n = helix::text_io::parse_leading<int>(digits);
    if (!n || *n >= kMaxTools) {
        return std::nullopt;
    }
    return n;
}

/// The subscription key for @p macro: the config-case object name.
std::string macro_object(const PrinterDiscovery& hw, const char* macro) {
    const std::string configured = hw.macro_config_name(macro);
    return "gcode_macro " + (configured.empty() ? std::string(macro) : configured);
}

bool read_save_variables(const json& vars, Reading& r) {
    bool saw = false;
    if (auto v = strict_int(vars, "active_tool")) {
        r.active_tool = *v;
        saw = true;
    }
    if (auto v = strict_int(vars, "seat_suspect")) {
        r.seat_suspect = *v;
        saw = true;
    }
    if (auto v = strict_int(vars, "toolchange_count")) {
        r.toolchange_count = *v;
        saw = true;
    }
    // t<n>_spool: the spool INDX_SET_SPOOL recorded for tool n, 0 for none.
    helix::json_util::for_each_member(vars, [&](const std::string& key, const json& value) {
        if (key.size() < 8 || key[0] != 't' || key.compare(key.size() - 6, 6, "_spool") != 0) {
            return;
        }
        const std::string_view digits = std::string_view(key).substr(1, key.size() - 7);
        if (digits.empty() || !std::all_of(digits.begin(), digits.end(),
                                           [](char c) { return c >= '0' && c <= '9'; })) {
            return;
        }
        const auto tool = helix::text_io::parse_leading<int>(digits);
        if (!tool || *tool >= kMaxTools || !value.is_number_integer()) {
            return;
        }
        const int id = value.get<int>();
        r.tool_spool_ids[*tool] = id > 0 ? id : 0;
        saw = true;
    });
    return saw;
}

bool read_tool_positions(const json& obj, Reading& r) {
    bool saw = false;
    if (auto v = strict_int(obj, "tool_count")) {
        r.tool_count = std::clamp(*v, 0, kMaxTools);
        saw = true;
    }
    auto* nh = helix::json_util::find_array(obj, "no_heat_tools");
    if (nh != nullptr) {
        std::set<int> tools;
        helix::json_util::for_each_element(*nh, [&tools](const json& t) {
            if (t.is_number_integer()) {
                tools.insert(t.get<int>());
            }
        });
        r.no_heat_tools = std::move(tools);
        saw = true;
    }
    return saw;
}

bool read_toolchange_vars(const json& obj, Reading& r) {
    bool saw = false;
    if (auto v = strict_int(obj, "toolhead_state")) {
        r.toolhead_state = *v;
        saw = true;
    }
    if (const auto mode = helix::json_util::read_field<std::string>(obj, "mode")) {
        r.speed_mode = *mode;
        saw = true;
    }
    return saw;
}

bool read_presets(const json& obj, Reading& r) {
    auto* it = helix::json_util::find_object(obj, "filament_presets");
    if (it == nullptr) {
        return false;
    }
    std::map<std::string, FilamentPreset> presets;
    helix::json_util::for_each_member(*it, [&presets](const std::string& name, const json& preset) {
        if (!preset.is_object()) {
            return;
        }
        FilamentPreset p;
        p.temp_c = json_util::safe_float(preset, "temp");
        p.density = json_util::safe_float(preset, "density");
        p.heat_capacity = json_util::safe_float(preset, "hc");
        presets[name] = p;
    });
    r.presets = std::move(presets);
    return true;
}

ActionHint read_hint(const json& obj) {
    ActionHint hint;
    hint.allowed = helix::json_util::read_field<bool>(obj, "allowed").value_or(true);
    hint.why = helix::json_util::read_field<std::string>(obj, "why").value_or("");
    return hint;
}

std::optional<ScreenAction> read_action(const json& obj) {
    const auto cmd = helix::json_util::read_field<std::string>(obj, "cmd");
    if (!cmd || cmd->empty()) {
        return std::nullopt;
    }
    ScreenAction a;
    a.cmd = *cmd;
    a.confirmed = helix::json_util::read_field<std::string>(obj, "confirmed");
    a.hint = read_hint(obj);
    if (auto* tools = helix::json_util::find_object(obj, "tools")) {
        helix::json_util::for_each_member(*tools, [&a](const std::string& key, const json& value) {
            const auto tool = helix::text_io::parse_leading<int>(key);
            if (tool && *tool >= 0 && value.is_object()) {
                a.tools[*tool] = read_hint(value);
            }
        });
    }
    if (auto* modes = helix::json_util::find_object(obj, "modes")) {
        helix::json_util::for_each_member(*modes, [&a](const std::string& key, const json& value) {
            if (value.is_object()) {
                a.modes[helix::text_io::to_lower(key)] = read_hint(value);
            }
        });
    }
    return a;
}

/// indx_api.tools: INDX's record of each tool, in tool order.
std::optional<std::vector<ToolRecord>> read_tools(const json& value) {
    const json* tools = helix::json_util::find_array(value, "tools");
    if (tools == nullptr) {
        return std::nullopt;
    }
    std::vector<ToolRecord> out;
    for (const auto& t : *tools) {
        if (out.size() >= static_cast<size_t>(kMaxTools)) {
            break;
        }
        ToolRecord rec;
        if (t.is_object()) {
            rec.state = helix::json_util::read_field<std::string>(t, "state").value_or("");
            rec.material = helix::json_util::read_field<std::string>(t, "material").value_or("");
            // INDX keeps six hex digits, no '#'; anything else records no color.
            const auto hex = helix::json_util::read_field<std::string>(t, "color");
            if (hex && hex->size() == 6) {
                rec.color_rgb = helix::parse_hex_color(*hex);
            }
        }
        out.push_back(std::move(rec));
    }
    return out;
}

/// indx_api.stop: an object, or null for no stop since Klipper started.
std::optional<StopRecord> read_stop(const json& value) {
    const auto it = value.find("stop");
    if (it == value.end()) {
        return std::nullopt;
    }
    StopRecord stop;
    if (!it->is_object()) {
        return stop;
    }
    stop.reason = helix::json_util::read_field<std::string>(*it, "reason").value_or("");
    stop.source = helix::json_util::read_field<std::string>(*it, "source").value_or("");
    stop.check = helix::json_util::read_field<std::string>(*it, "check").value_or("");
    stop.tool = strict_int(*it, "tool").value_or(-1);
    stop.time = helix::json_util::read_field<double>(*it, "time").value_or(0.0);
    return stop;
}

/// indx_api.last_pickup or .last_park: an object, or null for none yet.
std::optional<ToolCheck> read_tool_check(const json& value, const char* key) {
    const auto it = value.find(key);
    if (it == value.end()) {
        return std::nullopt;
    }
    ToolCheck check;
    if (!it->is_object()) {
        return check;
    }
    check.tool = strict_int(*it, "tool").value_or(-1);
    check.ok = helix::json_util::read_field<bool>(*it, "ok").value_or(true);
    check.reason = helix::json_util::read_field<std::string>(*it, "reason").value_or("");
    return check;
}

/// The fields of indx_api.screen this module reads into @p r. Each wins over
/// the macro variable it replaces, so the caller applies it after them.
bool read_screen(const json& screen, Reading& r) {
    bool saw = false;
    if (const auto dc = helix::json_util::read_field<bool>(screen, "docks_calibrated")) {
        r.docks_calibrated = *dc;
        saw = true;
    }
    if (auto v = strict_int(screen, "seat_suspect")) {
        r.seat_suspect = *v;
        saw = true;
    }
    if (auto v = strict_int(screen, "toolchange_count")) {
        r.toolchange_count = *v;
        saw = true;
    }
    if (const auto mode = helix::json_util::read_field<std::string>(screen, "speed_mode")) {
        r.speed_mode = *mode;
        saw = true;
    }
    if (const auto printing = helix::json_util::read_field<bool>(screen, "printing")) {
        r.printing = *printing;
        saw = true;
    }
    if (const auto latch = helix::json_util::read_field<std::string>(screen, "latch")) {
        // The macro's own encoding: 0 locked, 2 open.
        if (*latch == "locked" || *latch == "open") {
            r.toolhead_state = *latch == "locked" ? 0 : 2;
            saw = true;
        }
    }
    if (auto* modes = helix::json_util::find_array(screen, "speed_modes")) {
        std::vector<std::string> names;
        helix::json_util::for_each_element(*modes, [&names](const json& m) {
            if (m.is_string()) {
                names.push_back(helix::text_io::to_lower(m.get<std::string>()));
            }
        });
        r.speed_modes = std::move(names);
        saw = true;
    }
    if (auto* actions = helix::json_util::find_object(screen, "actions")) {
        std::map<std::string, ScreenAction> read;
        helix::json_util::for_each_member(*actions,
                                          [&read](const std::string& name, const json& value) {
                                              if (!value.is_object()) {
                                                  return;
                                              }
                                              if (auto a = read_action(value)) {
                                                  read[name] = std::move(*a);
                                              }
                                          });
        r.actions = std::move(read);
        saw = true;
    }
    return saw;
}

const char* op_name(Op op) {
    switch (op) {
    case Op::Change:
        return "change";
    case Op::Park:
        return "park";
    case Op::Load:
        return "load";
    case Op::Unload:
        return "unload";
    case Op::SeatByHand:
        return "seat_by_hand";
    case Op::ReleaseByHand:
        return "release_by_hand";
    case Op::TestAllTools:
        return "test_all_tools";
    case Op::HeaterCal:
        return "heater_cal";
    case Op::FanCal:
        return "fan_cal";
    case Op::Speed:
        return "speed";
    case Op::Heat:
        return "heat";
    case Op::Setup:
        return "setup";
    case Op::SupportBundle:
        return "support_bundle";
    case Op::Status:
        return "status";
    }
    return "";
}

} // namespace

bool screen_api(const Reading& state) {
    return state.api == 1 && state.api_minor.value_or(0) >= 2 && state.actions.has_value();
}

const ScreenAction* screen_action(const Reading& state, Op op) {
    if (!screen_api(state)) {
        return nullptr;
    }
    const auto it = state.actions->find(op_name(op));
    return it == state.actions->end() ? nullptr : &it->second;
}

bool offers(const Reading& state, Op op, bool macro_has) {
    if (screen_api(state)) {
        return screen_action(state, op) != nullptr;
    }
    return macro_has;
}

ActionHint hint_for_tool(const ScreenAction& action, int tool) {
    const auto it = action.tools.find(tool);
    return it == action.tools.end() ? action.hint : it->second;
}

ActionHint hint_for_mode(const ScreenAction& action, std::string_view mode) {
    const auto it = action.modes.find(helix::text_io::to_lower(mode));
    return it == action.modes.end() ? action.hint : it->second;
}

std::string hint_reason(const ActionHint& hint) {
    if (hint.allowed) {
        return {};
    }
    return hint.why.empty() ? std::string(lv_tr("Not available now")) : hint.why;
}

std::optional<std::string> action_line(const ScreenAction& action, const ActionParams& params,
                                       bool user_asked) {
    const std::string& tmpl = user_asked && action.confirmed ? *action.confirmed : action.cmd;
    std::string line;
    size_t pos = 0;
    while (pos < tmpl.size()) {
        const size_t open = tmpl.find('{', pos);
        if (open == std::string::npos) {
            line += tmpl.substr(pos);
            break;
        }
        const size_t close = tmpl.find('}', open);
        if (close == std::string::npos) {
            return std::nullopt;
        }
        line += tmpl.substr(pos, open - pos);
        const std::string name = tmpl.substr(open + 1, close - open - 1);
        std::optional<std::string> value;
        if (name == "tool" && params.tool) {
            value = std::to_string(*params.tool);
        } else if (name == "temp" && params.temp) {
            value = std::to_string(*params.temp);
        } else if (name == "type" && params.type) {
            value = *params.type;
        } else if (name == "mode" && params.mode) {
            value = *params.mode;
        }
        if (!value || value->empty() || !IMoonrakerAPI::is_safe_gcode_param(*value)) {
            return std::nullopt;
        }
        line += *value;
        pos = close + 1;
    }
    if (line.find_first_of("\n;#") != std::string::npos) {
        return std::nullopt;
    }
    return line;
}

std::optional<Reading> read_status(const nlohmann::json& status) {
    if (!status.is_object()) {
        return std::nullopt;
    }
    Reading r;
    bool saw = false;
    const json* screen = nullptr;
    helix::json_util::for_each_member(status, [&](const std::string& key, const json& value) {
        if (!value.is_object()) {
            return;
        }
        if (key == kSuiteApi) {
            if (auto v = strict_int(value, "api")) {
                r.api = *v;
                saw = true;
            }
            if (auto v = strict_int(value, "api_minor")) {
                r.api_minor = *v;
                saw = true;
            }
            r.tools = read_tools(value);
            r.stop = read_stop(value);
            r.last_pickup = read_tool_check(value, "last_pickup");
            r.last_park = read_tool_check(value, "last_park");
            saw |= r.tools || r.stop || r.last_pickup || r.last_park;
            screen = helix::json_util::find_object(value, "screen");
            return;
        }
        if (key == "save_variables") {
            auto* vars = helix::json_util::find_object(value, "variables");
            if (vars != nullptr) {
                saw |= read_save_variables(*vars, r);
            }
            return;
        }
        const std::string macro = macro_of(key);
        if (macro == kToolPositions) {
            saw |= read_tool_positions(value, r);
        } else if (macro == kToolchangeVars) {
            saw |= read_toolchange_vars(value, r);
        } else if (macro == kLoadFilament) {
            saw |= read_presets(value, r);
        } else if (auto tool = tool_macro_index(macro)) {
            // None (Mainsail's "no spool", the variable's usual default), 0 and
            // a negative id all mean the tool holds no spool.
            const auto it = value.find("spool_id");
            if (it != value.end() && (it->is_null() || it->is_number_integer())) {
                const int id = it->is_null() ? 0 : it->get<int>();
                r.tool_spool_ids[*tool] = id > 0 ? id : 0;
                saw = true;
            }
        }
    });
    if (screen != nullptr) {
        saw |= read_screen(*screen, r);
    }
    if (!saw) {
        return std::nullopt;
    }
    return r;
}

namespace {

/// status.indx_api.screen for an API this module reads, or nullptr. Klipper
/// sends only the keys that changed, so a frame without `api` or `api_minor`
/// is read; one that states another `api`, or an `api_minor` below 2, is not.
const json* screen_of(const json& status) {
    if (!status.is_object()) {
        return nullptr;
    }
    const json* api = helix::json_util::find_object(status, kSuiteApi);
    if (api == nullptr) {
        return nullptr;
    }
    if (const auto major = strict_int(*api, "api"); major && *major != 1) {
        return nullptr;
    }
    if (const auto minor = strict_int(*api, "api_minor"); minor && *minor < 2) {
        return nullptr;
    }
    return helix::json_util::find_object(*api, "screen");
}

/// The value at @p key of @p obj as the frame carries it, JSON null included;
/// nullptr when absent.
const json* member(const json& obj, const std::string& key) {
    const auto it = obj.find(key);
    return it == obj.end() ? nullptr : &*it;
}

/// screen.offsets[@p tool].<@p axis> as carried: nullptr when absent, a JSON
/// null when INDX has never saved it (the axis or the tool's whole entry null).
const json* offset_slot(const json& status, int tool, char axis) {
    const json* screen = screen_of(status);
    if (screen == nullptr || tool < 0) {
        return nullptr;
    }
    const json* offsets = member(*screen, "offsets");
    if (offsets == nullptr) {
        return nullptr;
    }
    // One entry per tool: a list indexed by tool, or an object keyed by its number.
    const json* entry = nullptr;
    if (offsets->is_array() && static_cast<size_t>(tool) < offsets->size()) {
        entry = &(*offsets)[static_cast<size_t>(tool)];
    } else if (offsets->is_object()) {
        entry = member(*offsets, std::to_string(tool));
    }
    if (entry == nullptr || entry->is_null()) {
        return entry;
    }
    return entry->is_object() ? member(*entry, std::string(1, axis)) : nullptr;
}

const json* global_z_slot(const json& status) {
    const json* screen = screen_of(status);
    return screen != nullptr ? member(*screen, "global_z_offset") : nullptr;
}

/// @p value when it is a number; null and anything else are no reading.
const json* number_or_null(const json* value) {
    return value != nullptr && value->is_number() ? value : nullptr;
}

} // namespace

const json* screen_tool_offset(const json& status, int tool, char axis) {
    return number_or_null(offset_slot(status, tool, axis));
}

bool screen_tool_offset_cleared(const json& status, int tool, char axis) {
    const json* slot = offset_slot(status, tool, axis);
    return slot != nullptr && slot->is_null();
}

const json* screen_global_z_offset(const json& status) {
    return number_or_null(global_z_slot(status));
}

bool screen_global_z_offset_cleared(const json& status) {
    const json* slot = global_z_slot(status);
    return slot != nullptr && slot->is_null();
}

void merge(Reading& into, const Reading& update) {
    const auto take = [](auto& held, const auto& fresh) {
        if (fresh.has_value()) {
            held = fresh;
        }
    };
    take(into.active_tool, update.active_tool);
    take(into.seat_suspect, update.seat_suspect);
    take(into.toolchange_count, update.toolchange_count);
    take(into.toolhead_state, update.toolhead_state);
    take(into.speed_mode, update.speed_mode);
    take(into.tool_count, update.tool_count);
    take(into.no_heat_tools, update.no_heat_tools);
    take(into.docks_calibrated, update.docks_calibrated);
    take(into.presets, update.presets);
    take(into.api, update.api);
    take(into.api_minor, update.api_minor);
    take(into.actions, update.actions);
    take(into.speed_modes, update.speed_modes);
    take(into.tools, update.tools);
    take(into.stop, update.stop);
    take(into.last_pickup, update.last_pickup);
    take(into.last_park, update.last_park);
    take(into.printing, update.printing);
    for (const auto& [tool, id] : update.tool_spool_ids) {
        into.tool_spool_ids[tool] = id;
    }
}

bool present(const PrinterDiscovery& hw) {
    return hw.has_indx();
}

Contract check_contract(const PrinterDiscovery& hw) {
    Contract c;
    if (!hw.has_save_variables()) {
        c.missing.emplace_back("save_variables");
    }
    // The INDX Suite's indx_api registers CHANGE_TOOL as a command, not a macro.
    const auto& objects = hw.printer_objects();
    const bool suite = std::find(objects.begin(), objects.end(), kSuiteApi) != objects.end();
    for (const char* macro : {kToolPositions, kToolchangeVars, kChangeTool, kParkTool}) {
        if (macro == kChangeTool && suite) {
            continue;
        }
        if (!hw.has_macro(macro)) {
            c.missing.push_back(std::string("gcode_macro ") + macro);
        }
    }
    c.recognized = c.missing.empty();
    c.has_load_filament = hw.has_macro(kLoadFilament);
    c.has_speed_modes = std::all_of(kModeMacros.begin(), kModeMacros.end(),
                                    [&](const char* m) { return hw.has_macro(m); });
    c.has_cycle_all = hw.has_macro(kCycleAll);
    c.has_manual_tool_seat = hw.has_macro(kManualSeat);
    c.has_manual_tool_recovery = c.has_manual_tool_seat && hw.has_macro(kManualRemove);
    c.has_set_tool_filament = hw.has_macro(kSetToolFilament);
    c.has_set_spool = hw.has_macro(kSetSpool);
    c.has_set_material = hw.has_macro(kSetMaterial);
    c.has_measured_load = c.has_load_filament && measured_load(hw);
    return c;
}

bool measured_load(const PrinterDiscovery& hw) {
    if (!hw.has_macro(kInnerLoad)) {
        return false;
    }
    const CachedMacroInfo info = MacroParamCache::instance().get(kInnerLoad);
    return std::any_of(info.params.begin(), info.params.end(),
                       [](const MacroParam& p) { return p.name == "MEASURE"; });
}

std::optional<std::string> material_word(const std::string& material,
                                         const std::map<std::string, FilamentPreset>& presets) {
    if (auto preset = preset_for_material(material, presets)) {
        return preset;
    }
    std::string word = helix::text_io::to_upper(material);
    if (word.empty() || !IMoonrakerAPI::is_safe_material_param(word) ||
        word.find_first_of(" \t") != std::string::npos) {
        return std::nullopt;
    }
    return word;
}

std::string recorded_material(const Reading& state, int tool) {
    if (!state.tools || tool < 0 || static_cast<size_t>(tool) >= state.tools->size()) {
        return {};
    }
    return (*state.tools)[static_cast<size_t>(tool)].material;
}

std::string missing_text(const Contract& contract) {
    std::string text;
    for (const auto& name : contract.missing) {
        text += (text.empty() ? "" : ", ") + name;
    }
    return text;
}

bool macros_set_active_spool(const PrinterDiscovery& hw) {
    const auto& cache = MacroParamCache::instance();
    for (const auto& macro : hw.macros()) {
        if (macro == kChangeTool || tool_macro_index(macro)) {
            if (cache.get(macro).sets_active_spool) {
                return true;
            }
        }
    }
    return false;
}

nlohmann::json required_status_objects(const PrinterDiscovery& hw) {
    json objects = json::object();
    if (!present(hw)) {
        return objects;
    }
    objects["save_variables"] = helix::json_util::string_array({"variables"});
    // Klipper answers only for objects that exist, so this costs nothing on
    // INDX Macros, which has no indx_api.
    objects[kSuiteApi] = helix::json_util::string_array(
        {"api", "api_minor", "screen", "tools", "stop", "last_pickup", "last_park"});
    if (hw.has_macro(kToolPositions)) {
        objects[macro_object(hw, kToolPositions)] =
            helix::json_util::string_array({"tool_count", "no_heat_tools"});
    }
    if (hw.has_macro(kToolchangeVars)) {
        objects[macro_object(hw, kToolchangeVars)] =
            helix::json_util::string_array({"toolhead_state", "mode"});
    }
    if (hw.has_macro(kLoadFilament)) {
        objects[macro_object(hw, kLoadFilament)] =
            helix::json_util::string_array({"filament_presets"});
    }
    for (const auto& macro : hw.macros()) {
        if (tool_macro_index(macro)) {
            objects[macro_object(hw, macro.c_str())] = helix::json_util::string_array({"spool_id"});
        }
    }
    return objects;
}

bool has_tool_macro(const PrinterDiscovery& hw, int tool) {
    return hw.has_macro("T" + std::to_string(tool)); // DISPLAY_NUMBERING_OK: gcode macro name
}

std::string change_tool_gcode(bool tool_macro, int tool) {
    if (tool_macro) {
        return "T" + std::to_string(tool); // DISPLAY_NUMBERING_OK: gcode macro name
    }
    return fmt::format("{} TOOL={}", kChangeTool, tool);
}

std::string park_gcode() {
    return kParkTool;
}

std::optional<std::string>
preset_for_material(const std::string& material,
                    const std::map<std::string, FilamentPreset>& presets) {
    if (material.empty() || !IMoonrakerAPI::is_safe_material_param(material)) {
        return std::nullopt;
    }
    std::vector<std::string> keys;
    for (const auto& [key, preset] : presets) {
        if (IMoonrakerAPI::is_safe_gcode_param(key)) {
            keys.push_back(key);
        }
    }
    return match_material(material, keys);
}

std::string load_gcode(int tool, const std::string& material, int temp_c,
                       const std::map<std::string, FilamentPreset>& presets) {
    if (auto key = preset_for_material(material, presets)) {
        return fmt::format("{} TOOL={} TYPE={}", kLoadFilament, tool, *key);
    }
    return fmt::format("{} TOOL={} TEMP={}", kLoadFilament, tool, temp_c);
}

int config_tool_count() {
    const CachedMacroInfo info = MacroParamCache::instance().get(kToolPositions);
    auto it = info.variables.find("tool_count");
    if (it == info.variables.end()) {
        return 0;
    }
    return std::clamp(helix::text_io::parse_leading<int>(it->second).value_or(0), 0, kMaxTools);
}

std::string heat_blocked_reason(int active_tool, const std::set<int>& no_heat_tools) {
    if (active_tool < 0) {
        return lv_tr("No tool on the head");
    }
    if (no_heat_tools.count(active_tool)) {
        return fmt::format(fmt::runtime(lv_tr("{} has no hotend")), tool_text(active_tool));
    }
    return {};
}

namespace {

/// The checks every INDX command shares: a recognized contract and no tool
/// half seated on the head.
std::string contract_or_seat_reason(const Contract& contract, const Reading& state) {
    if (!contract.recognized) {
        return lv_tr("INDX macros not recognized");
    }
    return seat_fault_reason(state);
}

} // namespace

std::string seat_fault_reason(const Reading& state) {
    if (state.seat_suspect.value_or(-1) < 0) {
        return {};
    }
    return fmt::format(fmt::runtime(lv_tr("{} may be half seated on the head. Check it by hand.")),
                       tool_text(*state.seat_suspect));
}

int fault_tool(const Reading& state) {
    if (state.seat_suspect.value_or(-1) >= 0) {
        return *state.seat_suspect;
    }
    if (state.tools) {
        for (size_t i = 0; i < state.tools->size(); ++i) {
            if ((*state.tools)[i].state == "attention") {
                return static_cast<int>(i);
            }
        }
    }
    return -1;
}

std::string fault_reason(const Reading& state) {
    if (auto seat = seat_fault_reason(state); !seat.empty()) {
        return seat;
    }
    const int tool = fault_tool(state);
    if (tool < 0) {
        return {};
    }
    // INDX refuses a change with its own sentence for what is wrong at the head.
    if (const ScreenAction* change = screen_action(state, Op::Change)) {
        if (!change->hint.allowed && !change->hint.why.empty()) {
            return change->hint.why;
        }
    }
    return fmt::format(fmt::runtime(lv_tr("{} needs a check: INDX does not know whether it is "
                                          "seated on the head. Check it by hand.")),
                       tool_text(tool));
}

std::string motion_blocked_reason(const Contract& contract, const Reading& state, Op op, int tool) {
    if (!contract.recognized) {
        return lv_tr("INDX macros not recognized");
    }
    if (const ScreenAction* action = screen_action(state, op)) {
        return hint_reason(tool >= 0 ? hint_for_tool(*action, tool) : action->hint);
    }
    if (auto reason = contract_or_seat_reason(contract, state); !reason.empty()) {
        return reason;
    }
    if (state.docks_calibrated.has_value() && !*state.docks_calibrated) {
        return lv_tr("INDX dock positions are not calibrated");
    }
    return {};
}

std::string tool_text(int tool) {
    // INDX heads are labeled from 1 (AmsBackendIndx::kIndxTraits) unless the
    // per-printer setting says otherwise.
    return helix::ui::tool_label_in_form(
        helix::ui::LaneNoun::Tool,
        helix::ui::tool_number_style_with_setting(helix::ui::ToolNumberStyle::Physical),
        helix::ui::tool_label(tool), tool, helix::ui::ToolLabelForm::Full);
}

const char* speed_mode_option(SpeedMode mode) {
    switch (mode) {
    case SpeedMode::Stealth:
        return "Stealth";
    case SpeedMode::Normal:
        return "Normal";
    case SpeedMode::Sport:
        return "Sport";
    }
    return "Normal";
}

std::optional<SpeedMode> parse_speed_mode(std::string_view text) {
    const std::string lower = helix::text_io::to_lower(text);
    for (SpeedMode mode : kSpeedModes) {
        if (lower == helix::text_io::to_lower(speed_mode_option(mode))) {
            return mode;
        }
    }
    return std::nullopt;
}

std::string speed_mode_display(std::string_view mode) {
    std::string text = helix::text_io::to_lower(mode);
    if (!text.empty() && text[0] >= 'a' && text[0] <= 'z') {
        text[0] = static_cast<char>(text[0] - 'a' + 'A');
    }
    return text;
}

std::string speed_mode_gcode(SpeedMode mode) {
    return kModeMacros[static_cast<size_t>(mode)];
}

std::string cycle_all_gcode() {
    return kCycleAll;
}

std::string manual_remove_gcode() {
    return kManualRemove;
}

std::string manual_seat_gcode(int tool) {
    return fmt::format("{} TOOL={}", kManualSeat, tool);
}

Op calibration_op(HeaterCalibration which) {
    return which == HeaterCalibration::Heater ? Op::HeaterCal : Op::FanCal;
}

std::string calibration_gcode(HeaterCalibration which) {
    return which == HeaterCalibration::Heater ? "INDX_CALIBRATE" : "INDX_FAN_CALIBRATE";
}

std::string calibration_blocked_reason(const Contract& contract, const Reading& state,
                                       HeaterCalibration which, double nozzle_target_c) {
    // INDX's guided step fetches its own tool and settles the heater itself.
    if (contract.recognized && screen_api(state)) {
        return motion_blocked_reason(contract, state, calibration_op(which));
    }
    if (auto reason = contract_or_seat_reason(contract, state); !reason.empty()) {
        return reason;
    }
    if (auto reason = heat_blocked_reason(state.active_tool.value_or(-1),
                                          state.no_heat_tools.value_or(std::set<int>{}));
        !reason.empty()) {
        return reason;
    }
    if (which == HeaterCalibration::Heater && nozzle_target_c > 0) {
        return lv_tr("Turn the nozzle heater off first");
    }
    return {};
}

std::string set_spool_gcode(int tool, int spool_id) {
    return fmt::format("{} TOOL={} ID={}", kSetSpool, tool, spool_id > 0 ? spool_id : 0);
}

std::string set_material_gcode(int tool, const std::string& type, std::optional<std::uint32_t> rgb,
                               std::optional<int> temp_c) {
    std::string line = fmt::format("{} TOOL={} TYPE={}", kSetMaterial, tool, type);
    if (rgb) {
        line += fmt::format(" COLOR={:06x}", *rgb & 0xFFFFFFu);
    }
    if (temp_c) {
        line += fmt::format(" TEMP={}", *temp_c);
    }
    return line;
}

std::string set_tool_filament_gcode(int tool, const FilamentPreset& preset) {
    return fmt::format("{} TOOL={} DENSITY={:.3f} HEAT_CAPACITY={:.3f}", kSetToolFilament, tool,
                       preset.density, preset.heat_capacity);
}

bool supports_seat_by_hand(const PrinterDiscovery& hw) {
    if (!present(hw)) {
        return false;
    }
    const Contract contract = check_contract(hw);
    return contract.recognized && contract.has_manual_tool_seat;
}

std::string seat_confirm_message(int tool) {
    return fmt::format(fmt::runtime(lv_tr("Hold {} fully on the head. The latch locks onto it "
                                          "and it becomes the mounted tool.")),
                       tool_text(tool));
}

std::string remove_confirm_message(int tool) {
    return fmt::format(fmt::runtime(lv_tr("The latch opens and {} can drop. Hold it before you "
                                          "continue, then put it in its dock.")),
                       tool_text(tool));
}

} // namespace helix::indx
