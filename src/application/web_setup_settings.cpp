// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_settings.h"

#include "ui_settings_appearance.h"
#include "ui_settings_printing.h"
#include "ui_settings_touch.h"

#include "audio_settings_manager.h"
#include "core/text_io.h"
#include "display_settings_manager.h"
#include "input_settings_manager.h"
#include "json_utils.h"
#include "settings_manager.h"
#include "system_settings_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>

namespace helix::web_setup {

namespace {

DisplaySettingsManager& display() {
    return DisplaySettingsManager::instance();
}
InputSettingsManager& input() {
    return InputSettingsManager::instance();
}
AudioSettingsManager& audio() {
    return AudioSettingsManager::instance();
}
SettingsManager& printer() {
    return SettingsManager::instance();
}
SystemSettingsManager& system_settings() {
    return SystemSettingsManager::instance();
}

constexpr const char* kDisplayPage = "settings_display_overlay";
constexpr const char* kAppearancePage = "settings_appearance_overlay";
constexpr const char* kTouchPage = "settings_touch_overlay";
constexpr const char* kSoundPage = "settings_sound_overlay";
constexpr const char* kPrintingPage = "settings_printing_overlay";
constexpr const char* kLanguagePage = "settings_language_time_overlay";
constexpr const char* kSystemPage = "settings_system_overlay";
/// The Settings hub, whose group headers name the groups.
constexpr const char* kHubPage = "settings_panel";

using K = SettingKind;

/// Each set calls what that row's callback on the settings page calls.
const std::vector<WebSetting> kRows = {
    // Screen: Display
    {"/brightness", "screen", kDisplayPage, "display_brightness_row", "row_brightness", K::Range,
     "%", nullptr, nullptr, [] { return display().get_brightness(); },
     [](int v) { display().set_brightness(v); }},
    {"/display/sleep_sec", "screen", kDisplayPage, "display_sleep_row", "row_display_sleep",
     K::Choice, "", &DisplaySettingsManager::index_to_sleep_seconds, nullptr,
     [] { return display().get_display_sleep_sec(); },
     [](int v) { display().set_display_sleep_sec(v); }},
    {"/display/screensaver_clock_face", "screen", kDisplayPage, kDisplayPage,
     "row_screensaver_clock_face", K::Choice, "", nullptr, nullptr,
     [] { return display().get_screensaver_clock_face(); },
     [](int v) { display().set_screensaver_clock_face(v); }},
    {"/display/screensaver_print_progress", "screen", kDisplayPage, kDisplayPage,
     "row_screensaver_print_progress", K::Toggle, "", nullptr, nullptr,
     [] { return static_cast<int>(display().get_screensaver_print_progress()); },
     [](int v) { display().set_screensaver_print_progress(v != 0); }},
    {"/display/sleep_while_printing", "screen", kDisplayPage, kDisplayPage,
     "row_sleep_while_printing", K::Toggle, "", nullptr, nullptr,
     [] { return static_cast<int>(display().get_sleep_while_printing()); },
     [](int v) { display().set_sleep_while_printing(v != 0); }},
    // Screen: Appearance
    {"/dark_mode", "screen", kAppearancePage, kAppearancePage, "row_dark_mode", K::Toggle, "",
     nullptr, nullptr, [] { return static_cast<int>(display().get_dark_mode()); },
     [](int v) { settings::apply_dark_mode(v != 0); }},
    {"/display/glass_effects", "screen", kAppearancePage, kAppearancePage, "row_glass_effects",
     K::Toggle, "", nullptr, nullptr,
     [] { return static_cast<int>(display().get_glass_effects()); },
     [](int v) { display().set_glass_effects(v != 0); }},
    {"/display/animations_enabled", "screen", kAppearancePage, kAppearancePage, "row_animations",
     K::Toggle, "", nullptr, nullptr,
     [] { return static_cast<int>(display().get_animations_enabled()); },
     [](int v) { display().set_animations_enabled(v != 0); }},
    {"/appearance/show_widget_labels", "screen", kAppearancePage, kAppearancePage,
     "row_widget_labels", K::Toggle, "", nullptr, nullptr,
     [] { return static_cast<int>(printer().get_show_widget_labels()); },
     [](int v) { printer().set_show_widget_labels(v != 0); }},
    {"/display/speed_flow_physical_units", "screen", kAppearancePage, kAppearancePage,
     "row_speed_flow_units", K::Toggle, "", nullptr, nullptr,
     [] { return static_cast<int>(display().get_speed_flow_physical_units()); },
     [](int v) { display().set_speed_flow_physical_units(v != 0); }},
    {"/display/temp_unit", "screen", kAppearancePage, kAppearancePage, "row_temp_unit", K::Choice,
     "", nullptr, nullptr, [] { return static_cast<int>(display().get_temp_unit()); },
     [](int v) { display().set_temp_unit(static_cast<units::TempUnit>(v)); }},
    {"appearance/tool_number_style", "screen", kAppearancePage, kAppearancePage,
     "row_tool_number_style", K::Choice, "", nullptr, nullptr,
     [] { return static_cast<int>(printer().get_tool_number_style_setting()); },
     [](int v) {
         printer().set_tool_number_style_setting(static_cast<ui::ToolNumberStyleSetting>(v));
     }},
    {"/display/bed_mesh_render_mode", "screen", kAppearancePage, kAppearancePage,
     "row_bed_mesh_mode", K::Choice, "", nullptr, nullptr,
     [] { return display().get_bed_mesh_render_mode(); },
     [](int v) { display().set_bed_mesh_render_mode(v); }},
    // Screen: Touch & Input
    {"/input/debug_touches", "screen", kTouchPage, kTouchPage, "row_debug_touches", K::Toggle, "",
     nullptr, nullptr, [] { return static_cast<int>(input().get_debug_touches()); },
     [](int v) { input().set_debug_touches(v != 0); }},
    {"/input/scroll_limit", "screen", kTouchPage, kTouchPage, "row_scroll_limit", K::Range, "px",
     nullptr, nullptr, [] { return input().get_scroll_limit(); },
     [](int v) { input().set_scroll_limit(v); }},
    {"/input/long_press_time", "screen", kTouchPage, kTouchPage, "row_long_press_time", K::Range,
     "ms", nullptr, nullptr, [] { return input().get_long_press_time(); },
     [](int v) { input().set_long_press_time(v); }},
    {"/input/home_edit_mode_enabled", "screen", kTouchPage, kTouchPage, "row_home_edit_mode",
     K::Toggle, "", nullptr, nullptr,
     [] { return static_cast<int>(input().get_home_edit_mode_enabled()); },
     [](int v) { input().set_home_edit_mode_enabled(v != 0); }},
    {"/input/keypad_layout", "screen", kTouchPage, kTouchPage, "row_keypad_layout", K::Choice, "",
     nullptr, nullptr, [] { return static_cast<int>(input().get_keypad_layout()); },
     [](int v) { input().set_keypad_layout(static_cast<KeypadLayout>(v)); }},
    {"/display/hide_keyboard_with_hardware", "screen", kTouchPage, kTouchPage,
     "row_hide_keyboard_with_hardware", K::Toggle, "", nullptr, nullptr,
     [] { return static_cast<int>(display().get_hide_keyboard_with_hardware()); },
     [](int v) { display().set_hide_keyboard_with_hardware(v != 0); }},
    {"/display/page_scroll_buttons", "screen", kTouchPage, kTouchPage, "row_page_scroll_buttons",
     K::Toggle, "", nullptr, nullptr,
     [] { return static_cast<int>(display().get_page_scroll_buttons()); },
     [](int v) { settings::apply_page_scroll_buttons(v != 0); }},
    // Screen: Sound
    {"/sounds_enabled", "screen", kSoundPage, kSoundPage, "row_sounds", K::Toggle, "", nullptr,
     nullptr, [] { return static_cast<int>(audio().get_sounds_enabled()); },
     [](int v) { audio().set_sounds_enabled(v != 0); }},
    {"/sounds/volume", "screen", kSoundPage, kSoundPage, "row_volume", K::Range, "%", nullptr,
     nullptr, [] { return audio().get_volume(); }, [](int v) { audio().set_volume(v); }},
    {"/ui_sounds_enabled", "screen", kSoundPage, kSoundPage, "row_ui_sounds", K::Toggle, "",
     nullptr, nullptr, [] { return static_cast<int>(audio().get_ui_sounds_enabled()); },
     [](int v) { audio().set_ui_sounds_enabled(v != 0); }},
    // Printer: Printing
    {"enclosure_style", "printer", kPrintingPage, kPrintingPage, "row_enclosure_style", K::Choice,
     "", nullptr, nullptr, [] { return static_cast<int>(printer().get_enclosure_style()); },
     [](int v) { printer().set_enclosure_style(static_cast<bed_drying::EnclosureStyle>(v)); }},
    {"filament/auto_cooldown", "printer", kPrintingPage, kPrintingPage,
     "row_filament_auto_cooldown", K::Toggle, "", nullptr, nullptr,
     [] { return static_cast<int>(printer().get_filament_auto_cooldown()); },
     [](int v) { settings::apply_filament_auto_cooldown(v != 0); }},
    {"filament/auto_open_editor", "printer", kPrintingPage, kPrintingPage,
     "row_filament_auto_open_editor", K::Toggle, "", nullptr, nullptr,
     [] { return static_cast<int>(printer().get_filament_auto_open_editor()); },
     [](int v) { printer().set_filament_auto_open_editor(v != 0); }},
    {"filament/presets_heat_bed_and_chamber", "printer", kPrintingPage, kPrintingPage,
     "row_material_presets_heat_bed_and_chamber", K::Toggle, "", nullptr, nullptr,
     [] { return static_cast<int>(printer().get_material_presets_heat_bed_and_chamber()); },
     [](int v) { printer().set_material_presets_heat_bed_and_chamber(v != 0); }},
    {"ams/number_lanes_from_zero", "printer", kPrintingPage, kPrintingPage,
     "row_number_lanes_from_zero", K::Toggle, "", nullptr, nullptr,
     [] { return static_cast<int>(printer().get_number_lanes_from_zero()); },
     [](int v) { printer().set_number_lanes_from_zero(v != 0); }},
    // HelixScreen: Language & Time
    {"/language", "helixscreen", kLanguagePage, kLanguagePage, "row_language", K::Choice, "",
     nullptr, &SystemSettingsManager::get_language_options,
     [] { return system_settings().get_language_index(); },
     [](int v) { system_settings().set_language_by_index(v); }},
    {"/display/time_format", "helixscreen", kLanguagePage, kLanguagePage, "row_time_format",
     K::Choice, "", nullptr, nullptr, [] { return static_cast<int>(display().get_time_format()); },
     [](int v) { display().set_time_format(static_cast<TimeFormat>(v)); }},
    {"/display/date_format", "helixscreen", kLanguagePage, kLanguagePage, "row_date_format",
     K::Choice, "", nullptr, nullptr, [] { return static_cast<int>(display().get_date_format()); },
     [](int v) { display().set_date_format(static_cast<DateFormat>(v)); }},
    // HelixScreen: System
    {"/log_level", "helixscreen", kSystemPage, kSystemPage, "row_log_level", K::Choice, "", nullptr,
     nullptr, [] { return system_settings().get_log_level_index(); },
     [](int v) { system_settings().set_log_level_by_index(v); }},
};

constexpr const char* kNotOnSettings =
    "not on a Settings page: set where it is used (its own panel or modal)";
constexpr const char* kSafety = "Safety & Alerts: never changed from a browser";
constexpr const char* kSharing = "Screen Sharing: turning it off would cut off the browser";
constexpr const char* kAndroid = "Android only";
constexpr const char* kRestart = "needs a restart to apply";

const std::vector<ExcludedSetting> kExcluded = {
    // DisplaySettingsManager
    {"/display/use_system_keyboard", kAndroid},
    {"/display/keep_navbar_visible", kAndroid},
    {"/display/print_status_show_camera", kNotOnSettings},
    {"/display/gcode_render_mode",
     "its options depend on the build's 3D support and are rewritten in C++"},
    // InputSettingsManager
    {"/input/scroll_throw", kNotOnSettings},
    {"/input/scroll_guard", kRestart},
    // SystemSettingsManager
    {"/update/channel", "update channel: chosen on the screen, with its warnings"},
    {"/telemetry_enabled", "privacy opt-in: chosen on the screen, with its explanation"},
    {"/wifi_enabled", "Wi-Fi: one bad change cuts off the browser making it"},
    {"/update/auto_mode", "the Updates page offers two or three options by platform"},
    // AudioSettingsManager
    {"/completion_alert", kSafety},
    // SettingsManager
    {"z_movement_style", kNotOnSettings},
    {"filament/extrude_speed", kNotOnSettings},
    {"filament/extrude_length_0", kNotOnSettings},
    {"filament/extrude_length_1", kNotOnSettings},
    {"filament/extrude_length_2", kNotOnSettings},
    {"motion/jog_speed_xy", kNotOnSettings},
    {"motion/jog_speed_z", kNotOnSettings},
    {"motion/show_actual_position", kNotOnSettings},
    {"motion/bed_map_clearance", kNotOnSettings},
    {"motion/layout", kNotOnSettings},
    {"ams/eject_distance", kNotOnSettings},
    {"ams/eject_velocity", kNotOnSettings},
    {"appearance/toolhead_style", "its options are built at run time from the printer's heads"},
    {"/printers/show_printer_switcher", kNotOnSettings},
    {"filament/auto_color_map", kNotOnSettings},
    {"ams/unload_after_print", kNotOnSettings},
    {"ams/end_of_print_unload_tools", kNotOnSettings},
    {"nozzle/high_flow_heads", kNotOnSettings},
    {"nozzle/flow_set_heads", kNotOnSettings},
    {"ams/always_show_bypass_spool", kNotOnSettings},
    {"ams/keep_spool_info_on_eject", kNotOnSettings},
    {"ams/tag_links_spoolman", kNotOnSettings},
    {"ams/force_bypass_controls", kNotOnSettings},
    {"/console/filter_temps", kNotOnSettings},
    {"/console/filter_firmware_noise", kNotOnSettings},
    {"/detection/enabled", kSafety},
    {"/detection/pause_on_detect", kSafety},
    {"detection/policy_u1", kNotOnSettings},
    {"z_offset/save_mode", kNotOnSettings},
    {"belt_tension/layout", kNotOnSettings},
    {"temp_graph/show_mcu", kNotOnSettings},
    {"temp_graph/show_host", kNotOnSettings},
    {"temp_graph/show_drivers", kNotOnSettings},
    {"/host_terminal/enabled", "host shell access: turned on at the screen, never remotely"},
    {"/host_terminal/warning_seen", kNotOnSettings},
    // SafetySettingsManager
    {"/safety/estop_require_confirmation", kSafety},
    {"/safety/cancel_escalation_enabled", kSafety},
    {"/safety/macro_require_confirmation", kSafety},
    {"/safety/allow_cold_extrude", kSafety},
    {"/safety/tool_change_require_confirmation", kSafety},
    {"/safety/motors_off_require_confirmation", kSafety},
    {"/safety/power_require_confirmation", kSafety},
    {"/safety/power_target", kSafety},
    // RemoteScreenSettingsManager
    {"remote_screen/enabled", kSharing},
    {"remote_screen/control", kSharing},
    {"remote_screen/webcam", kSharing},
};

std::string decode_entities(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') {
            out += s[i];
            continue;
        }
        const size_t semi = s.find(';', i);
        if (semi == std::string::npos) {
            out += s[i];
            continue;
        }
        const std::string ent = s.substr(i + 1, semi - i - 1);
        if (ent == "amp") {
            out += '&';
        } else if (ent == "lt") {
            out += '<';
        } else if (ent == "gt") {
            out += '>';
        } else if (ent == "quot") {
            out += '"';
        } else if (ent == "apos") {
            out += '\'';
        } else if (!ent.empty() && ent[0] == '#') {
            const auto cp = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')
                                ? text_io::parse_int<unsigned>(ent.substr(2), 16)
                                : text_io::parse_int<unsigned>(ent.substr(1));
            if (!cp || *cp >= 0x80) {
                out += s.substr(i, semi - i + 1); // only ASCII is ever escaped in our XML
                i = semi;
                continue;
            }
            out += static_cast<char>(*cp);
        } else {
            out += s.substr(i, semi - i + 1);
        }
        i = semi;
    }
    return out;
}

std::vector<std::string> split_lines(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= s.size()) {
        const size_t nl = s.find('\n', start);
        const std::string line = s.substr(start, nl == std::string::npos ? nl : nl - start);
        if (!line.empty()) {
            out.push_back(line);
        }
        if (nl == std::string::npos) {
            break;
        }
        start = nl + 1;
    }
    return out;
}

SetupReply json_reply(int status, const nlohmann::json& body) {
    return {status, json_util::safe_dump(body)};
}

const char* kind_name(SettingKind kind) {
    switch (kind) {
    case SettingKind::Toggle:
        return "toggle";
    case SettingKind::Range:
        return "range";
    case SettingKind::Choice:
        return "choice";
    }
    return "toggle";
}

/// A browser-chosen key as an error repeats it.
std::string shown_key(const std::string& key) {
    constexpr size_t kMaxShown = 32;
    return key.size() <= kMaxShown ? key : key.substr(0, kMaxShown) + "...";
}

} // namespace

const std::vector<WebSetting>& web_settings() {
    return kRows;
}

const std::vector<ExcludedSetting>& excluded_settings() {
    return kExcluded;
}

std::optional<std::map<std::string, std::string>> xml_named_attributes(const std::string& xml,
                                                                       const std::string& name) {
    const std::string needle = "name=\"" + name + "\"";
    size_t at = 0;
    while ((at = xml.find(needle, at)) != std::string::npos) {
        const size_t open = xml.rfind('<', at);
        // Inside a comment: the last "<!--" before the match has no "-->" after it.
        const size_t comment = xml.rfind("<!--", at);
        const bool commented = comment != std::string::npos && xml.find("-->", comment) > at;
        if (open == std::string::npos || commented) {
            at += needle.size();
            continue;
        }
        std::map<std::string, std::string> attrs;
        size_t i = open + 1;
        while (i < xml.size() && !std::isspace(static_cast<unsigned char>(xml[i])) &&
               xml[i] != '>') {
            ++i; // the tag name
        }
        while (i < xml.size() && xml[i] != '>') {
            while (i < xml.size() && std::isspace(static_cast<unsigned char>(xml[i]))) {
                ++i;
            }
            const size_t key_start = i;
            while (i < xml.size() && xml[i] != '=' && xml[i] != '>' && xml[i] != '/' &&
                   !std::isspace(static_cast<unsigned char>(xml[i]))) {
                ++i;
            }
            const std::string key = xml.substr(key_start, i - key_start);
            if (i < xml.size() && xml[i] == '=' && i + 1 < xml.size() && xml[i + 1] == '"') {
                const size_t value_start = i + 2;
                const size_t value_end = xml.find('"', value_start);
                if (value_end == std::string::npos) {
                    return std::nullopt;
                }
                attrs[key] = decode_entities(xml.substr(value_start, value_end - value_start));
                i = value_end + 1;
            } else if (i < xml.size() && xml[i] != '>') {
                ++i;
            }
        }
        return attrs;
    }
    return std::nullopt;
}

std::string xml_title_after(const std::string& xml, const std::string& name) {
    const size_t at = xml.find("name=\"" + name + "\"");
    if (at == std::string::npos) {
        return {};
    }
    const std::string needle = "title=\"";
    const size_t t = xml.find(needle, at);
    if (t == std::string::npos) {
        return {};
    }
    const size_t end = xml.find('"', t + needle.size());
    return end == std::string::npos
               ? std::string()
               : decode_entities(xml.substr(t + needle.size(), end - t - needle.size()));
}

// SettingsEndpoint

SettingsEndpoint::SettingsEndpoint(Env env) : env_(std::move(env)) {}

SetupReply SettingsEndpoint::handle(SetupRoute route, const std::string& body) {
    switch (route) {
    case SetupRoute::GetSettings:
        return get_settings();
    case SetupRoute::ApplySettings:
        return apply(body);
    case SetupRoute::RevertSettings:
        return revert();
    default:
        return {404, {}};
    }
}

const WebSetting* SettingsEndpoint::find(const std::string& key) const {
    for (const WebSetting& row : *env_.rows) {
        if (key == row.key) {
            return &row;
        }
    }
    return nullptr;
}

std::optional<SettingsEndpoint::Shown> SettingsEndpoint::shown(const WebSetting& row) {
    const auto xml = env_.read_xml(row.row_file);
    const auto attrs = xml ? xml_named_attributes(*xml, row.row) : std::nullopt;
    if (!attrs) {
        spdlog::warn("[WebSetup] Settings row '{}' not found in {}.xml", row.row, row.row_file);
        return std::nullopt;
    }
    auto attr = [&attrs](const char* k) {
        const auto it = attrs->find(k);
        return it == attrs->end() ? std::string() : it->second;
    };
    Shown s;
    s.label = attr("label");
    s.description = attr("description");
    if (row.kind == SettingKind::Range) {
        const auto min = text_io::parse_int<int>(attr("min"));
        const auto max = text_io::parse_int<int>(attr("max"));
        const auto step = text_io::parse_int<int>(attr("step"));
        if (!min || !max || *min > *max) {
            spdlog::warn("[WebSetup] Settings row '{}' has no usable min/max", row.row);
            return std::nullopt;
        }
        s.min = *min;
        s.max = *max;
        s.step = step && *step > 0 ? *step : 1;
    } else if (row.kind == SettingKind::Choice) {
        std::string options = row.options ? row.options() : attr("options_tag");
        if (options.empty()) {
            options = attr("options");
        }
        const auto lines = split_lines(options);
        for (size_t i = 0; i < lines.size(); ++i) {
            const int index = static_cast<int>(i);
            s.options.emplace_back(row.option_value ? row.option_value(index) : index, lines[i]);
        }
        if (s.options.empty()) {
            spdlog::warn("[WebSetup] Settings row '{}' has no options", row.row);
            return std::nullopt;
        }
    }
    return s;
}

SetupReply SettingsEndpoint::get_settings() {
    const auto hub = env_.read_xml(kHubPage);
    nlohmann::json groups = nlohmann::json::array();
    std::map<std::string, std::optional<std::string>> page_xml;
    for (const WebSetting& row : *env_.rows) {
        const auto s = shown(row);
        if (!s) {
            continue;
        }
        if (groups.empty() || groups.back()["id"] != row.group) {
            const std::string title =
                hub ? xml_title_after(*hub, std::string("group_") + row.group) : std::string();
            groups.push_back({{"id", row.group},
                              {"name", env_.translate(title.empty() ? row.group : title)},
                              {"sections", nlohmann::json::array()}});
        }
        nlohmann::json& sections = groups.back()["sections"];
        if (sections.empty() || sections.back()["page"] != row.page) {
            auto& xml = page_xml[row.page];
            if (!xml) {
                xml = env_.read_xml(row.page);
            }
            const auto page_attrs = xml ? xml_named_attributes(*xml, row.page) : std::nullopt;
            std::string title = row.page;
            if (page_attrs && page_attrs->count("title")) {
                title = page_attrs->at("title");
            }
            sections.push_back({{"page", row.page},
                                {"name", env_.translate(title)},
                                {"settings", nlohmann::json::array()}});
        }
        nlohmann::json setting = {{"key", row.key},
                                  {"label", env_.translate(s->label)},
                                  {"description", env_.translate(s->description)},
                                  {"kind", kind_name(row.kind)},
                                  {"value", row.kind == SettingKind::Toggle
                                                ? nlohmann::json(row.get() != 0)
                                                : nlohmann::json(row.get())}};
        if (row.kind == SettingKind::Range) {
            setting["min"] = s->min;
            setting["max"] = s->max;
            setting["step"] = s->step;
            setting["unit"] = row.unit ? row.unit : "";
        } else if (row.kind == SettingKind::Choice) {
            nlohmann::json options = nlohmann::json::array();
            for (const auto& [value, label] : s->options) {
                options.push_back({{"value", value}, {"label", env_.translate(label)}});
            }
            setting["options"] = std::move(options);
        }
        sections.back()["settings"].push_back(std::move(setting));
    }
    for (auto& group : groups) {
        for (auto& section : group["sections"]) {
            section.erase("page");
        }
    }
    return json_reply(200, {{"groups", std::move(groups)}, {"can_revert", can_revert()}});
}

SetupReply SettingsEndpoint::apply(const std::string& body) {
    // Ordered, so the values are set in the order the browser sent them.
    const nlohmann::ordered_json j = nlohmann::ordered_json::parse(body, nullptr, false);
    const auto found = j.is_object() ? j.find("values") : j.end();
    const nlohmann::ordered_json* values =
        found != j.end() && found->is_object() ? &*found : nullptr;
    if (!values) {
        return json_reply(400, {{"error", "body needs a values object"}});
    }
    if (values->size() > kMaxSettingValues) {
        return json_reply(
            400, {{"error", "at most " + std::to_string(kMaxSettingValues) + " values at once"}});
    }
    // Every value checked before any setter runs: all or nothing.
    std::vector<std::pair<const WebSetting*, int>> checked;
    for (const auto& [key, value] : values->items()) {
        const WebSetting* row = find(key);
        if (!row) {
            return json_reply(400, {{"error", "not a web setting"}, {"key", shown_key(key)}});
        }
        auto bad = [&key](const char* why) {
            return json_reply(400, {{"error", why}, {"key", key}});
        };
        int v = 0;
        if (row->kind == SettingKind::Toggle) {
            if (!value.is_boolean()) {
                return bad("needs true or false");
            }
            v = value.get<bool>() ? 1 : 0;
        } else {
            if (!value.is_number_integer()) {
                return bad("needs an integer");
            }
            const auto s = shown(*row);
            if (!s) {
                return json_reply(503, {{"reason", "setting unavailable"}, {"key", key}});
            }
            const long long raw = value.get<long long>();
            if (row->kind == SettingKind::Range) {
                if (raw < s->min || raw > s->max || (raw - s->min) % s->step != 0) {
                    return bad("out of range");
                }
                v = static_cast<int>(raw);
            } else {
                const auto it = std::find_if(s->options.begin(), s->options.end(),
                                             [raw](const auto& o) { return o.first == raw; });
                if (it == s->options.end()) {
                    return bad("not one of the options");
                }
                v = it->first;
            }
        }
        checked.emplace_back(row, v);
    }
    std::vector<std::pair<const WebSetting*, int>> before;
    before.reserve(checked.size());
    for (const auto& [row, v] : checked) {
        before.emplace_back(row, row->get());
    }
    SetupReply reply = set_values(checked);
    revert_ = std::move(before);
    spdlog::info("[WebSetup] {} setting(s) changed from the browser", checked.size());
    return reply;
}

SetupReply SettingsEndpoint::revert() {
    if (revert_.empty()) {
        return json_reply(404, {{"reason", "nothing_to_revert"}});
    }
    // Back in reverse order, so a key sent twice ends at what it was before both.
    std::vector<std::pair<const WebSetting*, int>> back(revert_.rbegin(), revert_.rend());
    revert_.clear();
    spdlog::info("[WebSetup] {} setting(s) reverted from the browser", back.size());
    return set_values(back);
}

SetupReply
SettingsEndpoint::set_values(const std::vector<std::pair<const WebSetting*, int>>& values) {
    for (const auto& [row, v] : values) {
        row->set(v);
    }
    nlohmann::json out = nlohmann::json::object();
    for (const auto& [row, v] : values) {
        (void)v;
        const int now = row->get();
        out[row->key] =
            row->kind == SettingKind::Toggle ? nlohmann::json(now != 0) : nlohmann::json(now);
    }
    return json_reply(200, {{"values", std::move(out)}});
}

} // namespace helix::web_setup
