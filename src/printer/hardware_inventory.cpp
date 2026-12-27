// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "hardware_inventory.h"

#include "ams_types.h"
#include "config.h"
#include "filament_sensor_manager.h"
#include "fixed_tool_topology.h"
#include "hardware_object_table.h"
#include "hardware_role_registry.h"
#include "i_moonraker_client.h"
#include "klipper_extruder_naming.h"
#include "printer_discovery.h"
#include "printer_hardware.h"
#include "translation_loader.h"
#include "wizard_config_paths.h"

#include <spdlog/spdlog.h>

#include <algorithm>

namespace helix::inventory {

namespace {

constexpr const char* kInventoryKey = "hardware/inventory";

/// Discovery is judged as it was found: a backend can report its hardware absent
/// only after its first status frame.
constexpr bool kFilamentHardwareAbsent = false;

bool contains(const std::vector<std::string>& v, const std::string& name) {
    return std::find(v.begin(), v.end(), name) != v.end();
}

} // namespace

const char* stored_to_string(Stored s) {
    switch (s) {
    case Stored::Seen:
        return "seen";
    case Stored::Acknowledged:
        return "acknowledged";
    case Stored::Ignored:
        return "ignored";
    case Stored::NotATool:
        return "not_a_tool";
    case Stored::New:
    default:
        return "new";
    }
}

Stored stored_from_string(std::string_view s) {
    if (s == "seen") {
        return Stored::Seen;
    }
    if (s == "acknowledged") {
        return Stored::Acknowledged;
    }
    if (s == "ignored") {
        return Stored::Ignored;
    }
    if (s == "not_a_tool") {
        return Stored::NotATool;
    }
    return Stored::New;
}

std::optional<Kind> kind_of(std::string_view name) {
    if (ams_type_for_expected_hardware(name) != AmsType::NONE) {
        return Kind::FilamentSystem;
    }
    using hw::ObjectKind;
    switch (hw::classify_object(name).kind) {
    case ObjectKind::Heater:
        return is_extruder_name(name) ? Kind::Extruder : Kind::Heater;
    case ObjectKind::GenericHeater:
        return Kind::Heater;
    case ObjectKind::TemperatureSensor:
        return Kind::TemperatureSensor;
    case ObjectKind::Fan:
    case ObjectKind::HeaterFan:
    case ObjectKind::ControllerFan:
    case ObjectKind::GenericFan:
    case ObjectKind::OutputPinFan:
    case ObjectKind::TemperatureFan:
        return Kind::Fan;
    case ObjectKind::Led:
    case ObjectKind::OutputPinLed:
        return Kind::Led;
    case ObjectKind::FilamentSwitch:
    case ObjectKind::FilamentMotion:
        return Kind::FilamentSensor;
    default:
        return std::nullopt;
    }
}

bool is_ams_owned(const std::string& name, Kind kind, const PrinterDiscovery& hw) {
    return kind == Kind::FilamentSensor &&
           PrinterHardware::is_ams_sensor(name, hw, kFilamentHardwareAbsent);
}

std::vector<Discovered> discovered_items(const PrinterDiscovery& hw) {
    std::vector<Discovered> out;
    auto add = [&out](const std::string& name, Kind kind) {
        const bool dup = std::any_of(out.begin(), out.end(),
                                     [&name](const Discovered& d) { return d.name == name; });
        if (!name.empty() && !dup) {
            out.push_back({name, kind});
        }
    };
    for (const auto* list :
         {&hw.heaters(), &hw.sensors(), &hw.fans(), &hw.leds(), &hw.filament_sensor_names()}) {
        for (const auto& name : *list) {
            const auto kind = kind_of(name);
            if (!kind) {
                continue;
            }
            if (is_ams_owned(name, *kind, hw)) {
                continue;
            }
            add(name, *kind);
        }
    }
    for (const auto& sys : hw.detected_ams_systems()) {
        const char* expected = ams_type_traits(sys.type).expected_hardware;
        if (expected != nullptr && *expected != '\0') {
            add(expected, Kind::FilamentSystem);
        }
    }
    return out;
}

std::vector<std::string> configured_led_strips(Config* config) {
    std::vector<std::string> strips;
    if (config == nullptr) {
        return strips;
    }
    auto prune_empty = [](std::vector<std::string>& v) {
        v.erase(std::remove_if(v.begin(), v.end(), [](const std::string& n) { return n.empty(); }),
                v.end());
    };
    strips = config->get_string_array(config->df() + helix::wizard::kLedAutoStateStrips);
    prune_empty(strips);
    if (strips.empty()) {
        strips = config->get_string_array(config->df() + helix::wizard::kLedSelectedStrips);
        prune_empty(strips);
    }
    if (strips.empty()) {
        strips = config->get_string_array(config->df() + helix::wizard::LED_SELECTED);
        prune_empty(strips);
    }
    if (strips.empty()) {
        const json* led_strip = config->try_get_json(config->df() + helix::wizard::LED_STRIP);
        if (led_strip != nullptr && led_strip->is_string() &&
            !led_strip->get<std::string>().empty()) {
            strips.push_back(led_strip->get<std::string>());
        }
    }
    return strips;
}

std::vector<std::string> in_use_names(Config* config, const PrinterDiscovery& hw) {
    std::vector<std::string> out;
    auto add = [&out](const std::string& name) {
        if (!name.empty() && !contains(out, name)) {
            out.push_back(name);
        }
    };
    if (config != nullptr) {
        for (const auto& desc : hardware_role_registry()) {
            add(config->get<std::string>(config->df() + desc.config_key, ""));
        }
        // "auto" and "none" are choices too, and name no hardware.
        const auto chamber =
            config->get<std::string>(config->df() + helix::wizard::CHAMBER_SENSOR, "auto");
        if (kind_of(chamber)) {
            add(chamber);
        }
        for (const auto& strip : configured_led_strips(config)) {
            add(strip);
        }
        for (const auto& sensor : FilamentSensorManager::instance().saved_sensor_names()) {
            add(sensor);
        }
    }
    for (const auto& sys : hw.detected_ams_systems()) {
        const char* expected = ams_type_traits(sys.type).expected_hardware;
        if (expected != nullptr) {
            add(expected);
        }
    }
    if (!not_a_tool_applies(hw)) {
        for (const auto& heater : hw.heaters()) {
            if (is_extruder_name(heater)) {
                add(heater);
            }
        }
    }
    return out;
}

bool has_setup_step(Kind kind) {
    switch (kind) {
    case Kind::Fan:
    case Kind::Led:
    case Kind::FilamentSensor:
    case Kind::Heater:
    case Kind::TemperatureSensor:
        return true;
    case Kind::Extruder:
    case Kind::FilamentSystem:
    default:
        return false;
    }
}

bool not_a_tool_applies(const PrinterDiscovery& hw) {
    if (hw.tool_objects_reported() || !tool_topology::fixed_toolheads(hw).empty()) {
        return false;
    }
    return !hw.filament_system_lays_out_tools();
}

RowActions row_actions(const Item& item, bool not_a_tool_applies) {
    const RowAction setup = has_setup_step(item.kind) ? RowAction::SetUp : RowAction::None;
    const bool ask_tool = item.kind == Kind::Extruder && not_a_tool_applies;
    if (item.missing()) {
        return {setup, RowAction::Ignore};
    }
    switch (item.state) {
    case State::New:
        return {ask_tool ? RowAction::AskTool : setup, RowAction::Ignore};
    case State::Acknowledged:
        return {ask_tool ? RowAction::NotATool : RowAction::None, RowAction::Ignore};
    case State::Ignored:
        return {RowAction::Watch, RowAction::None};
    case State::NotATool:
        return {RowAction::IsATool, RowAction::None};
    case State::InUse:
    default:
        return {};
    }
}

Inventory Inventory::load(const Config& config) {
    Inventory inv;
    const json* node = config.try_get_json(config.df() + kInventoryKey);
    if (node == nullptr || !node->is_object()) {
        return inv;
    }
    for (auto it = node->begin(); it != node->end(); ++it) {
        if (it.key().empty() || !it.value().is_string()) {
            continue;
        }
        inv.entries_[it.key()] = stored_from_string(it.value().get<std::string>());
    }
    return inv;
}

void Inventory::store(Config& config) const {
    json out = json::object();
    for (const auto& [name, state] : entries_) {
        out[name] = stored_to_string(state);
    }
    config.set<json>(config.df() + kInventoryKey, out);
}

std::optional<Stored> Inventory::stored(const std::string& name) const {
    const auto it = entries_.find(name);
    if (it == entries_.end()) {
        return std::nullopt;
    }
    return it->second;
}

void Inventory::set(const std::string& name, Stored state) {
    if (!name.empty()) {
        entries_[name] = state;
    }
}

std::vector<std::string> Inventory::non_tool_extruders() const {
    std::vector<std::string> out;
    for (const auto& [name, state] : entries_) {
        if (state == Stored::NotATool) {
            out.push_back(name);
        }
    }
    return out;
}

std::vector<std::string> Inventory::record_discovery(const std::vector<Discovered>& present,
                                                     const std::vector<std::string>& in_use) {
    std::vector<std::string> recorded_new;
    for (const auto& d : present) {
        const bool used = contains(in_use, d.name);
        const auto it = entries_.find(d.name);
        if (it == entries_.end()) {
            // A filament system is in use because it is detected, so its absence
            // ends that: it is recorded accepted, to warn when it goes.
            const Stored first = !used                            ? Stored::New
                                 : d.kind == Kind::FilamentSystem ? Stored::Acknowledged
                                                                  : Stored::Seen;
            entries_[d.name] = first;
            if (!used) {
                recorded_new.push_back(d.name);
            }
        } else if (it->second == Stored::Seen && !used) {
            it->second = Stored::Acknowledged;
        }
    }
    return recorded_new;
}

std::vector<Item> Inventory::classify(const std::vector<Discovered>& present,
                                      const std::vector<std::string>& in_use,
                                      const PrinterDiscovery& hw) const {
    std::vector<Item> out;
    auto state_for = [&](const std::string& name) -> std::optional<State> {
        const auto s = stored(name);
        if (s == Stored::Ignored) {
            return State::Ignored;
        }
        if (s == Stored::NotATool) {
            return State::NotATool;
        }
        if (contains(in_use, name)) {
            return State::InUse;
        }
        if (!s || *s == Stored::New) {
            return State::New;
        }
        if (*s == Stored::Seen) {
            return std::nullopt; // seen in use, in use no longer
        }
        return State::Acknowledged;
    };

    for (const auto& d : present) {
        const auto state = state_for(d.name);
        out.push_back({d.name, d.kind, state.value_or(State::Acknowledged), true});
    }

    // A tool changer made of extruders goes away when one is marked Not a tool.
    const bool tools_trimmed = !non_tool_extruders().empty();
    const char* tool_changer = ams_type_traits(AmsType::TOOL_CHANGER).expected_hardware;
    for (const auto& entry : entries_) {
        const std::string& name = entry.first;
        const bool is_present = std::any_of(present.begin(), present.end(),
                                            [&](const Discovered& d) { return d.name == name; });
        if (is_present) {
            continue;
        }
        if (tools_trimmed && name == tool_changer) {
            continue;
        }
        const auto kind = kind_of(name);
        const auto state = state_for(name);
        if (!kind || !state || *state == State::New) {
            continue;
        }
        // With no role, a temperature sensor was only a reading: nothing works less without
        // it, and firmware updates add and drop them.
        if (*kind == Kind::TemperatureSensor && *state == State::Acknowledged) {
            continue;
        }
        // Discovery never lists an AMS-owned sensor, so a stored one is not gone.
        if (is_ams_owned(name, *kind, hw)) {
            continue;
        }
        out.push_back({name, *kind, *state, false});
    }
    return out;
}

void push_non_tool_extruders(IMoonrakerClient& client, const Config& config) {
    client.set_non_tool_extruders(Inventory::load(config).non_tool_extruders());
}

MissingNoticeGate& MissingNoticeGate::instance() {
    static MissingNoticeGate gate;
    return gate;
}

std::vector<std::string> MissingNoticeGate::take(const std::string& printer_key,
                                                 const std::vector<std::string>& missing) {
    std::vector<std::string> out;
    for (const auto& name : missing) {
        if (warned_.insert(printer_key + '\n' + name).second) {
            out.push_back(name);
        }
    }
    return out;
}

void MissingNoticeGate::keep_only(const std::string& printer_key, const std::string& prefix,
                                  const std::vector<std::string>& missing) {
    const std::string scope = printer_key + '\n' + prefix;
    for (auto it = warned_.lower_bound(scope); it != warned_.end() && it->rfind(scope, 0) == 0;) {
        const std::string name = it->substr(printer_key.size() + 1);
        it = contains(missing, name) ? std::next(it) : warned_.erase(it);
    }
}

bool listed_as_issue(const Item& item) {
    return item.missing() || (item.present && item.state == State::New);
}

const char* state_label(State state) {
    switch (state) {
    case State::InUse:
        return TR_NOOP("In use");
    case State::Ignored:
        return TR_NOOP("Ignored: never warns");
    case State::NotATool:
        return TR_NOOP("Not a tool: tool changes and per-tool filament won't include this "
                       "extruder");
    case State::New:
        return TR_NOOP("New");
    case State::Acknowledged:
        break;
    }
    return TR_NOOP("Accepted");
}

const char* kind_name(Kind kind) {
    switch (kind) {
    case Kind::Extruder:
        return "extruder";
    case Kind::Heater:
        return "heater";
    case Kind::TemperatureSensor:
        return "temperature_sensor";
    case Kind::Fan:
        return "fan";
    case Kind::Led:
        return "led";
    case Kind::FilamentSensor:
        return "filament_sensor";
    case Kind::FilamentSystem:
        return "filament_system";
    }
    return "other";
}

const char* state_name(State state) {
    switch (state) {
    case State::InUse:
        return "in_use";
    case State::New:
        return "new";
    case State::Acknowledged:
        return "acknowledged";
    case State::Ignored:
        return "ignored";
    case State::NotATool:
        return "not_a_tool";
    }
    return "acknowledged";
}

} // namespace helix::inventory
