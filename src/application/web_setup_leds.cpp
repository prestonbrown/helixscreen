// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_leds.h"

#include "ui_modal.h"
#include "ui_settings_led.h"

#include "config.h"
#include "core/text_io.h"
#include "json_utils.h"
#include "led/led_controller.h"
#include "web_setup_settings.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>

#include "hv/json.hpp"

namespace helix::web_setup {

namespace {

constexpr const char* kPage = "led_settings_overlay";
constexpr const char* kStateRowXml = "led_auto_state_row";

SetupReply json_reply(int status, const nlohmann::json& body) {
    return {status, json_util::safe_dump(body)};
}

std::string translate(const std::string& english) {
    return english.empty() ? std::string() : std::string(lv_tr(english.c_str()));
}

struct Range {
    int min = 0;
    int max = 0;
};

/// The bounds a page declares on a setting row or a slider.
Range row_range(const std::string& row, Range fallback) {
    for (const XmlSettingRow& r : scan_page_rows(read_ui_xml, kPage)) {
        if (r.row == row) {
            const auto lo = text_io::parse_int<int>(r.min);
            const auto hi = text_io::parse_int<int>(r.max);
            if (lo && hi && *lo <= *hi) {
                return {*lo, *hi};
            }
        }
    }
    return fallback;
}

/// A state row's slider (`auto_brightness_${key}`, `auto_wled_${key}`) as the row declares it.
Range slider_range(const std::string& name_prefix, Range fallback) {
    for (const XmlNode& n : xml_nodes(read_ui_xml, kStateRowXml, "lv_slider")) {
        const auto name = n.attrs.find("name");
        if (name == n.attrs.end() || name->second.rfind(name_prefix, 0) != 0) {
            continue;
        }
        const auto lo = n.attrs.find("min_value");
        const auto hi = n.attrs.find("max_value");
        if (lo != n.attrs.end() && hi != n.attrs.end()) {
            const auto a = text_io::parse_int<int>(lo->second);
            const auto b = text_io::parse_int<int>(hi->second);
            if (a && b && *a <= *b) {
                return {*a, *b};
            }
        }
    }
    return fallback;
}

const char* type_key(led::MacroLedType t) {
    switch (t) {
    case led::MacroLedType::ON_OFF:
        return "on_off";
    case led::MacroLedType::TOGGLE:
        return "toggle";
    case led::MacroLedType::PRESET:
        return "preset";
    }
    return "on_off";
}

std::optional<led::MacroLedType> type_of(const std::string& key) {
    if (key == "on_off")
        return led::MacroLedType::ON_OFF;
    if (key == "toggle")
        return led::MacroLedType::TOGGLE;
    if (key == "preset")
        return led::MacroLedType::PRESET;
    return std::nullopt;
}

std::string hex_of(uint32_t rgb) {
    char buf[8];
    std::snprintf(buf, sizeof(buf), "#%06X", rgb & 0xFFFFFFu);
    return buf;
}

std::optional<uint32_t> color_of(const std::string& s) {
    if (s.size() != 7 || s[0] != '#') {
        return std::nullopt;
    }
    const auto v = text_io::parse_int<unsigned long>(s.substr(1), 16);
    if (!v || s.substr(1).find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
        return std::nullopt;
    }
    return static_cast<uint32_t>(*v);
}

/// What a macro field may hold: what the page's text field holds, a line of printable text.
bool macro_field_ok(const std::string& s) {
    return s.empty() ||
           (s.size() <= kMaxMacroFieldChars && is_display_name(s, kMaxMacroFieldChars));
}

nlohmann::json action_json(const led::LedStateAction& a) {
    return {{"type", a.action_type.empty() ? "off" : a.action_type},
            {"color", hex_of(a.color)},
            {"brightness", a.brightness},
            {"effect", a.effect_name},
            {"wled_preset", a.wled_preset},
            {"macro", a.macro_gcode}};
}

nlohmann::json device_json(const led::LedMacroInfo& d) {
    return {{"name", d.display_name}, {"type", type_key(d.type)}, {"on", d.on_macro},
            {"off", d.off_macro},     {"toggle", d.toggle_macro}, {"presets", d.presets}};
}

constexpr const char* kStatesPart = "auto.states.";

/// The G-code a device's macro fields hold, in field order.
std::vector<std::string> gcode_lines(const led::LedMacroInfo& d) {
    std::vector<std::string> out;
    for (const std::string* f : {&d.on_macro, &d.off_macro, &d.toggle_macro}) {
        if (!f->empty()) {
            out.push_back(*f);
        }
    }
    for (const auto& p : d.presets) {
        if (!p.empty()) {
            out.push_back(p);
        }
    }
    return out;
}

/// The lines @p next holds that no device of @p stored does, each once.
std::vector<std::string> new_gcode_lines(const std::vector<led::LedMacroInfo>& next,
                                         const std::vector<led::LedMacroInfo>& stored) {
    std::set<std::string> known;
    for (const auto& d : stored) {
        for (auto& line : gcode_lines(d)) {
            known.insert(std::move(line));
        }
    }
    std::vector<std::string> out;
    for (const auto& d : next) {
        for (auto& line : gcode_lines(d)) {
            if (known.insert(line).second) {
                out.push_back(std::move(line));
            }
        }
    }
    return out;
}
constexpr const char* kMacroForm = "led_macro_edit_form";

/// The macro editor's words, from its form: each field's label by the input it labels, the
/// type names in the type dropdown's order (on_off, toggle, preset), and the add button.
nlohmann::json macro_form_words() {
    nlohmann::json words = nlohmann::json::object();
    for (const char* tag :
         {"setting_form_input", "setting_form_dropdown", "setting_form_macro_field"}) {
        for (const XmlNode& n : xml_nodes(read_ui_xml, kMacroForm, tag)) {
            const auto label = n.attrs.find("label");
            if (label == n.attrs.end()) {
                continue;
            }
            for (const char* key : {"input_name", "dropdown_name"}) {
                const auto name = n.attrs.find(key);
                if (name != n.attrs.end() && !words.contains(name->second)) {
                    words[name->second] = translate(label->second);
                }
            }
            const auto options = n.attrs.find("options");
            if (options != n.attrs.end() && !words.contains("types")) {
                nlohmann::json types = nlohmann::json::array();
                size_t start = 0;
                while (start <= options->second.size()) {
                    const size_t end =
                        std::min(options->second.find('\n', start), options->second.size());
                    types.push_back(translate(options->second.substr(start, end - start)));
                    start = end + 1;
                }
                words["types"] = std::move(types);
            }
        }
    }
    if (const auto add = xml_node_text(read_ui_xml, kMacroForm, "macro_add_preset_${index}")) {
        words["add_preset"] = translate(*add);
    }
    return words;
}

/// What a part of the LED settings holds now, as text a revert compares.
std::string part_now(const std::string& part) {
    auto& ctrl = led::LedController::instance();
    auto& as = led::LedAutoState::instance();
    nlohmann::json v;
    if (part == "startup.on") {
        v = ctrl.get_led_on_at_start();
    } else if (part == "startup.brightness") {
        v = ctrl.get_startup_brightness();
    } else if (part == "auto.enabled") {
        v = as.is_enabled();
    } else if (part == "auto.strips") {
        v = as.strips();
    } else if (part == "macro_devices") {
        v = nlohmann::json::array();
        for (const auto& d : settings::saved_macro_devices()) {
            v.push_back(device_json(d));
        }
    } else if (part.rfind(kStatesPart, 0) == 0) {
        const auto* m = as.get_mapping(part.substr(std::strlen(kStatesPart)));
        v = action_json(m ? *m : led::LedStateAction{});
    }
    return json_util::safe_dump(v);
}

} // namespace

namespace {

/// Turns Automatic LED Control on or off when @p enabled says, and evaluates it once when
/// anything it reads was stored: turning it on evaluates already.
void evaluate_once(std::optional<bool> enabled, bool stored) {
    auto& as = led::LedAutoState::instance();
    const bool was_on = as.is_enabled();
    if (enabled) {
        settings::apply_led_auto_enabled(*enabled);
    }
    const bool turned_on = enabled && *enabled && !was_on;
    if (stored && !turned_on) {
        as.evaluate();
    }
}

} // namespace

SetupReply LedsEndpoint::hold(const std::string& body, const std::vector<std::string>& lines) {
    std::string message =
        lv_tr("A browser wants to save these G-code lines as LED macros. The printer runs them "
              "when its lights are switched or its state changes:");
    message += "\n";
    for (const auto& line : lines) {
        message += "\n" + line;
    }
    ui::ConfirmOptions options;
    options.owner_token = lifetime_.token();
    // Declined, or closed without an answer: nothing of the POST is stored.
    options.on_cancel = [this] { confirm_ = "declined"; };
    options.on_dismiss = [this] { confirm_ = "declined"; };
    const auto on_save = [this, body] {
        confirm_ = apply(body, true).status == 200 ? "confirmed" : "refused";
        spdlog::info("[WebSetup] LED macros from the browser: {} on the printer", confirm_);
    };
    if (!ui::modal_confirm(lv_tr("Save LED macros from a browser?"), message.c_str(),
                           ModalSeverity::Warning, lv_tr("Save"), on_save, options)) {
        return json_reply(503, {{"reason", "confirm_unavailable"}});
    }
    confirm_ = "waiting";
    spdlog::info("[WebSetup] LED macros from the browser wait for Save on the printer ({} lines)",
                 lines.size());
    return json_reply(202, {{"confirm_pending", true}, {"lines", lines}});
}

SetupReply LedsEndpoint::handle(SetupRoute route, const std::string& body) {
    switch (route) {
    case SetupRoute::GetLeds:
        return get();
    case SetupRoute::ApplyLeds:
        // One held POST at a time: the printer's screen answers it first.
        if (confirm_ == "waiting") {
            return json_reply(409, {{"reason", "confirm_pending"}});
        }
        return apply(body);
    case SetupRoute::RevertLeds:
        if (confirm_ == "waiting") {
            return json_reply(409, {{"reason", "confirm_pending"}});
        }
        return revert();
    default:
        return {404, {}};
    }
}

SetupReply LedsEndpoint::get() const {
    auto& ctrl = led::LedController::instance();
    auto& as = led::LedAutoState::instance();
    const Range startup = row_range("row_startup_brightness", {1, 100});
    const Range bright = slider_range("auto_brightness_", {0, 100});
    const Range wled = slider_range("auto_wled_", {1, 50});

    nlohmann::json rows = nlohmann::json::array();
    for (const XmlSettingRow& r : scan_page_rows(read_ui_xml, kPage)) {
        rows.push_back({{"row", r.row},
                        {"label", translate(r.label)},
                        {"description", translate(r.description)}});
    }
    nlohmann::json devices = nlohmann::json::array();
    for (const auto& s : ctrl.all_selectable_strips()) {
        devices.push_back({{"id", s.id}, {"name", led::device_display_name(s)}});
    }
    nlohmann::json actions = nlohmann::json::array();
    for (const auto& t : settings::led_action_types()) {
        actions.push_back({{"key", t}, {"label", translate(settings::led_action_label(t))}});
    }
    nlohmann::json effects = nlohmann::json::array();
    for (const auto& e : ctrl.effects().effects()) {
        effects.push_back({{"name", e.name}, {"label", e.display_name}});
    }
    nlohmann::json macros = nlohmann::json::array();
    for (const auto& [label, gcode] : settings::led_auto_macro_choices()) {
        macros.push_back({{"label", label}, {"gcode", gcode}});
    }
    nlohmann::json states = nlohmann::json::array();
    for (const auto& r : settings::led_state_rows()) {
        const auto* m = as.get_mapping(r.key);
        states.push_back({{"key", r.key},
                          {"label", translate(r.label)},
                          {"action", action_json(m ? *m : led::LedStateAction{})}});
    }
    nlohmann::json macro_devices = nlohmann::json::array();
    for (const auto& d : settings::saved_macro_devices()) {
        macro_devices.push_back(device_json(d));
    }
    return json_reply(200, {{"title", translate("LED Settings")},
                            {"rows", std::move(rows)},
                            {"startup",
                             {{"on", ctrl.get_led_on_at_start()},
                              {"brightness", ctrl.get_startup_brightness()},
                              {"min", startup.min},
                              {"max", startup.max}}},
                            {"auto",
                             {{"enabled", as.is_enabled()},
                              {"strips", as.strips().empty() ? as.targets() : as.strips()},
                              {"devices", std::move(devices)},
                              {"actions", std::move(actions)},
                              {"effects", std::move(effects)},
                              {"macros", std::move(macros)},
                              {"states", std::move(states)},
                              {"brightness", {bright.min, bright.max}},
                              {"wled_preset", {wled.min, wled.max}}}},
                            {"macro_devices",
                             {{"devices", std::move(macro_devices)},
                              {"discovered", ctrl.discovered_macros()},
                              {"max_chars", kMaxMacroFieldChars},
                              {"words", macro_form_words()},
                              {"max_presets", kMaxMacroPresets}}},
                            {"confirm", confirm_},
                            {"can_revert", can_revert()}});
}

SetupReply LedsEndpoint::apply(const std::string& body, bool confirmed) {
    const nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (!j.is_object()) {
        return json_reply(400, {{"error", "body needs to be an object"}});
    }
    auto bad = [](const std::string& why) { return json_reply(400, {{"error", why}}); };
    auto& ctrl = led::LedController::instance();
    auto& as = led::LedAutoState::instance();

    // Startup.
    std::optional<bool> on_at_start;
    std::optional<int> startup_brightness;
    if (const nlohmann::json* s = json_util::find_member(j, "startup")) {
        if (!s->is_object()) {
            return bad("startup needs an object");
        }
        if (const nlohmann::json* on = json_util::find_member(*s, "on")) {
            on_at_start = json_util::read_scalar<bool>(*on);
            if (!on_at_start) {
                return bad("startup.on needs true or false");
            }
        }
        if (const nlohmann::json* b = json_util::find_member(*s, "brightness")) {
            const Range r = row_range("row_startup_brightness", {1, 100});
            const auto v =
                b->is_number_integer() ? json_util::read_scalar<long long>(*b) : std::nullopt;
            if (!v || *v < r.min || *v > r.max) {
                return bad("startup.brightness needs an integer from " + std::to_string(r.min) +
                           " to " + std::to_string(r.max));
            }
            startup_brightness = static_cast<int>(*v);
        }
    }

    // Automatic LED Control.
    std::optional<bool> auto_enabled;
    std::optional<std::vector<std::string>> strips;
    std::vector<std::pair<std::string, led::LedStateAction>> mappings;
    if (const nlohmann::json* a = json_util::find_member(j, "auto")) {
        if (!a->is_object()) {
            return bad("auto needs an object");
        }
        if (const nlohmann::json* e = json_util::find_member(*a, "enabled")) {
            auto_enabled = json_util::read_scalar<bool>(*e);
            if (!auto_enabled) {
                return bad("auto.enabled needs true or false");
            }
        }
        if (const nlohmann::json* s = json_util::find_member(*a, "strips")) {
            if (!s->is_array() || s->size() > kMaxAutoStrips) {
                return bad("auto.strips needs a list of devices");
            }
            const auto devices = ctrl.all_selectable_strips();
            std::vector<std::string> ids;
            std::set<std::string> seen;
            for (const auto& item : *s) {
                const auto id = json_util::read_scalar<std::string>(item);
                const bool known =
                    id && std::any_of(devices.begin(), devices.end(),
                                      [&id](const led::LedStripInfo& d) { return d.id == *id; });
                if (!known || !seen.insert(*id).second) {
                    return bad("auto.strips names a device this page does not list, or one twice");
                }
                ids.push_back(*id);
            }
            strips = std::move(ids);
        }
        if (const nlohmann::json* st = json_util::find_member(*a, "states")) {
            if (!st->is_object()) {
                return bad("auto.states needs an object");
            }
            const auto types = settings::led_action_types();
            const auto effects = ctrl.effects().effects();
            const auto macros = settings::led_auto_macro_choices();
            const Range bright = slider_range("auto_brightness_", {0, 100});
            const Range wled = slider_range("auto_wled_", {1, 50});
            const auto& rows = settings::led_state_rows();
            for (const auto& item : st->items()) {
                const std::string key = item.key();
                if (std::none_of(rows.begin(), rows.end(),
                                 [&key](const settings::LedStateRow& r) { return key == r.key; })) {
                    return bad("not a state this page lists: " + key.substr(0, 32));
                }
                const nlohmann::json& v = item.value();
                const auto type = json_util::read_field<std::string>(v, "type");
                if (!type || std::find(types.begin(), types.end(), *type) == types.end()) {
                    return bad(key + ": not an action this page offers now");
                }
                // The action as the page builds it: the fields its type uses, each bounded.
                led::LedStateAction action;
                action.action_type = *type;
                auto int_in = [&v](const char* f, Range r, int& out) {
                    const nlohmann::json* x = json_util::find_member(v, f);
                    const auto n = x && x->is_number_integer()
                                       ? json_util::read_scalar<long long>(*x)
                                       : std::nullopt;
                    if (!n || *n < r.min || *n > r.max) {
                        return false;
                    }
                    out = static_cast<int>(*n);
                    return true;
                };
                if (*type == "brightness" || *type == "color") {
                    if (!int_in("brightness", bright, action.brightness)) {
                        return bad(key + ": brightness needs an integer from " +
                                   std::to_string(bright.min) + " to " +
                                   std::to_string(bright.max));
                    }
                }
                if (*type == "color") {
                    const auto c = color_of(json_util::safe_string(v, "color"));
                    if (!c) {
                        return bad(key + ": color needs #RRGGBB");
                    }
                    action.color = *c;
                } else if (*type == "effect") {
                    const auto name = json_util::read_field<std::string>(v, "effect");
                    if (!name || std::none_of(effects.begin(), effects.end(),
                                              [&name](const auto& e) { return e.name == *name; })) {
                        return bad(key + ": not an effect this printer has");
                    }
                    action.effect_name = *name;
                } else if (*type == "wled_preset") {
                    if (!int_in("wled_preset", wled, action.wled_preset)) {
                        return bad(key + ": wled_preset needs an integer from " +
                                   std::to_string(wled.min) + " to " + std::to_string(wled.max));
                    }
                } else if (*type == "macro") {
                    const auto gcode = json_util::read_field<std::string>(v, "macro");
                    if (!gcode ||
                        std::none_of(macros.begin(), macros.end(),
                                     [&gcode](const auto& m) { return m.second == *gcode; })) {
                        return bad(key + ": not a macro device this page lists");
                    }
                    action.macro_gcode = *gcode;
                }
                mappings.emplace_back(key, action);
            }
        }
    }

    // Macro devices: the whole list, each checked as the editor's Save checks it.
    std::optional<std::vector<led::LedMacroInfo>> devices;
    if (const nlohmann::json* md = json_util::find_member(j, "macro_devices")) {
        if (!md->is_array() || md->size() > kMaxMacroDevices) {
            return bad("macro_devices needs a list of at most " + std::to_string(kMaxMacroDevices));
        }
        std::vector<led::LedMacroInfo> list;
        for (const auto& d : *md) {
            const auto type = type_of(json_util::safe_string(d, "type"));
            if (!d.is_object() || !type) {
                return bad("a macro device needs a type: on_off, toggle or preset");
            }
            led::LedMacroInfo info;
            info.type = *type;
            info.display_name = json_util::safe_string(d, "name");
            auto field = [&d](const char* key, std::string& out) {
                const nlohmann::json* f = json_util::find_member(d, key);
                if (!f) {
                    return true;
                }
                const auto s = json_util::read_scalar<std::string>(*f);
                if (!s || !macro_field_ok(*s)) {
                    return false;
                }
                out = *s;
                return true;
            };
            if (!macro_field_ok(info.display_name)) {
                return bad("a device name holds one line of at most " +
                           std::to_string(kMaxMacroFieldChars) + " characters");
            }
            // The fields its type uses, as the editor keeps them.
            bool ok = true;
            if (info.type == led::MacroLedType::ON_OFF) {
                ok = field("on", info.on_macro) && field("off", info.off_macro);
            } else if (info.type == led::MacroLedType::TOGGLE) {
                ok = field("toggle", info.toggle_macro);
            } else {
                const nlohmann::json* p = json_util::find_member(d, "presets");
                ok = p && p->is_array() && p->size() <= kMaxMacroPresets;
                for (size_t i = 0; ok && i < p->size(); ++i) {
                    const auto s = json_util::read_scalar<std::string>((*p)[i]);
                    ok = s && macro_field_ok(*s);
                    if (ok) {
                        info.presets.push_back(*s);
                    }
                }
            }
            if (!ok) {
                return bad(info.display_name.substr(0, 32) +
                           ": a macro holds one line of at most " +
                           std::to_string(kMaxMacroFieldChars) + " characters");
            }
            if (const char* refusal = settings::check_macro_device(info)) {
                return bad(translate(refusal));
            }
            list.push_back(std::move(info));
        }
        devices = std::move(list);
    }

    if (!on_at_start && !startup_brightness && !auto_enabled && !strips && mappings.empty() &&
        !devices) {
        return json_reply(200, {{"changed", 0}});
    }
    // The editor's Save writes the list by index, and its draft is not a device.
    if (devices && settings::get_led_settings_overlay().editing_macro_device()) {
        return json_reply(409, {{"reason", "editing_on_device"}});
    }
    if (devices && !confirmed) {
        const auto lines = new_gcode_lines(*devices, settings::saved_macro_devices());
        if (!lines.empty()) {
            return hold(body, lines);
        }
    }

    Revert before;
    before.printer = Config::get_instance()->get_active_printer_id();
    if (on_at_start) {
        before.on_at_start = ctrl.get_led_on_at_start();
    }
    if (startup_brightness) {
        before.startup_brightness = ctrl.get_startup_brightness();
    }
    if (auto_enabled) {
        before.auto_enabled = as.is_enabled();
    }
    if (strips) {
        before.auto_strips = as.strips();
    }
    for (const auto& [key, action] : mappings) {
        const auto* m = as.get_mapping(key);
        before.mappings[key] = m ? *m : led::LedStateAction{};
    }
    if (devices) {
        before.macro_devices = settings::saved_macro_devices();
    }

    if (devices) {
        // Dropping a device can drop it from the targets too.
        before.auto_strips = as.strips();
    }

    if (on_at_start) {
        settings::apply_led_on_at_start(*on_at_start);
    }
    if (startup_brightness) {
        settings::apply_startup_brightness(*startup_brightness);
    }
    // Every part stored first, then Automatic LED Control evaluated once: a state's toggle
    // macro runs once, not once per part.
    if (strips) {
        settings::store_led_auto_strips(*strips);
    }
    // After the targets: a device this list drops leaves them as the screen's Delete does.
    if (devices) {
        settings::apply_macro_devices(*devices);
    }
    for (const auto& [key, action] : mappings) {
        settings::store_led_auto_mapping(key, action);
    }
    evaluate_once(auto_enabled, strips.has_value() || !mappings.empty());
    for (const char* part :
         {"startup.on", "startup.brightness", "auto.enabled", "auto.strips", "macro_devices"}) {
        before.after[part] = part_now(part);
    }
    for (const auto& [key, action] : mappings) {
        before.after[kStatesPart + key] = part_now(kStatesPart + key);
    }
    revert_ = std::move(before);
    // The page shows the change if it is open.
    settings::get_led_settings_overlay().refresh();
    spdlog::info("[WebSetup] LED settings changed from the browser");
    return json_reply(200, {{"changed", 1}});
}

SetupReply LedsEndpoint::revert() {
    if (!revert_) {
        return json_reply(404, {{"reason", "nothing_to_revert"}});
    }
    if (Config::get_instance()->get_active_printer_id() != revert_->printer) {
        revert_.reset();
        return json_reply(409, {{"reason", "printer_changed"}});
    }
    if (revert_->macro_devices && settings::get_led_settings_overlay().editing_macro_device()) {
        return json_reply(409, {{"reason", "editing_on_device"}});
    }
    const Revert r = std::move(*revert_);
    revert_.reset();
    // A part is put back only while it still holds what the POST left: one the screen
    // changed since is newer than this revert.
    nlohmann::json changed = nlohmann::json::array();
    auto unchanged = [&r, &changed](const std::string& part) {
        const auto after = r.after.find(part);
        if (after != r.after.end() && part_now(part) != after->second) {
            changed.push_back(part);
            return false;
        }
        return true;
    };
    if (r.on_at_start && unchanged("startup.on")) {
        settings::apply_led_on_at_start(*r.on_at_start);
    }
    if (r.startup_brightness && unchanged("startup.brightness")) {
        settings::apply_startup_brightness(*r.startup_brightness);
    }
    const bool strips_back = r.auto_strips && unchanged("auto.strips");
    if (r.macro_devices && unchanged("macro_devices")) {
        settings::apply_macro_devices(*r.macro_devices);
    }
    if (strips_back) {
        settings::store_led_auto_strips(*r.auto_strips);
    }
    bool mapped = false;
    for (const auto& [key, action] : r.mappings) {
        if (unchanged(kStatesPart + key)) {
            settings::store_led_auto_mapping(key, action);
            mapped = true;
        }
    }
    std::optional<bool> enabled;
    if (r.auto_enabled && unchanged("auto.enabled")) {
        enabled = r.auto_enabled;
    }
    evaluate_once(enabled, strips_back || mapped);
    settings::get_led_settings_overlay().refresh();
    spdlog::info("[WebSetup] LED settings reverted from the browser");
    return json_reply(200, {{"reverted", true}, {"changed_on_device", std::move(changed)}});
}

} // namespace helix::web_setup
