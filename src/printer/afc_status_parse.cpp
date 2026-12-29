// src/printer/afc_status_parse.cpp
// SPDX-License-Identifier: GPL-3.0-or-later

#include "afc_status_parse.h"

#include "ace_slot_parse.h"
#include "afc_defaults.h"
#include "ams_status_json.h"
#include "core/text_io.h"
#include "filament_slot_override_store.h"
#include "humidity_sensor_types.h"
#include "json_utils.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <iterator>
#include <unordered_set>

namespace helix::afc {
namespace {

bool all_digits(const std::string& s) {
    return std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
}

/// The strings in @p obj[key] when it is an array; non-string elements skipped.
std::optional<std::vector<std::string>> read_string_list(const nlohmann::json& obj,
                                                         const char* key) {
    auto* it = helix::json_util::find_array(obj, key);
    if (it == nullptr) {
        return std::nullopt;
    }
    std::vector<std::string> out;
    for (const auto& v : *it) {
        if (v.is_string()) {
            out.push_back(v.get<std::string>());
        }
    }
    return out;
}

/// @p obj[key] when it is a JSON integer.
std::optional<int> read_integer_field(const nlohmann::json& obj, const char* key) {
    const auto* it = json_util::find_member(obj, key);
    return it == nullptr ? std::nullopt : ams::read_integer(*it);
}

template <typename T> Clearable<T> read_clearable(const nlohmann::json& obj, const char* key) {
    const auto* it = json_util::find_member(obj, key);
    if (it == nullptr) {
        return std::nullopt;
    }
    if (it->is_null()) {
        return std::optional<T>{};
    }
    if (auto v = ams::read_scalar<T>(*it)) {
        return std::optional<T>{std::move(*v)};
    }
    return std::nullopt;
}

/// A temperature key: rounded to whole degrees, or null for AFC's eject clear.
Clearable<int> read_temperature(const nlohmann::json& obj, const char* key) {
    const auto* it = json_util::find_member(obj, key);
    if (it == nullptr) {
        return std::nullopt;
    }
    if (it->is_number()) {
        return std::optional<int>{static_cast<int>(std::lround(it->get<double>()))};
    }
    if (it->is_null()) {
        return std::optional<int>{};
    }
    return std::nullopt;
}

std::optional<ams::ColorReading> read_color(const nlohmann::json& obj, const char* key) {
    if (auto v = ams::read_field<std::string>(obj, key)) {
        return ams::read_lane_color(*v);
    }
    return std::nullopt;
}

// AFC's spool vendor, as a value, a clear or nothing. lane_data spells it
// `vendor_name` (the key Happy Hare established there) and get_status
// `spool_vendor` (AFCLane's attribute, #833). An empty string is AFC stating
// the lane has no vendor: its clear_values() and an unlink publish one. A
// missing key is a delta that left the vendor alone.
std::optional<std::string> read_vendor(const nlohmann::json& src) {
    for (const char* key : {"vendor_name", "spool_vendor"}) {
        if (auto v = ams::read_field<std::string>(src, key)) {
            return v;
        }
    }
    return std::nullopt;
}

/// lane_data's presence keys. AFC's own records carry none of them, and absent
/// means unchanged: defaulting would clobber the status AFC_stepper derived.
/// `loaded` is hub-loaded; only tool_loaded puts filament at the extruder.
std::optional<SlotStatus> lane_data_status(const nlohmann::json& lane) {
    if (ams::read_field<bool>(lane, "tool_loaded").value_or(false)) {
        return SlotStatus::LOADED;
    }
    if (ams::read_field<bool>(lane, "loaded").value_or(false)) {
        return SlotStatus::AVAILABLE;
    }
    using json_util::has_member;
    const bool has_status_key = has_member(lane, "tool_loaded") || has_member(lane, "loaded") ||
                                has_member(lane, "available") || has_member(lane, "empty");
    if (!has_status_key) {
        return std::nullopt;
    }
    if (ams::read_field<bool>(lane, "available").value_or(false)) {
        return SlotStatus::AVAILABLE;
    }
    if (ams::read_field<bool>(lane, "empty").value_or(false)) {
        return SlotStatus::EMPTY;
    }
    return SlotStatus::AVAILABLE;
}

UnitsDelta parse_units(const nlohmann::json& units_json) {
    UnitsDelta d;
    helix::json_util::for_each_element(units_json, [&](const nlohmann::json& unit_json) {
        // Flat string form: "OpenAMS AMS_1", "Box_Turtle Turtle_1"
        if (unit_json.is_string()) {
            const std::string unit_str = unit_json.get<std::string>();
            const auto space_pos = unit_str.find(' ');
            if (space_pos != std::string::npos) {
                UnitRef ref;
                ref.type = unit_str.substr(0, space_pos);
                ref.name = unit_str.substr(space_pos + 1);
                ref.klipper_key = unit_klipper_key(ref.type, ref.name);
                d.refs.push_back(std::move(ref));
            }
            d.entries.emplace_back();
            return;
        }
        if (!unit_json.is_object()) {
            d.entries.emplace_back();
            return;
        }
        // Object form: {"name": "...", "lanes": [...], "connected": ...}
        UnitEntry entry;
        entry.name = ams::read_field<std::string>(unit_json, "name");
        entry.connected = ams::read_field<bool>(unit_json, "connected");
        if (auto lanes = read_string_list(unit_json, "lanes")) {
            const std::string name = entry.name.value_or("");
            if (!name.empty() && !lanes->empty()) {
                d.lane_map[name] = std::move(*lanes);
            }
        }
        d.entries.emplace_back(std::move(entry));
    });
    return d;
}

std::vector<AfcExtruderInfo> parse_system_extruders(const nlohmann::json& extruders_json) {
    std::vector<std::string> names;
    json_util::for_each_member(extruders_json, [&](const std::string& key, const nlohmann::json&) {
        names.push_back(key);
    });
    std::sort(names.begin(), names.end());

    std::vector<AfcExtruderInfo> out;
    for (const auto& name : names) {
        const auto& ext = extruders_json[name];
        if (!ext.is_object()) {
            continue;
        }
        AfcExtruderInfo info;
        info.name = name;
        // null or any other type leaves no lane loaded
        if (auto v = ams::read_field<std::string>(ext, "lane_loaded")) {
            info.lane_loaded = std::move(*v);
        }
        if (auto lanes = read_string_list(ext, "lanes")) {
            info.available_lanes = std::move(*lanes);
        }
        out.push_back(std::move(info));
    }
    return out;
}

} // namespace

LaneIdentity read_lane_identity(const nlohmann::json& lane, LaneSurface surface) {
    LaneIdentity id;
    // AFC writes "#RRGGBB"; clear_values() writes '' on eject and SET_COLOR with
    // no value stores the bare '#', both clears. Anything else that will not
    // parse is a value we cannot read, not a lane with no colour.
    id.color = read_color(lane, "color");
    id.material = ams::read_field<std::string>(lane, "material");
    // get_status reports an empty lane's material as null (AFC's None), and a
    // delta carries a key only when it changed, so a null here is AFC
    // clearing the material.
    if (surface == LaneSurface::Status && !id.material) {
        if (const auto* it = json_util::find_member(lane, "material"); it && it->is_null()) {
            id.material = std::string{};
        }
    }

    // The filament name AFC copied out of Spoolman. get_status calls it
    // `filament_name`, AFCLane's attribute; lane_data uses `name`, the shared
    // spelling Happy Hare publishes (#833), and the attribute name defensively.
    // get_status is not offered `name`: there it would be the lane's own name.
    // The key lists are static: an initializer_list chosen by a ternary dies with
    // the full expression, leaving the loop reading freed storage.
    static constexpr const char* kLaneDataNameKeys[] = {"name", "filament_name"};
    static constexpr const char* kStatusNameKeys[] = {"filament_name"};
    const bool lane_data = surface == LaneSurface::LaneData;
    const char* const* keys = lane_data ? kLaneDataNameKeys : kStatusNameKeys;
    const size_t key_count = lane_data ? std::size(kLaneDataNameKeys) : std::size(kStatusNameKeys);
    for (size_t i = 0; i < key_count; ++i) {
        if (auto v = ams::read_field<std::string>(lane, keys[i])) {
            id.spool_name = std::move(*v);
            break;
        }
    }

    // JSON null is AFC dropping the link (clear_values() sets spool_id=None on
    // eject); a float or a string is neither a link nor a clear.
    if (auto v = read_integer_field(lane, "spool_id")) {
        id.spool_id = std::optional<int>{*v};
    } else if (const auto* sid = json_util::find_member(lane, "spool_id"); sid && sid->is_null()) {
        id.spool_id = std::optional<int>{};
    }

    id.brand = read_vendor(lane);
    return id;
}

LaneStatusDelta parse_lane_status(const nlohmann::json& data) {
    LaneStatusDelta d;
    d.identity = read_lane_identity(data, LaneSurface::Status);

    d.prep = ams::read_field<bool>(data, "prep");
    d.load = ams::read_field<bool>(data, "load");
    d.loaded_to_hub = ams::read_field<bool>(data, "loaded_to_hub");
    d.selector = ams::read_field<bool>(data, "selector");
    d.buffer_status = ams::read_field<std::string>(data, "buffer_status");
    d.filament_status = ams::read_field<std::string>(data, "filament_status");
    d.filament_status_led = ams::read_field<std::string>(data, "filament_status_led");
    d.endstops = ams::read_field<std::string>(data, "endstops");
    d.dist_hub = ams::read_field<float>(data, "dist_hub");
    d.unit_position = read_integer_field(data, "lane");

    // TD-1 scanner reading: empty strings mean no scan; the colour is bare hex.
    d.td1_color = read_color(data, "td1_color");
    if (const auto* td1_td = json_util::find_member(data, "td1_td")) {
        d.td1_td = ams::read_scalar<float>(*td1_td).value_or(-1.0f);
    }
    d.td1_scan_time = ams::read_field<std::string>(data, "td1_scan_time");

    // Firmware carries these as BARE hex strings, having split Spoolman's
    // comma-joined `multi_color_hexes`. Normalise to the '#'-prefixed
    // comma-joined form every other backend uses.
    auto* hexes = helix::json_util::find_array(data, "multi_color_hexes");
    if (hexes != nullptr) {
        std::string joined;
        for (const auto& hex : *hexes) {
            if (!hex.is_string()) {
                continue;
            }
            const std::string h = hex.get<std::string>();
            if (h.empty()) {
                continue;
            }
            if (!joined.empty()) {
                joined += ',';
            }
            if (h[0] != '#') {
                joined += '#';
            }
            joined += h;
        }
        d.multi_color_hexes = std::move(joined);
    }

    d.bed_temp = read_temperature(data, "bed_temp");
    // AFC_spool fills this from the linked spool's settings_extruder_temp: one
    // recommended print temperature, not a range, and None until a spool links.
    d.extruder_temp = read_temperature(data, "extruder_temp");
    d.weight = ams::read_field<float>(data, "weight");
    d.initial_weight = ams::read_field<float>(data, "initial_weight");
    d.remember_spool = ams::read_field<bool>(data, "remember_spool");

    d.tool_loaded = ams::read_field<bool>(data, "tool_loaded");
    d.status = ams::read_field<std::string>(data, "status");
    d.presence_reading = d.tool_loaded || d.status || json_util::has_member(data, "prep") ||
                         json_util::has_member(data, "load");

    if (const auto* map = json_util::find_member(data, "map")) {
        d.map = parse_lane_map(*map);
    }
    if (const auto* current_map = json_util::find_member(data, "current_map")) {
        d.current_map = parse_lane_map(*current_map);
    }
    d.hub = ams::read_field<std::string>(data, "hub");
    d.extruder = ams::read_field<std::string>(data, "extruder");
    d.runout_lane = read_clearable<std::string>(data, "runout_lane");
    return d;
}

SlotStatus lane_slot_status(bool tool_loaded, const std::string& status, bool prep, bool load) {
    // The lane `status` vocabulary is closed: AFCLaneState in AFC_lane.py
    // (v1.2.0; v1.1.0 is the same list minus "Infinite Runout").
    //
    // "Loaded" means loaded to the HUB. The two that mean toolhead are "Tooled"
    // and "Tool Loaded", the latter set the moment filament trips the
    // pre-extruder sensor. There is no "Ready" lane status in any AFC version:
    // that word belongs to the separate `filament_status` field.
    if (tool_loaded || status == "Tooled" || status == "Tool Loaded") {
        return SlotStatus::LOADED;
    }
    if (status == "Loaded" || prep || load) {
        return SlotStatus::AVAILABLE;
    }
    // "None", empty, or an unrecognized word such as "Error" after a failed load:
    // prep, load and tool_loaded are all false here, so nothing is physically
    // present. A lane error is reported separately from the status.
    return SlotStatus::EMPTY;
}

// Two wire shapes are live at once. Before virtual tools (AFC #605) a lane's
// map is a single "T0" string; from #605 on it is ALWAYS a list, even for a
// lane with one tool and with virtual tools disabled.
//
// The tool number must be ALL digits: a laxer parse would read a comma-joined
// "T14,13" as a confident, wrong, single mapping.
std::vector<int> parse_lane_map(const nlohmann::json& map_value) {
    auto parse_one = [](const nlohmann::json& value, std::vector<int>& out) {
        if (!value.is_string()) {
            return;
        }
        const std::string token = value.get<std::string>();
        if (token.size() < 2 || token[0] != 'T') {
            return;
        }
        const std::string digits = token.substr(1);
        if (!all_digits(digits)) {
            return;
        }
        const auto tool = text_io::parse_leading<int>(digits);
        if (tool && *tool >= 0 && *tool <= kMaxToolNumber) {
            out.push_back(*tool);
        }
    };

    std::vector<int> tools;
    if (map_value.is_array()) {
        for (const auto& entry : map_value) {
            parse_one(entry, tools);
        }
    } else {
        parse_one(map_value, tools);
    }
    return tools;
}

int lane_data_tool_key(const std::string& key) {
    if (key.size() < 2 || key[0] != 'T' || !all_digits(key.substr(1))) {
        return -1;
    }
    const int tool = text_io::parse_leading<int>(key.substr(1)).value_or(-1);
    return tool <= kMaxToolNumber ? tool : -1;
}

std::vector<LaneDataRecord> parse_lane_data(const nlohmann::json& lane_data) {
    std::vector<LaneDataRecord> out;
    if (!lane_data.is_object()) {
        return out;
    }
    json_util::for_each_member(lane_data, [&](const std::string& key, const nlohmann::json& value) {
        if (!value.is_object()) {
            return;
        }
        // HelixScreen's bypass spool record describes no lane of AFC's, though
        // its key can match one: AFC names lanes from 0 and the record sits at
        // `lane1`. A firmware copy left by another filament system is no more so.
        if (ams::is_bypass_record(value) || ams::is_firmware_copy(value)) {
            return;
        }
        LaneDataRecord r;
        r.key = key;
        r.tool = lane_data_tool_key(r.key);
        r.identity = read_lane_identity(value, LaneSurface::LaneData);
        r.status = lane_data_status(value);
        out.push_back(std::move(r));
    });
    return out;
}

// send_jsonrpc delivers the whole JSON-RPC message, so the payload sits at
// result.value (prestonbrown/helixscreen#1148). Deliberately strict about the
// envelope: a payload is an arbitrary object, so "envelope or payload?" cannot
// be decided from its shape.
const nlohmann::json& database_item_value(const nlohmann::json& response) {
    static const nlohmann::json kNull;
    if (!response.is_object()) {
        return kNull;
    }
    auto* result = helix::json_util::find_object(response, "result");
    if (result == nullptr) {
        return kNull;
    }
    const auto* value = json_util::find_member(*result, "value");
    return value != nullptr ? *value : kNull;
}

// The Klipper object prefix is "AFC_" + the type with underscores removed
// ("Box_Turtle" -> "AFC_BoxTurtle"), except ViViD, whose module file is
// lowercase.
std::string unit_klipper_key(const std::string& type, const std::string& name) {
    std::string klipper_type;
    if (type == "ViViD") {
        klipper_type = "vivid";
    } else {
        klipper_type = type;
        klipper_type.erase(std::remove(klipper_type.begin(), klipper_type.end(), '_'),
                           klipper_type.end());
    }
    return "AFC_" + klipper_type + " " + name;
}

bool is_unit_lane_class_object(std::string_view object_name) {
    constexpr std::string_view kPrefix = "AFC_";
    constexpr std::string_view kLaneSuffix = "_lane";
    const size_t space = object_name.find(' ');
    if (space == std::string_view::npos || object_name.substr(0, kPrefix.size()) != kPrefix) {
        return false;
    }
    const std::string_view type = object_name.substr(kPrefix.size(), space - kPrefix.size());
    // "AFC_lane" itself is the alias every lane registers, not a unit type's class.
    return type.size() > kLaneSuffix.size() &&
           type.substr(type.size() - kLaneSuffix.size()) == kLaneSuffix;
}

std::vector<std::string> distinct_status_objects(const std::vector<std::string>& afc_objects) {
    constexpr std::string_view kStepper = "AFC_stepper ";
    constexpr std::string_view kLane = "AFC_lane ";
    const auto suffix_after = [](std::string_view name, std::string_view prefix) {
        return name.size() > prefix.size() && name.substr(0, prefix.size()) == prefix
                   ? name.substr(prefix.size())
                   : std::string_view{};
    };
    std::unordered_set<std::string_view> lane_names;
    for (const auto& name : afc_objects) {
        if (const auto lane = suffix_after(name, kLane); !lane.empty()) {
            lane_names.insert(lane);
        }
    }
    std::vector<std::string> out;
    out.reserve(afc_objects.size());
    for (const auto& name : afc_objects) {
        const auto stepper = suffix_after(name, kStepper);
        if (is_unit_lane_class_object(name) ||
            (!stepper.empty() && lane_names.count(stepper) != 0)) {
            continue;
        }
        out.push_back(name);
    }
    return out;
}

StateDelta parse_state(const nlohmann::json& afc) {
    StateDelta d;

    if (auto v = ams::read_field<std::string>(afc, "version"); v && !v->empty()) {
        d.version = std::move(*v);
    }

    // current_lane first, then current_load; an empty string is absent.
    d.loaded_lane = ams::read_field<std::string>(afc, "current_lane").value_or("");
    d.current_load = ams::read_field<std::string>(afc, "current_load");
    if (d.loaded_lane.empty() && d.current_load) {
        d.loaded_lane = *d.current_load;
    }
    const auto* current_lane = json_util::find_member(afc, "current_lane");
    const auto* current_load = json_util::find_member(afc, "current_load");
    d.mentions_lane = current_lane != nullptr;
    d.mentions_load = current_load != nullptr;

    d.current_state = ams::read_field<std::string>(afc, "current_state");

    // current_toolchange on the wire is a 1-BASED count of changes started (AFC
    // clamps its internal -1 to 0 on the way out), so it is exactly the number
    // AFC prints in "Change N out of M". Subtract one for the 0-based index,
    // floored at the -1 "none yet" sentinel.
    if (auto v = read_integer_field(afc, "current_toolchange")) {
        d.toolchange_index = std::max(-1, *v - 1);
    }
    d.number_of_toolchanges = read_integer_field(afc, "number_of_toolchanges");

    auto* msg = helix::json_util::find_object(afc, "message");
    if (msg != nullptr) {
        if (auto text = ams::read_field<std::string>(*msg, "message")) {
            d.message =
                Message{std::move(*text), ams::read_field<std::string>(*msg, "type").value_or("")};
        }
    }

    const auto* lanes = json_util::find_object(afc, "lanes");
    if (lanes) {
        d.lanes = parse_lane_data(*lanes);
    }
    const auto* lane_list = json_util::find_array(afc, "lanes");
    d.no_lanes = lane_list != nullptr && lane_list->empty();
    const auto* units = json_util::find_array(afc, "units");
    if (units) {
        d.units = parse_units(*units);
    }

    d.hubs = read_string_list(afc, "hubs");
    d.buffers = read_string_list(afc, "buffers");
    d.extruders = read_string_list(afc, "extruders");
    d.next_lane = read_clearable<std::string>(afc, "next_lane");
    d.position_saved = ams::read_field<bool>(afc, "position_saved");
    // AFC publishes false, not null, when Spoolman is off.
    d.spoolman = ams::read_field<std::string>(afc, "spoolman");
    if (const auto* spoolman = json_util::find_member(afc, "spoolman")) {
        d.spoolman_configured = spoolman->is_string();
    }
    d.maps = read_string_list(afc, "maps");
    // Virtual-tools firmware (#832) publishes this whatever the opt-in's value;
    // presence alone is the signal.
    d.multiple_tool_mapping = ams::read_field<bool>(afc, "multiple_tool_mapping");
    d.quiet_mode = ams::read_field<bool>(afc, "quiet_mode");
    d.led_state = ams::read_field<bool>(afc, "led_state");

    auto* system = helix::json_util::find_object(afc, "system");
    if (system != nullptr) {
        d.num_extruders = read_integer_field(*system, "num_extruders");
        auto* exts = helix::json_util::find_object(*system, "extruders");
        if (exts != nullptr) {
            d.system_extruders = parse_system_extruders(*exts);
        }
    }

    d.error_state = ams::read_field<bool>(afc, "error_state");
    d.bypass_state = ams::read_field<bool>(afc, "bypass_state");
    return d;
}

HubDelta parse_hub(const nlohmann::json& data) {
    return HubDelta{ams::read_field<bool>(data, "state"),
                    ams::read_field<float>(data, "afc_bowden_length"),
                    ams::read_field<bool>(data, "cut")};
}

BufferDelta parse_buffer(const nlohmann::json& data) {
    BufferDelta d;
    d.lanes = read_string_list(data, "lanes");
    d.fault_detection_enabled = ams::read_field<bool>(data, "fault_detection_enabled");
    d.distance_to_fault = ams::read_field<float>(data, "distance_to_fault");
    d.error_sensitivity = ams::read_field<float>(data, "error_sensitivity");
    d.state = ams::read_field<std::string>(data, "state");
    // null whenever the buffer is disabled or no lane is loaded (v1.2.0+).
    d.active_lane = read_clearable<std::string>(data, "active_lane");
    d.rotation_distance = read_clearable<float>(data, "rotation_distance");
    d.fault_timer = read_clearable<float>(data, "fault_timer");
    // AFC seeds _last_multiplier with an int 1, so any number is accepted.
    d.multiplier = ams::read_field<float>(data, "multiplier");
    d.multiplier_high = ams::read_field<float>(data, "multiplier_high");
    d.multiplier_low = ams::read_field<float>(data, "multiplier_low");
    // `type: FPS_PSF` only; a TurtleNeck buffer sends none of these.
    d.fps_value = ams::read_field<float>(data, "fps_value");
    d.smoothed_fps = ams::read_field<float>(data, "smoothed_fps");
    d.set_point = ams::read_field<float>(data, "set_point");
    return d;
}

BufferMotion buffer_motion(const std::string& state) {
    if (state == "Advancing") {
        return BufferMotion::Expanded;
    }
    if (state == "Trailing") {
        return BufferMotion::Compressed;
    }
    return BufferMotion::Unknown;
}

void apply_buffer_delta(BufferHealth& health, const BufferDelta& d) {
    if (d.fault_detection_enabled) {
        health.fault_detection_enabled = *d.fault_detection_enabled;
    }
    if (d.distance_to_fault) {
        health.distance_to_fault = *d.distance_to_fault;
    }
    if (d.error_sensitivity) {
        health.error_sensitivity = *d.error_sensitivity;
    }
    if (d.state) {
        health.state = *d.state;
        health.motion = buffer_motion(health.state);
    }
    if (d.active_lane) {
        health.active_lane = d.active_lane->value_or("");
    }
    if (d.rotation_distance) {
        health.rotation_distance = d.rotation_distance->value_or(-1.0f);
    }
    if (d.fault_timer) {
        health.fault_timer = d.fault_timer->value_or(-1.0f);
    }
    if (d.multiplier) {
        health.multiplier = *d.multiplier;
    }
    if (d.multiplier_high) {
        health.multiplier_high = *d.multiplier_high;
    }
    if (d.multiplier_low) {
        health.multiplier_low = *d.multiplier_low;
    }
    if (d.smoothed_fps) {
        health.smoothed_fps = *d.smoothed_fps;
        health.fps_reported = true;
    }
    if (d.fps_value) {
        health.fps_value = *d.fps_value;
    }
    if (d.set_point) {
        health.fps_set_point = *d.set_point;
    }
}

bool toolhead_sensor_pin_fitted(std::string_view pin) {
    const std::string v = text_io::to_lower(std::string(pin));
    return !v.empty() && v != "buffer" && v != "none" && v != "unknown";
}

ExtruderObjectDelta parse_extruder_object(const nlohmann::json& data) {
    ExtruderObjectDelta d;
    d.tool_start = ams::read_field<bool>(data, "tool_start_status");
    d.tool_end = ams::read_field<bool>(data, "tool_end_status");
    d.tool_start_pin = read_clearable<std::string>(data, "tool_start");
    d.tool_end_pin = read_clearable<std::string>(data, "tool_end");
    // Absent on older AFC, which is not the same as reported false.
    d.on_shuttle = ams::read_field<bool>(data, "on_shuttle");
    // null is set_unloaded() saying nothing is seated here.
    d.lane_loaded = read_clearable<std::string>(data, "lane_loaded");
    // Toolchanger state (AFC v1.2.0 #768).
    d.status = ams::read_field<std::string>(data, "status");
    d.next_pickup = ams::read_field<bool>(data, "next_pickup");
    d.is_standalone = ams::read_field<bool>(data, "is_standalone");
    d.tool_stn = ams::read_field<float>(data, "tool_stn");
    d.tool_stn_unload = ams::read_field<float>(data, "tool_stn_unload");
    d.tool_sensor_after_extruder = ams::read_field<float>(data, "tool_sensor_after_extruder");
    return d;
}

bool is_afc_prompt_title(const std::string& title) {
    static constexpr const char* kParts[] = {"AFC", "Calibrat", "TD-1"};
    static constexpr const char* kTitles[] = {"Loading Lane", "Unloading Lane",
                                              "Checking toolhead temperature", "Moving extruder",
                                              "Iteration Count"};
    return std::any_of(
               std::begin(kParts), std::end(kParts),
               [&title](const char* part) { return title.find(part) != std::string::npos; }) ||
           std::any_of(std::begin(kTitles), std::end(kTitles),
                       [&title](const char* fixed) { return title == fixed; });
}

bool ace_dryer_running(const std::string& status) {
    const std::string word = text_io::to_lower(status);
    static constexpr const char* kIdle[] = {"",     "stop", "stopped", "stopping",
                                            "idle", "off",  "none"};
    return std::none_of(std::begin(kIdle), std::end(kIdle),
                        [&word](const char* idle) { return word == idle; });
}

namespace {

std::optional<int> read_whole_number(const nlohmann::json& data, const char* key) {
    const auto v = ams::read_field<float>(data, key);
    if (!v) {
        return std::nullopt;
    }
    return static_cast<int>(std::lround(*v));
}

// An ACE slot's tag: the material and color of a slot whose RFID read
// identified its spool, read as the ACE backend reads the same hub's slots.
std::optional<ams::TagReading> ace_slot_tag(const nlohmann::json& slot) {
    if (!slot.is_object() || helix::ace::read_tag_state(slot) != helix::ace::TagRead::Identified) {
        return std::nullopt;
    }
    ams::TagReading tag;
    tag.material = helix::ace::read_slot_material(slot);
    if (const auto* color = json_util::find_member(slot, "color")) {
        tag.color_rgb = helix::ace::parse_slot_color(*color);
    }
    if (tag.empty()) {
        return std::nullopt;
    }
    return tag;
}

// A CFS tag as AFC_CFS.py decode_rfid_record() publishes it: `material` (null
// for a code the unit has no name for), bare-hex `color`, `weight` in grams and
// a Spoolman `spool_id`.
std::optional<ams::TagReading> cfs_lane_tag(const nlohmann::json& tag_json) {
    if (!tag_json.is_object()) {
        return std::nullopt;
    }
    ams::TagReading tag;
    if (auto material = ams::read_field<std::string>(tag_json, "material");
        material && !material->empty()) {
        tag.material = std::move(*material);
    }
    if (auto color = read_color(tag_json, "color");
        color && color->kind == ams::ColorReadingKind::Observed) {
        tag.color_rgb = color->rgb;
    }
    if (auto weight = ams::read_field<float>(tag_json, "weight"); weight && *weight > 0.0f) {
        tag.total_weight_g = *weight;
    }
    if (auto id = read_integer_field(tag_json, "spool_id"); id && *id > 0) {
        tag.spoolman_id = *id;
    }
    if (tag.empty()) {
        return std::nullopt;
    }
    return tag;
}

std::optional<std::map<std::string, std::optional<ams::TagReading>>>
parse_cfs_lane_tags(const nlohmann::json& data) {
    auto* cfs = helix::json_util::find_object(data, "cfs");
    if (cfs == nullptr) {
        return std::nullopt;
    }
    auto* lanes = helix::json_util::find_object(*cfs, "lanes");
    if (lanes == nullptr) {
        return std::nullopt;
    }
    std::map<std::string, std::optional<ams::TagReading>> out;
    json_util::for_each_member(*lanes, [&](const std::string& key, const nlohmann::json& value) {
        if (const auto* tag = json_util::find_member(value, "tag")) {
            out[key] = cfs_lane_tag(*tag);
        }
    });
    return out;
}

constexpr const char* kAceKeys[] = {
    "ace_dryer",    "ace_dryer_target", "ace_dryer_remain", "ace_dryer_duration", "ace_temp",
    "ace_humidity", "ace_slots",        "ace_status",       "ace_action",         "ace_dry_rotate"};

std::optional<AceUnitDelta> parse_ace_unit(const nlohmann::json& data) {
    if (std::none_of(std::begin(kAceKeys), std::end(kAceKeys),
                     [&data](const char* key) { return json_util::has_member(data, key); })) {
        return std::nullopt;
    }
    AceUnitDelta ace;
    ace.dryer_status = ams::read_field<std::string>(data, "ace_dryer");
    ace.dryer_target_c = ams::read_field<float>(data, "ace_dryer_target");
    // AFC passes the firmware's dryer times through unconverted.
    if (const auto v = read_whole_number(data, "ace_dryer_remain")) {
        ace.dryer_remaining_min = helix::ace::dryer_remaining_minutes(*v);
    }
    if (const auto v = read_whole_number(data, "ace_dryer_duration")) {
        ace.dryer_duration_min = helix::ace::dryer_duration_minutes(*v);
    }
    ace.dry_rotate = ams::read_field<bool>(data, "ace_dry_rotate");
    ace.temperature_c = ams::read_field<float>(data, "ace_temp");
    ace.humidity_pct = ams::read_field<float>(data, "ace_humidity");
    ace.status = ams::read_field<std::string>(data, "ace_status");
    ace.action = ams::read_field<std::string>(data, "ace_action");
    if (auto* slots = helix::json_util::find_array(data, "ace_slots")) {
        // Each entry names its slot; the array order is AFC's, not a promise.
        constexpr int kMaxAceSlots = 16;
        std::vector<std::optional<ams::TagReading>> tags;
        for (const auto& slot : *slots) {
            const int index =
                read_integer_field(slot, "index").value_or(static_cast<int>(tags.size()));
            if (index < 0 || index >= kMaxAceSlots) {
                continue;
            }
            if (tags.size() <= static_cast<size_t>(index)) {
                tags.resize(static_cast<size_t>(index) + 1);
            }
            tags[static_cast<size_t>(index)] = ace_slot_tag(slot);
        }
        ace.slot_tags = std::move(tags);
    }
    return ace;
}

constexpr const char* kBambuKeys[] = {"has_heater",    "dry_max_temp", "drying",     "dry_target",
                                      "dry_remaining", "dry_minutes",  "dry_rotate", "temperature",
                                      "humidity",      "ams_model",    "fw_version", "fw_model"};

/// A cycle's time as a whole number of minutes, read from @p unit units of a
/// second each and rounded up; null clears it.
Clearable<int> read_minutes(const nlohmann::json& data, const char* key, int seconds_per_unit) {
    const Clearable<float> v = read_clearable<float>(data, key);
    if (!v || !*v) {
        return v ? Clearable<int>{std::optional<int>{}} : std::nullopt;
    }
    const long seconds = std::lround(**v * static_cast<float>(seconds_per_unit));
    return std::optional<int>{seconds <= 0 ? 0 : static_cast<int>((seconds + 59) / 60)};
}

std::optional<BambuUnitDelta> parse_bambu_unit(const nlohmann::json& data) {
    if (std::none_of(std::begin(kBambuKeys), std::end(kBambuKeys),
                     [&data](const char* key) { return json_util::has_member(data, key); })) {
        return std::nullopt;
    }
    BambuUnitDelta bambu;
    bambu.has_heater = ams::read_field<bool>(data, "has_heater");
    bambu.dry_max_temp_c = ams::read_field<float>(data, "dry_max_temp");
    bambu.drying = ams::read_field<bool>(data, "drying");
    bambu.dry_target_c = read_clearable<float>(data, "dry_target");
    bambu.dry_remaining_min = read_minutes(data, "dry_remaining", 1);
    bambu.dry_duration_min = read_minutes(data, "dry_minutes", 60);
    bambu.dry_rotate = read_clearable<int>(data, "dry_rotate");
    bambu.temperature_c = read_clearable<float>(data, "temperature");
    bambu.humidity_pct = read_clearable<float>(data, "humidity");
    bambu.model = ams::read_field<std::string>(data, "ams_model");
    bambu.fw_version = read_clearable<std::string>(data, "fw_version");
    bambu.fw_model = read_clearable<std::string>(data, "fw_model");
    return bambu;
}

/// @p obj[key] as a map of its string-valued members; a member of another type
/// (null for an outlet with no extruder) is left out.
std::optional<std::map<std::string, std::string>> read_string_map(const nlohmann::json& obj,
                                                                  const char* key) {
    const auto* it = json_util::find_object(obj, key);
    if (it == nullptr) {
        return std::nullopt;
    }
    std::map<std::string, std::string> out;
    json_util::for_each_member(*it, [&](const std::string& name, const nlohmann::json& value) {
        if (value.is_string() && !value.get<std::string>().empty()) {
            out[name] = value.get<std::string>();
        }
    });
    return out;
}

} // namespace

bool is_bmcu_firmware(const std::string& version, const std::string& model) {
    constexpr int kFirstBmcuMajor = 10;
    return model == "AMS08" &&
           (version == "00.00.00.00" ||
            helix::text_io::parse_leading<int>(version).value_or(0) >= kFirstBmcuMajor);
}

SwitchDelta parse_switch(const nlohmann::json& data) {
    SwitchDelta d;
    d.answering = ams::read_field<bool>(data, "answering");
    d.calibrated = ams::read_field<bool>(data, "calibrated");
    d.outlets = read_string_map(data, "outlets");
    d.lanes = read_string_map(data, "lanes");
    return d;
}

std::optional<std::map<std::string, bool>> parse_rfid_scan_lanes(const nlohmann::json& data) {
    const auto* lanes = json_util::find_object(data, "lanes");
    if (lanes == nullptr) {
        return std::nullopt;
    }
    std::map<std::string, bool> out;
    json_util::for_each_member(*lanes, [&](const std::string& name, const nlohmann::json& value) {
        if (!name.empty()) {
            out[name] = value.is_boolean() && value.get<bool>();
        }
    });
    return out;
}

std::optional<AceAction> parse_ace_action(std::string_view action) {
    action = helix::text_io::trim(action);
    const size_t open = action.find('(');
    AceAction out;
    out.verb = std::string(helix::text_io::trim(action.substr(0, open)));
    if (out.verb.empty()) {
        return std::nullopt;
    }
    if (open != std::string_view::npos) {
        // "(slot N)": the number after the last space before the closing parenthesis.
        std::string_view inner = action.substr(open + 1);
        inner = inner.substr(0, inner.find(')'));
        const size_t space = inner.find_last_of(' ');
        const std::string_view number =
            space == std::string_view::npos ? inner : inner.substr(space + 1);
        out.slot = helix::text_io::parse_leading<int>(number).value_or(-1);
    }
    return out;
}

LaneDrive lane_drive(std::string_view lane_status, bool prep_staging,
                     const std::optional<AceAction>& ace_action, int ace_slot) {
    if (lane_status == "Ejecting") {
        return LaneDrive::Retracting;
    }
    if (lane_status == "HUB Loading") {
        return LaneDrive::Feeding;
    }
    if (ace_action && ace_slot >= 0 && ace_action->slot == ace_slot) {
        const std::string& verb = ace_action->verb;
        if (verb == "feeding" || verb == "preloading" || verb == "preload") {
            return LaneDrive::Feeding;
        }
        if (verb == "rollback" || verb == "unwinding") {
            return LaneDrive::Retracting;
        }
    }
    return prep_staging ? LaneDrive::Feeding : LaneDrive::Idle;
}

std::vector<std::string> unit_object_fields() {
    std::vector<std::string> fields = {"lanes", "extruders", "hubs", "buffers", "cfs"};
    fields.insert(fields.end(), std::begin(kAceKeys), std::end(kAceKeys));
    fields.insert(fields.end(), std::begin(kBambuKeys), std::end(kBambuKeys));
    return fields;
}

UnitObjectDelta parse_unit_object(const nlohmann::json& data) {
    UnitObjectDelta d{read_string_list(data, "lanes"), read_string_list(data, "extruders"),
                      read_string_list(data, "hubs"), read_string_list(data, "buffers")};
    if (data.is_object()) {
        d.ace = parse_ace_unit(data);
        d.bambu = parse_bambu_unit(data);
        d.cfs_lane_tags = parse_cfs_lane_tags(data);
    }
    return d;
}

UnitTopology derive_unit_topology(const std::vector<std::string>& lanes, size_t extruder_count,
                                  size_t hub_count, size_t printer_extruder_count,
                                  const std::unordered_map<std::string, std::string>& routing) {
    UnitTopology out;
    bool has_direct = false;
    bool has_hub_routed = false;
    for (const auto& lane : lanes) {
        const auto it = routing.find(lane);
        if (it == routing.end()) {
            // Unit objects sort before AFC_lane ones, so a frame can carry a unit
            // whose lanes were never parsed. Unknown is not direct: counting it
            // so flips a pure-hub unit to MIXED (#1229).
            out.lane_is_hub_routed.push_back(false);
            continue;
        }
        // "direct" and "direct_load" go straight to an extruder; any other
        // value names the hub the lane routes through.
        const bool is_hub = it->second.rfind("direct", 0) != 0;
        out.lane_is_hub_routed.push_back(is_hub);
        (is_hub ? has_hub_routed : has_direct) = true;
    }

    out.topology =
        helix::printer::afc_unit_topology({has_direct, has_hub_routed, lanes.size(), extruder_count,
                                           hub_count, printer_extruder_count});
    return out;
}

std::vector<OamsEnvironmentReading> parse_oams_environment(const nlohmann::json& params) {
    std::vector<OamsEnvironmentReading> out;
    json_util::for_each_member(params, [&](const std::string& key, const nlohmann::json& value) {
        if (!value.is_object()) {
            return;
        }
        // OpenAMS publishes its HDC1080 as "aht3x <name>" by default and as
        // "temperature_oams <name>" when the alias is switched off.
        const auto* chip = sensors::humidity_chip_for_object(key);
        if (!chip || (chip->type != sensors::HumiditySensorType::AHT3X &&
                      chip->type != sensors::HumiditySensorType::TEMPERATURE_OAMS)) {
            return;
        }
        OamsEnvironmentReading r;
        r.unit = text_io::to_lower(key.substr(chip->klipper_prefix.size()));
        r.temperature_c = ams::read_field<float>(value, "temperature");
        r.humidity_pct = ams::read_field<float>(value, "humidity");
        out.push_back(std::move(r));
    });
    return out;
}

namespace {

/// The object name after @p prefix, when @p key starts with it.
std::optional<std::string> object_name(const std::string& key, const char* prefix) {
    const std::string p(prefix);
    if (key.size() <= p.size() || key.compare(0, p.size(), p) != 0) {
        return std::nullopt;
    }
    return key.substr(p.size());
}

} // namespace

StatusFrame parse_status_frame(const nlohmann::json& params) {
    StatusFrame f;
    if (!params.is_object()) {
        return f;
    }
    json_util::for_each_member(params, [&](const std::string& key, const nlohmann::json& value) {
        if (!value.is_object()) {
            return;
        }
        if (key == "AFC") {
            f.afc = parse_state(value);
        } else if (key == "afc") {
            f.afc_legacy = parse_state(value);
        } else if (key == "toolchanger") {
            ToolchangerDelta tc;
            tc.tool_number = ams::read_integer_field(value, "tool_number");
            if (auto v = ams::read_field<std::string>(value, "status")) {
                tc.status = std::move(*v);
            }
            f.toolchanger = std::move(tc);
        } else if (auto lane = object_name(key, "AFC_stepper ")) {
            if (!f.first_lane_key) {
                f.first_lane_key = key;
            }
            f.stepper_lanes[*lane] = parse_lane_status(value);
        } else if (auto lane = object_name(key, "AFC_lane ")) {
            if (!f.first_lane_key) {
                f.first_lane_key = key;
            }
            f.lane_lanes[*lane] = parse_lane_status(value);
        } else if (auto hub = object_name(key, "AFC_hub ")) {
            f.hubs[*hub] = parse_hub(value);
        } else if (auto ext = object_name(key, "AFC_extruder ")) {
            f.extruders[*ext] = parse_extruder_object(value);
        } else if (auto buf = object_name(key, "AFC_buffer ")) {
            f.buffers[*buf] = parse_buffer(value);
        } else if (auto sw = object_name(key, "AFC_BridgeBox_switch ")) {
            f.switches[*sw] = parse_switch(value);
        } else if (key == "AFC_RFID_scan") {
            f.rfid_scan_lanes = parse_rfid_scan_lanes(value);
        } else if (key.rfind("AFC_", 0) == 0 && key.find(' ') != std::string::npos) {
            f.units[key] = parse_unit_object(value);
        }
    });
    f.environment = parse_oams_environment(params);
    return f;
}

std::vector<LongMoveSpeed> parse_long_move_speeds(const nlohmann::json& settings) {
    struct Section {
        std::string type; // "afc", "afc_stepper", ...
        std::string name;
        std::string unit; // only a lane names one
        float forward = -1.0f;
        float reverse = -1.0f;
    };
    std::vector<Section> sections;
    for (auto it = settings.begin(); it != settings.end(); ++it) {
        const std::string key = text_io::to_lower(it.key());
        if (key.rfind("afc", 0) != 0 || !it.value().is_object()) {
            continue;
        }
        const size_t space = std::min(key.find(' '), key.size());
        // A lane's place in its unit follows a colon: "Turtle_1:1".
        const std::string unit = text_io::to_lower(
            ams::read_field<std::string>(it.value(), "unit").value_or(std::string()));
        sections.push_back(
            {key.substr(0, space), key.substr(std::min(space + 1, key.size())),
             unit.substr(0, unit.find(':')),
             ams::read_field<float>(it.value(), "long_moves_speed").value_or(-1.0f),
             ams::read_field<float>(it.value(), "rev_long_moves_speed_factor").value_or(-1.0f)});
    }

    std::vector<LongMoveSpeed> speeds;
    for (const Section& lane : sections) {
        if (lane.unit.empty()) {
            continue;
        }
        float forward = lane.forward;
        float reverse = lane.reverse;
        const auto fall_back_to = [&](const Section& wider) {
            forward = forward < 0.0f ? wider.forward : forward;
            reverse = reverse < 0.0f ? wider.reverse : reverse;
        };
        for (const Section& unit : sections) {
            if (unit.unit.empty() && unit.name == lane.unit) {
                fall_back_to(unit);
            }
        }
        for (const Section& machine : sections) {
            if (machine.type == "afc" && machine.name.empty()) {
                fall_back_to(machine);
            }
        }
        if (forward > 0.0f && reverse >= 0.0f) {
            speeds.push_back(
                {lane.name, forward, std::clamp(reverse, kReverseFactorMin, kReverseFactorMax)});
        }
    }
    return speeds;
}

} // namespace helix::afc
