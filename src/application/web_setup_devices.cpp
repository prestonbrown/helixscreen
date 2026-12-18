// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_devices.h"

#include "ui_settings_fans.h"
#include "ui_settings_sensors.h"

#include "app_globals.h"
#include "config.h"
#include "filament_sensor_manager.h"
#include "input_sensor_manager.h"
#include "json_utils.h"
#include "printer_fan_state.h"
#include "printer_state.h"
#include "web_setup_settings.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <set>

#include "hv/json.hpp"

namespace helix::web_setup {

namespace {

constexpr const char* kFansPage = "fan_settings_overlay";
constexpr const char* kSensorsPage = "sensors_overlay";

SetupReply json_reply(int status, const nlohmann::json& body) {
    return {status, json_util::safe_dump(body)};
}

std::vector<std::string> lines(const std::string& s) {
    std::vector<std::string> out;
    size_t at = 0;
    while (at <= s.size()) {
        const size_t nl = s.find('\n', at);
        out.push_back(s.substr(at, nl == std::string::npos ? std::string::npos : nl - at));
        if (nl == std::string::npos) {
            break;
        }
        at = nl + 1;
    }
    return out;
}

const char* toggle_name(sensors::RowToggle t) {
    switch (t) {
    case sensors::RowToggle::Enabled:
        return "enabled";
    case sensors::RowToggle::Invert:
        return "invert";
    case sensors::RowToggle::None:
        break;
    }
    return nullptr;
}

/// A listed sensor: its manager and its row.
struct Found {
    sensors::SensorManager* manager = nullptr;
    sensors::SensorRowView view;
};

std::optional<Found> find_sensor(const std::vector<sensors::SensorManager*>& managers,
                                 const std::string& klipper_name) {
    for (auto* m : managers) {
        const auto entries = m->entries();
        for (const size_t i : m->settings_rows()) {
            if (i < entries.size() && entries[i].klipper_name == klipper_name) {
                return Found{m, m->row(i)};
            }
        }
    }
    return std::nullopt;
}

/// The page's title (its view's), as a section of the browser's card.
std::string page_title(const DevicesEndpoint::Env& env, const char* page) {
    for (const XmlNode& n : xml_nodes(env.read_xml, page, "view")) {
        const auto t = n.attrs.find("title");
        if (t != n.attrs.end()) {
            return env.translate(t->second);
        }
    }
    return {};
}

} // namespace

DevicesEndpoint::DevicesEndpoint(Env env) : env_(std::move(env)) {}

SetupReply DevicesEndpoint::handle(SetupRoute route, const std::string& body) {
    switch (route) {
    case SetupRoute::GetDevices:
        return get();
    case SetupRoute::ApplyDevices:
        return apply(body);
    case SetupRoute::RevertDevices:
        return revert();
    default:
        return {404, {}};
    }
}

SetupReply DevicesEndpoint::get() const {
    nlohmann::json fans = nlohmann::json::array();
    for (const Fan& f : env_.fans()) {
        fans.push_back({{"object", f.object},
                        {"name", f.name},
                        {"custom", env_.fan_custom_name(f.object)},
                        {"type", f.type},
                        {"controllable", f.controllable}});
    }

    // Each section's role labels and title as the Sensors page declares them.
    std::map<std::string, XmlNode> section_xml;
    for (XmlNode& n : xml_nodes(env_.read_xml, kSensorsPage, "sensor_row")) {
        const auto s = n.attrs.find("section");
        if (s != n.attrs.end()) {
            section_xml.emplace(s->second, std::move(n));
        }
    }
    auto text = [this](const char* node) {
        const auto t = xml_node_text(env_.read_xml, kSensorsPage, node);
        return t ? env_.translate(*t) : std::string();
    };
    nlohmann::json sections = nlohmann::json::array();
    for (auto* m : env_.sensor_managers()) {
        const char* slug = m->settings_section();
        const auto rows = m->settings_rows();
        if (!slug || rows.empty()) {
            continue;
        }
        const auto xml = section_xml.find(slug);
        std::vector<std::string> labels;
        std::string title;
        if (xml != section_xml.end()) {
            const auto opts = xml->second.attrs.find("role_options");
            if (opts != xml->second.attrs.end() && !opts->second.empty()) {
                for (const auto& l : lines(opts->second)) {
                    labels.push_back(env_.translate(l));
                }
            }
            title = env_.translate(xml->second.group_title);
        }
        const auto entries = m->entries();
        nlohmann::json out_rows = nlohmann::json::array();
        for (const size_t i : rows) {
            const sensors::SensorRowView v = m->row(i);
            nlohmann::json row = {
                {"sensor", entries[i].klipper_name},
                {"name", v.name},
                {"detail", v.detail},
                {"role", v.role_count ? nlohmann::json(v.selected_role) : nlohmann::json(nullptr)},
                {"held_role", v.held_role_label}};
            if (const char* t = toggle_name(v.toggle)) {
                row["toggle"] = t;
                row["toggle_value"] = v.toggle_value;
            }
            out_rows.push_back(std::move(row));
        }
        nlohmann::json section = {
            {"slug", slug}, {"title", title}, {"roles", labels}, {"rows", std::move(out_rows)}};
        // The section's own switch, as the page puts it above the rows.
        if (std::string(slug) == "filament") {
            section["switch"] = {{"key", "monitoring"},
                                 {"label", text("switch_master_label")},
                                 {"value", env_.monitoring()}};
        } else if (std::string(slug) == "input") {
            section["switch"] = {{"key", "door_check"},
                                 {"label", text("door_check_label")},
                                 {"value", env_.door_check()}};
        }
        sections.push_back(std::move(section));
    }

    return json_reply(
        200, {{"fans",
               {{"title", page_title(env_, kFansPage)},
                {"rows", std::move(fans)},
                {"max_name", kMaxFanNameChars}}},
              {"sensors",
               {{"title", page_title(env_, kSensorsPage)}, {"sections", std::move(sections)}}},
              {"can_revert", can_revert()}});
}

SetupReply DevicesEndpoint::apply(const std::string& body) {
    const nlohmann::ordered_json j = nlohmann::ordered_json::parse(body, nullptr, false);
    if (!j.is_object()) {
        return json_reply(400, {{"error", "body needs to be an object"}});
    }
    auto bad = [](const std::string& why, const std::string& what) {
        return json_reply(400, {{"error", why}, {"item", what.substr(0, 64)}});
    };
    // The cap first, before any item is looked at.
    {
        size_t items = 0;
        auto size_of = [](const nlohmann::ordered_json& o, const char* key) -> size_t {
            const auto it = o.find(key);
            return it != o.end() && it->is_object() ? it->size() : 0;
        };
        items += size_of(j, "fans");
        if (const auto s = j.find("sensors"); s != j.end() && s->is_object()) {
            items += size_of(*s, "roles") + size_of(*s, "toggles");
        }
        if (items > kMaxDeviceChanges) {
            return json_reply(400, {{"error", "at most " + std::to_string(kMaxDeviceChanges) +
                                                  " changes at once"}});
        }
    }
    size_t count = 0;

    // Fans: object -> name, "" for its role or generated name.
    std::vector<std::pair<std::string, std::string>> names;
    if (const auto f = j.find("fans"); f != j.end()) {
        if (!f->is_object()) {
            return bad("fans needs an object of fan names", "fans");
        }
        const auto fans = env_.fans();
        for (const auto& item : f->items()) {
            const std::string object = item.key();
            if (std::none_of(fans.begin(), fans.end(),
                             [&object](const Fan& x) { return x.object == object; })) {
                return bad("not a fan this printer has", object);
            }
            const auto read = json_util::read_scalar<std::string>(item.value());
            if (!read) {
                return bad("a fan name needs to be text", object);
            }
            const std::string& name = *read;
            if (!name.empty() && !is_display_name(name, kMaxFanNameChars)) {
                return bad("a fan name needs 1 to " + std::to_string(kMaxFanNameChars) +
                               " characters, none of them control or direction characters",
                           object);
            }
            names.emplace_back(object, name);
            ++count;
        }
    }

    // Sensors: roles (an option the row offers) and switches (one the row has).
    const auto managers = env_.sensor_managers();
    struct RolePick {
        Found found;
        std::string sensor;
        int option;
    };
    std::vector<RolePick> roles;
    std::vector<std::pair<std::pair<Found, std::string>, bool>> toggles;
    std::optional<bool> monitoring, door_check;
    if (const auto s = j.find("sensors"); s != j.end()) {
        if (!s->is_object()) {
            return bad("sensors needs an object", "sensors");
        }
        if (const auto r = s->find("roles"); r != s->end()) {
            if (!r->is_object()) {
                return bad("roles needs an object", "roles");
            }
            for (const auto& item : r->items()) {
                const auto found = find_sensor(managers, item.key());
                if (!found) {
                    return bad("not a sensor this page lists", item.key());
                }
                const auto option = item.value().is_number_integer()
                                        ? json_util::read_scalar<long long>(item.value())
                                        : std::nullopt;
                if (!option || found->view.role_count == 0 || *option < 0 ||
                    *option >= static_cast<long long>(found->view.role_count)) {
                    return bad("not a role this row offers", item.key());
                }
                roles.push_back({*found, item.key(), static_cast<int>(*option)});
                ++count;
            }
        }
        if (const auto t = s->find("toggles"); t != s->end()) {
            if (!t->is_object()) {
                return bad("toggles needs an object", "toggles");
            }
            for (const auto& item : t->items()) {
                const auto found = find_sensor(managers, item.key());
                if (!found) {
                    return bad("not a sensor this page lists", item.key());
                }
                const auto on = json_util::read_scalar<bool>(item.value());
                if (found->view.toggle == sensors::RowToggle::None || !on) {
                    return bad("this row has no such switch, or the value is not true or false",
                               item.key());
                }
                toggles.push_back({{*found, item.key()}, *on});
                ++count;
            }
        }
        for (const auto& [key, out] :
             {std::pair<const char*, std::optional<bool>*>{"monitoring", &monitoring},
              {"door_check", &door_check}}) {
            const auto v = s->find(key);
            if (v == s->end()) {
                continue;
            }
            const auto on = json_util::read_scalar<bool>(nlohmann::json(*v));
            if (!on) {
                return bad(std::string(key) + " needs true or false", key);
            }
            *out = *on;
            ++count;
        }
    }
    if (count == 0) {
        return json_reply(200, {{"changed", 0}});
    }

    // Saved before anything runs: what each change replaces.
    Revert before;
    before.printer = env_.printer_id ? env_.printer_id() : std::string();
    for (const auto& [object, name] : names) {
        before.fan_names.emplace(object, env_.fan_custom_name(object));
    }
    auto keep_sensor = [&before](const Found& f, const std::string& klipper_name) {
        before.sensors.emplace(
            klipper_name, SensorBefore{f.manager, f.view.role, f.view.toggle, f.view.toggle_value});
    };
    // A role taken from another holder is that holder's change too: every row of the
    // manager is kept, so a revert puts exclusive roles back where they were.
    for (const RolePick& pick : roles) {
        const auto entries = pick.found.manager->entries();
        for (const size_t i : pick.found.manager->settings_rows()) {
            keep_sensor(Found{pick.found.manager, pick.found.manager->row(i)},
                        entries[i].klipper_name);
        }
    }
    for (const auto& [found_name, on] : toggles) {
        keep_sensor(found_name.first, found_name.second);
    }
    if (monitoring) {
        before.monitoring = env_.monitoring();
    }
    if (door_check) {
        before.door_check = env_.door_check();
    }

    for (const auto& [object, name] : names) {
        env_.rename_fan(object, name);
    }
    for (const RolePick& pick : roles) {
        settings::apply_sensor_role(*pick.found.manager, pick.sensor, pick.option);
    }
    for (const auto& [found_name, on] : toggles) {
        settings::apply_sensor_toggle(*found_name.first.manager, found_name.second,
                                      found_name.first.view.toggle, on);
    }
    if (monitoring) {
        env_.set_monitoring(*monitoring);
    }
    if (door_check) {
        env_.set_door_check(*door_check);
    }
    // What the POST left, so a revert can tell what changed on the screen since.
    for (const auto& [object, name] : before.fan_names) {
        before.fan_names_after[object] = env_.fan_custom_name(object);
    }
    for (auto& [klipper_name, b] : before.sensors) {
        if (const auto now = find_sensor(managers, klipper_name)) {
            b.role_after = now->view.role;
            b.toggle_after = now->view.toggle_value;
        }
    }
    if (monitoring) {
        before.monitoring_after = env_.monitoring();
    }
    if (door_check) {
        before.door_check_after = env_.door_check();
    }
    revert_ = std::move(before);
    spdlog::info("[WebSetup] {} device change(s) from the browser", count);
    return json_reply(200, {{"changed", count}});
}

SetupReply DevicesEndpoint::revert() {
    if (!revert_) {
        return json_reply(404, {{"reason", "nothing_to_revert"}});
    }
    if (env_.printer_id && env_.printer_id() != revert_->printer) {
        revert_.reset();
        return json_reply(409, {{"reason", "printer_changed"}});
    }
    const Revert r = std::move(*revert_);
    revert_.reset();
    const auto fans = env_.fans();
    nlohmann::json skipped = nlohmann::json::array();
    nlohmann::json changed = nlohmann::json::array();
    for (const auto& [object, name] : r.fan_names) {
        if (std::none_of(fans.begin(), fans.end(),
                         [&object = object](const Fan& x) { return x.object == object; })) {
            skipped.push_back(object);
            continue;
        }
        // Renamed on the screen since: newer than this revert.
        const auto after = r.fan_names_after.find(object);
        if (after != r.fan_names_after.end() && env_.fan_custom_name(object) != after->second) {
            changed.push_back(object);
            continue;
        }
        env_.rename_fan(object, name);
    }
    // A row is put back only while it still holds what the POST left: a role or switch
    // the screen changed since is newer than this revert. Vanished rows are skipped.
    const auto managers = env_.sensor_managers();
    std::set<std::string> untouchable;
    for (const auto& [klipper_name, b] : r.sensors) {
        const auto now = find_sensor(managers, klipper_name);
        if (!now || now->manager != b.manager) {
            skipped.push_back(klipper_name);
            untouchable.insert(klipper_name);
        } else if (now->view.role != b.role_after || now->view.toggle_value != b.toggle_after) {
            changed.push_back(klipper_name);
            untouchable.insert(klipper_name);
        }
    }
    // Roles back holders of nothing first, then the rest, so an exclusive role lands on
    // the row that held it.
    for (const bool holders : {false, true}) {
        for (const auto& [klipper_name, b] : r.sensors) {
            if ((b.role != 0) != holders || untouchable.count(klipper_name)) {
                continue;
            }
            const auto now = find_sensor(managers, klipper_name);
            if (now && now->view.role != b.role) {
                b.manager->set_role(klipper_name, b.role);
                b.manager->save_settings();
            }
        }
    }
    for (const auto& [klipper_name, b] : r.sensors) {
        if (untouchable.count(klipper_name)) {
            continue;
        }
        const auto now = find_sensor(managers, klipper_name);
        if (now && b.toggle != sensors::RowToggle::None &&
            now->view.toggle_value != b.toggle_value) {
            settings::apply_sensor_toggle(*b.manager, klipper_name, b.toggle, b.toggle_value);
        }
    }
    if (r.monitoring) {
        if (env_.monitoring() == r.monitoring_after) {
            env_.set_monitoring(*r.monitoring);
        } else {
            changed.push_back("monitoring");
        }
    }
    if (r.door_check) {
        if (env_.door_check() == r.door_check_after) {
            env_.set_door_check(*r.door_check);
        } else {
            changed.push_back("door_check");
        }
    }
    spdlog::info("[WebSetup] Device changes reverted from the browser, {} skipped", skipped.size());
    return json_reply(200,
                      {{"skipped", std::move(skipped)}, {"changed_on_device", std::move(changed)}});
}

DevicesEndpoint::Env app_devices_env() {
    DevicesEndpoint::Env env;
    env.read_xml = read_ui_xml;
    env.translate = [](const std::string& s) { return std::string(lv_tr(s.c_str())); };
    env.fans = [] {
        std::vector<DevicesEndpoint::Fan> out;
        for (const auto& f : get_printer_state().fan_state().get_fans()) {
            out.push_back(
                {f.object_name, f.display_name, lv_tr(fan_type_label(f.type)), f.is_controllable});
        }
        return out;
    };
    env.fan_custom_name = [](const std::string& object) {
        return get_printer_state().fan_state().custom_name(object);
    };
    env.rename_fan = [](const std::string& object, const std::string& name) {
        settings::apply_fan_name(object, name);
    };
    env.sensor_managers = [] {
        std::vector<sensors::SensorManager*> out;
        for (auto* m : sensors::sensor_managers()) {
            if (m->settings_section()) {
                out.push_back(m);
            }
        }
        return out;
    };
    env.monitoring = [] { return FilamentSensorManager::instance().is_master_enabled(); };
    env.set_monitoring = [](bool on) { settings::apply_filament_monitoring(on); };
    env.door_check = [] { return sensors::InputSensorManager::instance().door_check_enabled(); };
    env.set_door_check = [](bool on) { settings::apply_door_check(on); };
    env.printer_id = [] { return Config::get_instance()->get_active_printer_id(); };
    return env;
}

} // namespace helix::web_setup
