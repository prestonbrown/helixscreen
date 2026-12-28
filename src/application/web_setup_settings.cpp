// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_settings.h"

#include "ui_settings_appearance.h"
#include "ui_settings_display.h"
#include "ui_settings_hardware.h"
#include "ui_settings_macro_buttons.h"
#include "ui_settings_print_cost.h"
#include "ui_settings_printing.h"
#include "ui_settings_sound.h"
#include "ui_settings_touch.h"
#include "ui_settings_updates.h"

#include "alsa_device_enum.h"
#include "audio_settings_manager.h"
#include "config.h"
#include "core/data_root_resolver.h"
#include "core/text_io.h"
#include "display_settings_manager.h"
#include "helix-xml/src/libs/expat/expat.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_expr.h"
#include "input_settings_manager.h"
#include "json_utils.h"
#include "settings_manager.h"
#include "system_settings_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>

#include "hv/json.hpp"

namespace helix::web_setup {

namespace {

// The C++ half: what each row's callback runs, and what stays off the browser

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

/// Puts back dim and sleep seconds, dim first: a dim above sleep raises sleep.
void restore_timeouts(int dim_sec, int sleep_sec) {
    if (display().get_display_dim_sec() != dim_sec) {
        display().set_display_dim_sec(dim_sec);
    }
    if (display().get_display_sleep_sec() != sleep_sec) {
        display().set_display_sleep_sec(sleep_sec);
    }
}

/// A dim change can raise sleep to match, so both are saved, in raw seconds: the row's
/// presets cannot show a hand-set value such as 900.
Restore save_timeouts() {
    const int dim = display().get_display_dim_sec();
    const int sleep = display().get_display_sleep_sec();
    return [dim, sleep] {
        restore_timeouts(dim, sleep);
        return true;
    };
}

Restore save_sleep() {
    const int sleep = display().get_display_sleep_sec();
    return [sleep] {
        if (display().get_display_sleep_sec() != sleep) {
            display().set_display_sleep_sec(sleep);
        }
        return true;
    };
}

/// The saver by its type, not its place in a list that changes with the stored saver,
/// and the dim and sleep seconds turning a saver on can seed.
Restore save_screensaver() {
#if HELIX_ENABLE_SCREENSAVER
    const int type = display().get_screensaver_type();
    const int dim = display().get_display_dim_sec();
    const int sleep = display().get_display_sleep_sec();
    return [type, dim, sleep] {
        if (display().get_screensaver_type() != type) {
            display().set_screensaver_type(type);
        }
        restore_timeouts(dim, sleep);
        settings::publish_screensaver_choices();
        return true;
    };
#else
    return nullptr;
#endif
}

Restore save_sound_theme() {
    const std::string name = audio().get_sound_theme();
    return
        [name] { return audio().get_sound_theme() == name || settings::apply_sound_theme(name); };
}

Restore save_audio_device() {
    const std::string pcm = helix::audio::resolve_alsa_device();
    return [pcm] {
        return helix::audio::resolve_alsa_device() == pcm || settings::apply_audio_device(pcm);
    };
}

/// Printing > Print Cost: each field's keypad bounds and its confirm.
double cost_price(const char* material) {
    return SettingsManager::instance().get_cost_price_per_kg(material);
}
const NumberAction kCostPriceDefault{0.0,
                                     settings::kMaxPricePerKg,
                                     settings::kPriceDecimals,
                                     "/ kg",
                                     [](double v) { settings::apply_cost_price("", v); },
                                     [] { return cost_price(""); }};
const NumberAction kCostPricePLA{0.0,
                                 settings::kMaxPricePerKg,
                                 settings::kPriceDecimals,
                                 "/ kg",
                                 [](double v) { settings::apply_cost_price("PLA", v); },
                                 [] { return cost_price("PLA"); }};
const NumberAction kCostPricePETG{0.0,
                                  settings::kMaxPricePerKg,
                                  settings::kPriceDecimals,
                                  "/ kg",
                                  [](double v) { settings::apply_cost_price("PETG", v); },
                                  [] { return cost_price("PETG"); }};
const NumberAction kCostPriceABS{0.0,
                                 settings::kMaxPricePerKg,
                                 settings::kPriceDecimals,
                                 "/ kg",
                                 [](double v) { settings::apply_cost_price("ABS", v); },
                                 [] { return cost_price("ABS"); }};
const NumberAction kCostPriceASA{0.0,
                                 settings::kMaxPricePerKg,
                                 settings::kPriceDecimals,
                                 "/ kg",
                                 [](double v) { settings::apply_cost_price("ASA", v); },
                                 [] { return cost_price("ASA"); }};
const NumberAction kCostPriceTPU{0.0,
                                 settings::kMaxPricePerKg,
                                 settings::kPriceDecimals,
                                 "/ kg",
                                 [](double v) { settings::apply_cost_price("TPU", v); },
                                 [] { return cost_price("TPU"); }};
const NumberAction kCostPricePA{0.0,
                                settings::kMaxPricePerKg,
                                settings::kPriceDecimals,
                                "/ kg",
                                [](double v) { settings::apply_cost_price("PA", v); },
                                [] { return cost_price("PA"); }};
const NumberAction kCostPricePC{0.0,
                                settings::kMaxPricePerKg,
                                settings::kPriceDecimals,
                                "/ kg",
                                [](double v) { settings::apply_cost_price("PC", v); },
                                [] { return cost_price("PC"); }};
const NumberAction kCostWatts{0.0,
                              settings::kMaxWatts,
                              settings::kWattsDecimals,
                              "W",
                              [](double v) { settings::apply_cost_watts(v); },
                              [] { return SettingsManager::instance().get_cost_watts(); }};
const NumberAction kCostKwh{0.0,
                            settings::kMaxPricePerKwh,
                            settings::kKwhDecimals,
                            "",
                            [](double v) { settings::apply_cost_kwh(v); },
                            [] { return SettingsManager::instance().get_cost_price_per_kwh(); }};

/// Each `set` is what that row's XML callback runs, with the callback's own value.
const std::vector<SettingAction> kActions = {
    // Display
    {"row_brightness", "/brightness", [](int v) { display().set_brightness(v); }, nullptr},
    {"row_display_dim", "/display/dim_sec", [](int i) { settings::apply_display_dim_index(i); },
     [] { return settings::display_dim_index(); }, save_timeouts},
    {"row_screensaver_after", "/display/dim_sec",
     [](int i) { settings::apply_display_dim_index(i); },
     [] { return settings::display_dim_index(); }, save_timeouts},
    {"row_screensaver", "/display/screensaver_type",
     [](int i) { settings::apply_screensaver_pick(nullptr, i); }, nullptr, save_screensaver},
    {"row_display_sleep", "/display/sleep_sec",
     [](int i) { settings::apply_display_sleep_index(i); },
     [] { return settings::display_sleep_index(); }, save_sleep},
    {"row_screensaver_clock_face", "/display/screensaver_clock_face",
     [](int v) { display().set_screensaver_clock_face(v); }, nullptr},
    {"row_screensaver_print_progress", "/display/screensaver_print_progress",
     [](int v) { display().set_screensaver_print_progress(v != 0); }, nullptr},
    {"row_sleep_while_printing", "/display/sleep_while_printing",
     [](int v) { display().set_sleep_while_printing(v != 0); }, nullptr},
    {"row_chamber_light_sleep", "/display/chamber_light_sleep",
     [](int v) { display().set_chamber_light_sleep(v != 0); }, nullptr},
    {"row_chamber_light_sleep_delay", "/display/chamber_light_sleep_delay",
     [](int v) { display().set_chamber_light_sleep_delay_index(v); }, nullptr},
    // Appearance
    {"row_dark_mode", "/dark_mode", [](int v) { settings::apply_dark_mode(v != 0); }, nullptr},
    {"row_glass_effects", "/display/glass_effects",
     [](int v) { display().set_glass_effects(v != 0); }, nullptr},
    {"row_animations", "/display/animations_enabled",
     [](int v) { display().set_animations_enabled(v != 0); }, nullptr},
    {"row_widget_labels", "/appearance/show_widget_labels",
     [](int v) { printer().set_show_widget_labels(v != 0); }, nullptr},
    {"row_speed_flow_units", "/display/speed_flow_physical_units",
     [](int v) { display().set_speed_flow_physical_units(v != 0); }, nullptr},
    {"row_temp_unit", "/display/temp_unit",
     [](int i) { display().set_temp_unit(static_cast<units::TempUnit>(i)); }, nullptr},
    {"row_toolhead_style", "appearance/toolhead_style",
     [](int i) { printer().set_toolhead_style_by_index(i); }, nullptr},
    {"row_tool_number_style", "appearance/tool_number_style",
     [](int i) {
         printer().set_tool_number_style_setting(static_cast<ui::ToolNumberStyleSetting>(i));
     },
     nullptr},
    {"row_gcode_mode", "/display/gcode_render_mode",
     [](int i) { display().set_gcode_render_mode_by_index(i); }, nullptr},
    {"row_bed_mesh_mode", "/display/bed_mesh_render_mode",
     [](int i) { display().set_bed_mesh_render_mode(i); }, nullptr},
    // Touch & Input
    {"row_debug_touches", "/input/debug_touches", [](int v) { input().set_debug_touches(v != 0); },
     nullptr},
    {"row_scroll_limit", "/input/scroll_limit", [](int v) { input().set_scroll_limit(v); },
     nullptr},
    {"row_long_press_time", "/input/long_press_time", [](int v) { input().set_long_press_time(v); },
     nullptr},
    {"row_home_edit_mode", "/input/home_edit_mode_enabled",
     [](int v) { input().set_home_edit_mode_enabled(v != 0); }, nullptr},
    {"row_keypad_layout", "/input/keypad_layout",
     [](int i) { input().set_keypad_layout(static_cast<KeypadLayout>(i)); }, nullptr},
    {"row_system_keyboard", "/display/use_system_keyboard",
     [](int v) { display().set_use_system_keyboard(v != 0); }, nullptr},
    {"row_screen_orientation", "/display/screen_orientation",
     [](int i) { display().set_screen_orientation(i); }, nullptr},
    {"row_hide_keyboard_with_hardware", "/display/hide_keyboard_with_hardware",
     [](int v) { display().set_hide_keyboard_with_hardware(v != 0); }, nullptr},
    {"row_keep_navbar", "/display/keep_navbar_visible",
     [](int v) { display().set_keep_navbar_visible(v != 0); }, nullptr},
    {"row_page_scroll_buttons", "/display/page_scroll_buttons",
     [](int v) { settings::apply_page_scroll_buttons(v != 0); }, nullptr},
    // Sound
    {"row_sounds", "/sounds_enabled", [](int v) { settings::apply_sounds_enabled(v != 0); },
     nullptr},
    {"row_volume", "/sounds/volume", [](int v) { settings::commit_volume(v); }, nullptr},
    {"row_sound_theme", "/sound_theme", [](int i) { settings::apply_sound_theme_index(i); },
     nullptr, save_sound_theme},
    {"row_audio_device", "/sounds/device", [](int i) { settings::apply_audio_device_index(i); },
     nullptr, save_audio_device},
    {"row_ui_sounds", "/ui_sounds_enabled", [](int v) { audio().set_ui_sounds_enabled(v != 0); },
     nullptr},
    // Printing
    {"row_enclosure_style", "enclosure_style",
     [](int i) { printer().set_enclosure_style(static_cast<bed_drying::EnclosureStyle>(i)); },
     nullptr},
    {"row_build_plate", "build_plate",
     [](int i) { printer().set_build_plate(static_cast<build_plate::Plate>(i)); }, nullptr},
    {"row_warn_other_printer_files", "fit/warn_other_printer",
     [](int v) { printer().set_warn_other_printer_files(v != 0); }, nullptr},
    {"row_filament_auto_cooldown", "filament/auto_cooldown",
     [](int v) { settings::apply_filament_auto_cooldown(v != 0); }, nullptr},
    {"row_filament_auto_open_editor", "filament/auto_open_editor",
     [](int v) { printer().set_filament_auto_open_editor(v != 0); }, nullptr},
    {"row_ams_ask_same_spool", "ams/ask_same_spool",
     [](int v) { printer().set_ams_ask_same_spool(v != 0); }, nullptr},
    {"row_material_presets_heat_bed_and_chamber", "filament/presets_heat_bed_and_chamber",
     [](int v) { printer().set_material_presets_heat_bed_and_chamber(v != 0); }, nullptr},
    {"row_number_lanes_from_zero", "ams/number_lanes_from_zero",
     [](int v) { printer().set_number_lanes_from_zero(v != 0); }, nullptr},
    {"row_nozzle_offset_cal", "/standard_macros/nozzle_offset_cal",
     [](int i) { settings::apply_standard_macro_pick(StandardMacroSlot::NozzleOffsetCal, i); },
     nullptr, [] { return settings::save_standard_macro(StandardMacroSlot::NozzleOffsetCal); }},
    // Printing > Macro Buttons
    {"row_quick_button_1", "/standard_macros/quick_button_1",
     [](int i) { settings::apply_quick_button_pick(0, i); }, nullptr,
     [] { return settings::save_quick_button(0); }},
    {"row_quick_button_2", "/standard_macros/quick_button_2",
     [](int i) { settings::apply_quick_button_pick(1, i); }, nullptr,
     [] { return settings::save_quick_button(1); }},
    {"row_quick_button_3", "/standard_macros/quick_button_3",
     [](int i) { settings::apply_quick_button_pick(2, i); }, nullptr,
     [] { return settings::save_quick_button(2); }},
    {"row_quick_button_4", "/standard_macros/quick_button_4",
     [](int i) { settings::apply_quick_button_pick(3, i); }, nullptr,
     [] { return settings::save_quick_button(3); }},
    {"row_paused_macro_1", "macros/paused_menu_1",
     [](int i) { settings::apply_paused_macro_pick(0, i); }, nullptr,
     [] { return settings::save_paused_macro(0); }},
    {"row_paused_macro_2", "macros/paused_menu_2",
     [](int i) { settings::apply_paused_macro_pick(1, i); }, nullptr,
     [] { return settings::save_paused_macro(1); }},
    {"row_load_filament", "/standard_macros/load_filament",
     [](int i) { settings::apply_standard_macro_pick(StandardMacroSlot::LoadFilament, i); },
     nullptr, [] { return settings::save_standard_macro(StandardMacroSlot::LoadFilament); }},
    {"row_unload_filament", "/standard_macros/unload_filament",
     [](int i) { settings::apply_standard_macro_pick(StandardMacroSlot::UnloadFilament, i); },
     nullptr, [] { return settings::save_standard_macro(StandardMacroSlot::UnloadFilament); }},
    {"row_purge", "/standard_macros/purge",
     [](int i) { settings::apply_standard_macro_pick(StandardMacroSlot::Purge, i); }, nullptr,
     [] { return settings::save_standard_macro(StandardMacroSlot::Purge); }},
    {"row_pause", "/standard_macros/pause",
     [](int i) { settings::apply_standard_macro_pick(StandardMacroSlot::Pause, i); }, nullptr,
     [] { return settings::save_standard_macro(StandardMacroSlot::Pause); }},
    {"row_resume", "/standard_macros/resume",
     [](int i) { settings::apply_standard_macro_pick(StandardMacroSlot::Resume, i); }, nullptr,
     [] { return settings::save_standard_macro(StandardMacroSlot::Resume); }},
    {"row_cancel", "/standard_macros/cancel",
     [](int i) { settings::apply_standard_macro_pick(StandardMacroSlot::Cancel, i); }, nullptr,
     [] { return settings::save_standard_macro(StandardMacroSlot::Cancel); }},
    {"row_bed_mesh", "/standard_macros/bed_mesh",
     [](int i) { settings::apply_standard_macro_pick(StandardMacroSlot::BedMesh, i); }, nullptr,
     [] { return settings::save_standard_macro(StandardMacroSlot::BedMesh); }},
    {"row_bed_level", "/standard_macros/bed_level",
     [](int i) { settings::apply_standard_macro_pick(StandardMacroSlot::BedLevel, i); }, nullptr,
     [] { return settings::save_standard_macro(StandardMacroSlot::BedLevel); }},
    {"row_clean_nozzle", "/standard_macros/clean_nozzle",
     [](int i) { settings::apply_standard_macro_pick(StandardMacroSlot::CleanNozzle, i); }, nullptr,
     [] { return settings::save_standard_macro(StandardMacroSlot::CleanNozzle); }},
    {"row_heat_soak", "/standard_macros/heat_soak",
     [](int i) { settings::apply_standard_macro_pick(StandardMacroSlot::HeatSoak, i); }, nullptr,
     [] { return settings::save_standard_macro(StandardMacroSlot::HeatSoak); }},
    {"row_park_toolhead", "/standard_macros/park_toolhead",
     [](int i) { settings::apply_standard_macro_pick(StandardMacroSlot::ParkToolhead, i); },
     nullptr, [] { return settings::save_standard_macro(StandardMacroSlot::ParkToolhead); }},
    // Printing > Print Cost
    {"row_cost_currency", "/print_cost/currency", nullptr, nullptr, nullptr, nullptr,
     [](const std::string& code) { settings::apply_cost_currency(code); },
     [] { return SettingsManager::instance().get_cost_currency(); }},
    {"row_cost_price_default", "/print_cost/price_per_kg/default", nullptr, nullptr, nullptr,
     &kCostPriceDefault},
    {"row_cost_price_PLA", "/print_cost/price_per_kg/PLA", nullptr, nullptr, nullptr,
     &kCostPricePLA},
    {"row_cost_price_PETG", "/print_cost/price_per_kg/PETG", nullptr, nullptr, nullptr,
     &kCostPricePETG},
    {"row_cost_price_ABS", "/print_cost/price_per_kg/ABS", nullptr, nullptr, nullptr,
     &kCostPriceABS},
    {"row_cost_price_ASA", "/print_cost/price_per_kg/ASA", nullptr, nullptr, nullptr,
     &kCostPriceASA},
    {"row_cost_price_TPU", "/print_cost/price_per_kg/TPU", nullptr, nullptr, nullptr,
     &kCostPriceTPU},
    {"row_cost_price_PA", "/print_cost/price_per_kg/PA", nullptr, nullptr, nullptr, &kCostPricePA},
    {"row_cost_price_PC", "/print_cost/price_per_kg/PC", nullptr, nullptr, nullptr, &kCostPricePC},
    {"row_cost_watts", "print_cost_watts", nullptr, nullptr, nullptr, &kCostWatts},
    {"row_cost_kwh", "/print_cost/price_per_kwh", nullptr, nullptr, nullptr, &kCostKwh},
    // Devices
    {"row_chamber_light_fitted", "capabilities/chamber_light",
     [](int v) { settings::set_chamber_light_fitted(v != 0); }, nullptr},
    // Language & Time
    {"row_language", "/language", [](int i) { system_settings().set_language_by_index(i); },
     nullptr},
    {"row_timezone", "/display/timezone", [](int i) { display().set_timezone_by_index(i); },
     nullptr},
    {"row_time_format", "/display/time_format",
     [](int i) { display().set_time_format(static_cast<TimeFormat>(i)); }, nullptr},
    {"row_date_format", "/display/date_format",
     [](int i) { display().set_date_format(static_cast<DateFormat>(i)); }, nullptr},
    // System
    {"row_log_level", "/log_level", [](int i) { system_settings().set_log_level_by_index(i); },
     nullptr},
    // Updates
    {"row_auto_update_mode", "/update/auto_mode",
     [](int i) { settings::apply_auto_update_mode(i); }, nullptr},
    {"row_auto_update_mode_overnight", "/update/auto_mode",
     [](int i) { settings::apply_auto_update_mode(i); }, nullptr},
};

constexpr const char* kRestart = "needs a restart: the screen asks to restart after it";
constexpr const char* kSafety = "safety setting: never changed from a browser";
constexpr const char* kPluginFeature =
    "a HelixPrint plugin feature, switched through the plugin and its install state (phase 3)";

const std::vector<ExcludedRow> kExcluded = {
    {"settings_safety_overlay", kSafety},
    {"settings_screen_sharing_overlay",
     "decides who reaches the screen and this page (sharing, control, pairing): only on the "
     "screen itself"},
    {"row_display_rotation", kRestart},
    {"row_ui_scale", kRestart},
    {"row_scroll_guard", kRestart},
    {"row_allow_cold_extrude", kSafety},
    {"row_tool_change_confirm", kSafety},
    {"plugin_feature_row_plr", kPluginFeature},
    {"plugin_feature_row_print_hooks", kPluginFeature},
    {"plugin_feature_row_photos", kPluginFeature},
    {"plugin_feature_row_pa_gauge", kPluginFeature},
    {"plugin_feature_row_lane_pa", kPluginFeature},
    {"greyed_row", "the greyed stand-in of a plugin feature switch: it changes nothing"},
    {"row_telemetry", "consent: telemetry is opted into on the device, beside what it sends"},
    {"row_update_channel",
     "picks which builds this printer installs; with Install overnight a browser could put a "
     "Dev build on an unattended printer"},
};

const std::vector<HubPage> kHubPages = {
    {"row_display", "settings_display_overlay"},
    {"row_appearance", "settings_appearance_overlay"},
    {"row_touch_input", "settings_touch_overlay"},
    {"row_sound", "settings_sound_overlay"},
    {"row_printer", ""}, // the printer manager
    {"row_printing", "settings_printing_overlay"},
    {"row_devices", "settings_hardware_overlay"},
    {"row_safety", "settings_safety_overlay"},
    {"row_connection", "settings_connection_overlay"},
    {"row_language_time", "settings_language_time_overlay"},
    {"row_system", "settings_system_overlay"},
    {"row_updates", "settings_updates_overlay"},
    {"row_plugins", ""}, // the plugins list
    {"row_help", "settings_help_overlay"},
};

/// Pages a row on a hub page opens whose rows are settings too, scanned after their parent.
const std::vector<SubPage> kSubPages = {
    {"settings_printing_overlay", "row_print_cost", "print_cost_overlay"},
    {"settings_printing_overlay", "row_macro_buttons", "macro_buttons_overlay"},
};

constexpr const char* kHub = "settings_panel";

// The XML half: a page parsed into a small tree with expat

struct Node {
    std::string tag;
    std::map<std::string, std::string> attrs;
    int parent = -1;
    std::vector<int> children;
};

struct Tree {
    std::vector<Node> nodes;
    std::vector<int> stack;
};

void on_start(void* user, const char* tag, const char** atts) {
    auto* tree = static_cast<Tree*>(user);
    Node n;
    n.tag = tag;
    n.parent = tree->stack.empty() ? -1 : tree->stack.back();
    for (size_t i = 0; atts[i] && atts[i + 1]; i += 2) {
        n.attrs[atts[i]] = atts[i + 1];
    }
    const int id = static_cast<int>(tree->nodes.size());
    if (n.parent >= 0) {
        tree->nodes[static_cast<size_t>(n.parent)].children.push_back(id);
    }
    tree->nodes.push_back(std::move(n));
    tree->stack.push_back(id);
}

void on_end(void* user, const char*) {
    auto* tree = static_cast<Tree*>(user);
    if (!tree->stack.empty()) {
        tree->stack.pop_back();
    }
}

std::optional<Tree> parse_tree(const std::string& xml) {
    Tree tree;
    std::unique_ptr<XML_ParserStruct, decltype(&XML_ParserFree)> parser(XML_ParserCreate(nullptr),
                                                                        &XML_ParserFree);
    if (!parser) {
        return std::nullopt;
    }
    XML_SetUserData(parser.get(), &tree);
    XML_SetElementHandler(parser.get(), on_start, on_end);
    if (XML_Parse(parser.get(), xml.data(), static_cast<int>(xml.size()), 1) == XML_STATUS_ERROR) {
        return std::nullopt;
    }
    return tree;
}

std::string xml_attr(const Node& n, const char* key) {
    const auto it = n.attrs.find(key);
    return it == n.attrs.end() ? std::string() : it->second;
}

/// The row kinds the settings pages use, by the component a row is or extends.
std::optional<SettingKind> kind_of(const std::string& tag) {
    if (tag == "setting_toggle_row") {
        return SettingKind::Toggle;
    }
    if (tag == "setting_slider_row") {
        return SettingKind::Range;
    }
    if (tag == "setting_dropdown_row") {
        return SettingKind::Choice;
    }
    if (tag == "setting_value_row") {
        return SettingKind::Number;
    }
    return std::nullopt;
}

std::string resolve(const std::string& value, const std::map<std::string, std::string>& instance,
                    const std::map<std::string, std::string>& defaults);

/// The hide conditions a node's own children bind on it, as lv_xml_expr text, with the
/// `$prop`s of the component instance it sits in resolved from @p props.
std::vector<std::string> hide_conditions(const Tree& tree, const Node& n,
                                         const std::map<std::string, std::string>& props) {
    auto attr = [&props](const Node& b, const char* k) {
        return resolve(xml_attr(b, k), props, {});
    };
    std::vector<std::string> out;
    bool bound = false;
    for (int c : n.children) {
        const Node& b = tree.nodes[static_cast<size_t>(c)];
        if (b.tag.rfind("bind_flag_if", 0) != 0 || attr(b, "flag") != "hidden") {
            continue;
        }
        std::string expr;
        if (b.tag == "bind_flag_if") {
            expr = attr(b, "cond");
        } else {
            static const std::map<std::string, const char*> kOps = {
                {"bind_flag_if_eq", "eq"}, {"bind_flag_if_not_eq", "ne"},
                {"bind_flag_if_gt", "gt"}, {"bind_flag_if_ge", "ge"},
                {"bind_flag_if_lt", "lt"}, {"bind_flag_if_le", "le"}};
            const auto op = kOps.find(b.tag);
            if (op == kOps.end()) {
                continue;
            }
            expr = attr(b, "subject") + " " + op->second + " " + attr(b, "ref_value");
        }
        if (expr.empty()) {
            continue;
        }
        bound = true;
        // The engine reads "true" and "1" as inverted.
        const std::string invert = attr(b, "invert");
        const bool inverted = invert == "true" || invert == "1";
        out.push_back(inverted ? "not (" + expr + ")" : "(" + expr + ")");
    }
    // A static hidden with no binding to show it is hidden for good.
    if (!bound && resolve(xml_attr(n, "hidden"), props, {}) == "true") {
        out.push_back("1");
    }
    return out;
}

/// A component file: its view and its props' defaults. `kind` is set when the view
/// itself extends a setting row; otherwise its subtree may hold rows.
struct Component {
    Tree tree;
    int view = -1;
    std::optional<SettingKind> kind;
    std::map<std::string, std::string> defaults;
};

/// How deep components may nest inside a page before the scan stops looking.
constexpr int kMaxComponentDepth = 4;

std::string resolve(const std::string& value, const std::map<std::string, std::string>& instance,
                    const std::map<std::string, std::string>& defaults) {
    // "${prop}" inside a longer value composes; a whole "$prop" is the prop.
    if (value.find("${") != std::string::npos) {
        std::string out;
        size_t at = 0;
        while (at < value.size()) {
            const size_t open = value.find("${", at);
            const size_t close = open == std::string::npos ? open : value.find('}', open);
            if (close == std::string::npos) {
                out += value.substr(at);
                break;
            }
            out += value.substr(at, open - at);
            out += resolve("$" + value.substr(open + 2, close - open - 2), instance, defaults);
            at = close + 1;
        }
        return out;
    }
    if (value.empty() || value[0] != '$') {
        return value;
    }
    const std::string prop = value.substr(1);
    if (const auto it = instance.find(prop); it != instance.end()) {
        return it->second;
    }
    const auto it = defaults.find(prop);
    return it == defaults.end() ? std::string() : it->second;
}

/// A control a setting could be made of that is not one of the three setting rows.
bool is_other_control(const std::string& tag) {
    static const std::set<std::string> kTags = {"setting_state_row", "lv_switch",   "lv_slider",
                                                "lv_dropdown",       "lv_checkbox", "lv_roller",
                                                "lv_textarea"};
    return kTags.count(tag) != 0;
}

/// Engine elements and bindings are never a component file; anything else may be.
bool might_be_component(const std::string& tag) {
    for (const char* prefix : {"lv_", "bind_", "style", "event_cb", "setting_", "overlay_"}) {
        if (tag.rfind(prefix, 0) == 0) {
            return false;
        }
    }
    return tag.find('_') != std::string::npos;
}

void fill_row(XmlSettingRow& row, SettingKind kind,
              const std::function<std::string(const char*)>& get) {
    row.kind = kind;
    row.label = get("label");
    row.description = get("description");
    row.min = get("min");
    row.max = get("max");
    row.value_format = get("value_format");
    row.options = get("options_tag");
    if (row.options.empty()) {
        row.options = get("options");
    }
    row.options_subject = get("bind_options");
    row.subject = kind == SettingKind::Toggle ? get("subject")
                  : kind == SettingKind::Range || kind == SettingKind::Number
                      ? get("value_subject")
                      : get("bind_selected");
    // A disabled row cannot be changed on the screen, so the browser is not offered it.
    if (const std::string disabled = get("disabled"); !disabled.empty()) {
        const std::string ref = get("disabled_ref_value");
        row.hidden_when.push_back("(" + disabled + " eq " + (ref.empty() ? "1" : ref) + ")");
    }
}

} // namespace

const std::vector<HubPage>& hub_pages() {
    return kHubPages;
}

const std::vector<SubPage>& sub_pages() {
    return kSubPages;
}

const std::vector<SettingAction>& setting_actions() {
    return kActions;
}

const std::vector<ExcludedRow>& excluded_rows() {
    return kExcluded;
}

namespace {

/// The rows of the hub's pages and their sub-pages, or with @p only_page, of that one page
/// alone (its view's title as the section, no group).
std::vector<XmlSettingRow>
scan_rows(const std::function<std::optional<std::string>(const std::string& stem)>& read,
          std::vector<std::string>* other_controls, const std::string* only_page) {
    std::vector<XmlSettingRow> rows;
    std::map<std::string, std::optional<Component>> components;
    auto component = [&](const std::string& tag) -> const Component* {
        auto it = components.find(tag);
        if (it == components.end()) {
            std::optional<Component> found;
            if (const auto xml = read(tag)) {
                if (auto tree = parse_tree(*xml)) {
                    Component c{std::move(*tree), -1, std::nullopt, {}};
                    for (size_t i = 0; i < c.tree.nodes.size(); ++i) {
                        const Node& n = c.tree.nodes[i];
                        if (n.tag == "prop") {
                            c.defaults[xml_attr(n, "name")] = xml_attr(n, "default");
                        } else if (n.tag == "view" && c.view < 0) {
                            c.view = static_cast<int>(i);
                        }
                    }
                    if (c.view >= 0) {
                        c.kind =
                            kind_of(xml_attr(c.tree.nodes[static_cast<size_t>(c.view)], "extends"));
                        found = std::move(c);
                    }
                }
            }
            it = components.emplace(tag, std::move(found)).first;
        }
        return it->second ? &*it->second : nullptr;
    };

    // Every row under @p root of @p tree, with @p outer the hide conditions of what
    // holds @p tree (the page and component instances around it) and @p props the
    // values a component's $props resolve to.
    std::function<void(const Tree&, int, const std::vector<std::string>&,
                       const std::map<std::string, std::string>&, int, const XmlSettingRow&)>
        scan = [&](const Tree& tree, int root, const std::vector<std::string>& outer,
                   const std::map<std::string, std::string>& props, int depth,
                   const XmlSettingRow& place) {
            auto value = [&props](const Node& n, const char* k) {
                return resolve(xml_attr(n, k), props, {});
            };
            // The conditions on @p i and every node up to @p root, then @p outer.
            auto conditions = [&](int i) {
                std::vector<std::string> out;
                for (int p = i; p >= 0; p = tree.nodes[static_cast<size_t>(p)].parent) {
                    for (auto& c :
                         hide_conditions(tree, tree.nodes[static_cast<size_t>(p)], props)) {
                        out.push_back(std::move(c));
                    }
                    if (p == root) {
                        break;
                    }
                }
                out.insert(out.end(), outer.begin(), outer.end());
                return out;
            };
            auto inside = [&](int i) {
                for (int p = i; p >= 0; p = tree.nodes[static_cast<size_t>(p)].parent) {
                    if (p == root) {
                        return true;
                    }
                }
                return false;
            };
            for (size_t i = 0; i < tree.nodes.size(); ++i) {
                const int id = static_cast<int>(i);
                if (!inside(id)) {
                    continue;
                }
                const Node& n = tree.nodes[i];
                if (const auto kind = kind_of(n.tag)) {
                    XmlSettingRow row = place;
                    row.row = value(n, "name");
                    fill_row(row, *kind, [&](const char* k) { return value(n, k); });
                    for (auto& c : conditions(id)) {
                        row.hidden_when.push_back(std::move(c));
                    }
                    rows.push_back(std::move(row));
                    continue;
                }
                if (other_controls && is_other_control(n.tag)) {
                    other_controls->push_back(place.page + "#" + value(n, "name") + " (" + n.tag +
                                              ")");
                    continue;
                }
                const Component* c =
                    id != root && might_be_component(n.tag) && depth < kMaxComponentDepth
                        ? component(n.tag)
                        : nullptr;
                if (!c) {
                    continue;
                }
                // An instance's attributes are the component's props.
                std::map<std::string, std::string> inner = c->defaults;
                for (const auto& kv : n.attrs) {
                    inner[kv.first] = resolve(kv.second, props, {});
                }
                const Node& view = c->tree.nodes[static_cast<size_t>(c->view)];
                if (c->kind) {
                    XmlSettingRow row = place;
                    row.row = n.attrs.count("name") ? inner["name"] : xml_attr(view, "name");
                    fill_row(row, *c->kind, [&](const char* k) {
                        const auto own = n.attrs.find(k);
                        return own != n.attrs.end() ? resolve(own->second, props, {})
                                                    : resolve(xml_attr(view, k), inner, {});
                    });
                    for (auto& cond : hide_conditions(c->tree, view, inner)) {
                        row.hidden_when.push_back(std::move(cond));
                    }
                    for (auto& cond : conditions(id)) {
                        row.hidden_when.push_back(std::move(cond));
                    }
                    rows.push_back(std::move(row));
                } else {
                    scan(c->tree, c->view, conditions(id), inner, depth + 1, place);
                }
            }
        };

    if (only_page) {
        const auto xml = read(*only_page);
        const auto tree = xml ? parse_tree(*xml) : std::nullopt;
        if (!tree) {
            spdlog::warn("[WebSetup] Page {} unreadable", *only_page);
            return rows;
        }
        for (size_t i = 0; i < tree->nodes.size(); ++i) {
            if (tree->nodes[i].tag == "view") {
                XmlSettingRow place;
                place.page = *only_page;
                place.section = xml_attr(tree->nodes[i], "title");
                scan(*tree, static_cast<int>(i), {}, {}, 0, place);
                break;
            }
        }
        return rows;
    }

    const auto hub_xml = read(kHub);
    const auto hub = hub_xml ? parse_tree(*hub_xml) : std::nullopt;
    if (!hub) {
        spdlog::warn("[WebSetup] Settings hub XML unreadable");
        return rows;
    }
    for (const Node& hub_node : hub->nodes) {
        if (hub_node.tag != "setting_action_row") {
            continue;
        }
        const std::string hub_row = xml_attr(hub_node, "name");
        const auto page_it = std::find_if(kHubPages.begin(), kHubPages.end(),
                                          [&](const HubPage& p) { return hub_row == p.hub_row; });
        if (page_it == kHubPages.end() || page_it->page[0] == '\0') {
            continue;
        }
        // The hub's setting_group around this row, and its header's title.
        std::string group, group_title;
        for (int p = hub_node.parent; p >= 0; p = hub->nodes[static_cast<size_t>(p)].parent) {
            const Node& g = hub->nodes[static_cast<size_t>(p)];
            if (g.tag != "setting_group") {
                continue;
            }
            group = xml_attr(g, "name");
            if (group.rfind("group_", 0) == 0) {
                group = group.substr(6);
            }
            for (int c : g.children) {
                const Node& h = hub->nodes[static_cast<size_t>(c)];
                if (h.tag == "setting_group_header") {
                    group_title = xml_attr(h, "title");
                }
            }
            break;
        }

        const auto page_xml = read(page_it->page);
        const auto page = page_xml ? parse_tree(*page_xml) : std::nullopt;
        if (!page) {
            spdlog::warn("[WebSetup] Settings page {} unreadable", page_it->page);
            continue;
        }
        std::string section;
        for (const Node& n : page->nodes) {
            if (n.tag == "view") {
                section = xml_attr(n, "title");
                break;
            }
        }
        XmlSettingRow place;
        place.group = group;
        place.group_title = group_title;
        place.page = page_it->page;
        place.section = section;
        int page_view = -1;
        for (size_t i = 0; i < page->nodes.size() && page_view < 0; ++i) {
            if (page->nodes[i].tag == "view") {
                page_view = static_cast<int>(i);
            }
        }
        // The hub row's own hide conditions, and those of what holds it, apply to its
        // page: a page the hub does not show cannot be reached on the screen.
        std::vector<std::string> hub_hidden;
        for (int p = static_cast<int>(&hub_node - hub->nodes.data()); p >= 0;
             p = hub->nodes[static_cast<size_t>(p)].parent) {
            for (auto& cond : hide_conditions(*hub, hub->nodes[static_cast<size_t>(p)], {})) {
                hub_hidden.push_back(std::move(cond));
            }
        }
        if (page_view < 0) {
            continue;
        }
        scan(*page, page_view, hub_hidden, {}, 0, place);

        // The pages a row here opens, hidden wherever that row is.
        for (const Node& n : page->nodes) {
            if (n.tag != "setting_action_row") {
                continue;
            }
            const std::string opener = xml_attr(n, "name");
            const auto sub =
                std::find_if(kSubPages.begin(), kSubPages.end(), [&](const SubPage& p) {
                    return place.page == p.parent_page && opener == p.action_row;
                });
            if (sub == kSubPages.end()) {
                continue;
            }
            const auto sub_xml = read(sub->page);
            const auto sub_tree = sub_xml ? parse_tree(*sub_xml) : std::nullopt;
            if (!sub_tree) {
                spdlog::warn("[WebSetup] Settings page {} unreadable", sub->page);
                continue;
            }
            std::vector<std::string> sub_hidden = hub_hidden;
            for (int p = static_cast<int>(&n - page->nodes.data()); p >= 0;
                 p = page->nodes[static_cast<size_t>(p)].parent) {
                for (auto& cond : hide_conditions(*page, page->nodes[static_cast<size_t>(p)], {})) {
                    sub_hidden.push_back(std::move(cond));
                }
            }
            XmlSettingRow sub_place = place;
            sub_place.page = sub->page;
            for (size_t i = 0; i < sub_tree->nodes.size(); ++i) {
                if (sub_tree->nodes[i].tag == "view") {
                    sub_place.section = xml_attr(sub_tree->nodes[i], "title");
                    scan(*sub_tree, static_cast<int>(i), sub_hidden, {}, 0, sub_place);
                    break;
                }
            }
        }
    }
    return rows;
}

} // namespace

std::vector<XmlSettingRow>
scan_settings_rows(const std::function<std::optional<std::string>(const std::string& stem)>& read,
                   std::vector<std::string>* other_controls) {
    return scan_rows(read, other_controls, nullptr);
}

std::vector<XmlSettingRow>
scan_page_rows(const std::function<std::optional<std::string>(const std::string& stem)>& read,
               const std::string& page) {
    return scan_rows(read, nullptr, &page);
}

namespace {

/// The name's code points, decoded from UTF-8; nullopt for bytes that are not UTF-8.
std::optional<std::vector<uint32_t>> code_points(const std::string& s) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < s.size();) {
        const auto b = static_cast<unsigned char>(s[i]);
        const size_t len = b < 0x80           ? 1
                           : (b >> 5) == 0x6  ? 2
                           : (b >> 4) == 0xE  ? 3
                           : (b >> 3) == 0x1E ? 4
                                              : 0;
        if (len == 0 || i + len > s.size()) {
            return std::nullopt;
        }
        uint32_t cp = len == 1 ? b : b & (0xFF >> (len + 1));
        for (size_t k = 1; k < len; ++k) {
            const auto c = static_cast<unsigned char>(s[i + k]);
            if ((c >> 6) != 0x2) {
                return std::nullopt;
            }
            cp = (cp << 6) | (c & 0x3F);
        }
        out.push_back(cp);
        i += len;
    }
    return out;
}

/// A name shows as written: no control characters, and no direction marks or overrides,
/// which can make a name read as another.
bool name_char_ok(uint32_t cp) {
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) {
        return false;
    }
    // Direction marks and overrides, and characters that show nothing (zero-width,
    // joiners and invisible operators, BOM, soft hyphen, line and paragraph separators,
    // Hangul fillers, variation selectors, tag characters).
    return !(cp == 0x061C || cp == 0x200E || cp == 0x200F || (cp >= 0x202A && cp <= 0x202E) ||
             (cp >= 0x2066 && cp <= 0x2069) || (cp >= 0x200B && cp <= 0x200D) ||
             (cp >= 0x2060 && cp <= 0x2064) || cp == 0xFEFF || cp == 0x00AD || cp == 0x2028 ||
             cp == 0x2029 || cp == 0x034F || cp == 0x115F || cp == 0x1160 || cp == 0x180E ||
             cp == 0x3164 || cp == 0xFFA0 || (cp >= 0xFE00 && cp <= 0xFE0F) ||
             (cp >= 0xE0000 && cp <= 0xE01EF));
}

/// A character that shows something: not a space of any width.
bool shows_a_mark(uint32_t cp) {
    return !(cp == 0x20 || cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) ||
             cp == 0x202F || cp == 0x205F || cp == 0x3000);
}

} // namespace

std::vector<XmlNode>
xml_nodes(const std::function<std::optional<std::string>(const std::string& stem)>& read,
          const std::string& page, const std::string& tag) {
    std::vector<XmlNode> out;
    const auto xml = read(page);
    const auto tree = xml ? parse_tree(*xml) : std::nullopt;
    if (!tree) {
        return out;
    }
    for (const Node& n : tree->nodes) {
        if (n.tag != tag) {
            continue;
        }
        XmlNode node{n.attrs, {}};
        for (int p = n.parent; p >= 0 && node.group_title.empty();
             p = tree->nodes[static_cast<size_t>(p)].parent) {
            const Node& g = tree->nodes[static_cast<size_t>(p)];
            if (g.tag != "setting_group") {
                continue;
            }
            for (int c : g.children) {
                const Node& h = tree->nodes[static_cast<size_t>(c)];
                if (h.tag == "setting_group_header") {
                    node.group_title = xml_attr(h, "title");
                }
            }
            break;
        }
        out.push_back(std::move(node));
    }
    return out;
}

bool is_display_name(const std::string& name, size_t max_chars) {
    const auto cps = code_points(name);
    return cps && !cps->empty() && cps->size() <= max_chars &&
           std::all_of(cps->begin(), cps->end(), name_char_ok) &&
           std::any_of(cps->begin(), cps->end(), shows_a_mark);
}

std::optional<std::string>
xml_node_text(const std::function<std::optional<std::string>(const std::string& stem)>& read,
              const std::string& page, const std::string& name) {
    const auto xml = read(page);
    const auto tree = xml ? parse_tree(*xml) : std::nullopt;
    if (!tree) {
        return std::nullopt;
    }
    for (size_t i = 0; i < tree->nodes.size(); ++i) {
        if (xml_attr(tree->nodes[i], "name") != name) {
            continue;
        }
        // Document order: the node itself, then what it holds.
        for (size_t j = i; j < tree->nodes.size(); ++j) {
            bool inside = false;
            for (int p = static_cast<int>(j); p >= 0;
                 p = tree->nodes[static_cast<size_t>(p)].parent) {
                if (p == static_cast<int>(i)) {
                    inside = true;
                    break;
                }
            }
            if (!inside) {
                break;
            }
            const std::string text = xml_attr(tree->nodes[j], "text");
            if (!text.empty()) {
                return text;
            }
        }
        return std::nullopt;
    }
    return std::nullopt;
}

// SettingsEndpoint

namespace {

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
    case SettingKind::Number:
        return "number";
    }
    return "toggle";
}

/// The unit a slider's value_format prints after the number ("%d%%" -> "%").
std::string unit_of(const std::string& format) {
    const size_t d = format.find("%d");
    std::string unit = d == std::string::npos ? std::string() : format.substr(d + 2);
    for (size_t p = unit.find("%%"); p != std::string::npos; p = unit.find("%%", p + 1)) {
        unit.erase(p, 1);
    }
    const size_t first = unit.find_first_not_of(' ');
    return first == std::string::npos ? std::string() : unit.substr(first);
}

/// @p v to @p decimals places, as the keypad hands a number back.
double round_to(double v, int decimals) {
    const double scale = std::pow(10.0, decimals);
    return std::round(v * scale) / scale;
}

std::string shown_key(const std::string& key) {
    constexpr size_t kMaxShown = 32;
    return key.size() <= kMaxShown ? key : key.substr(0, kMaxShown) + "...";
}

} // namespace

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

std::vector<SettingsEndpoint::Offered> SettingsEndpoint::offered() {
    if (env_.refresh) {
        env_.refresh();
    }
    std::vector<Offered> out;
    for (XmlSettingRow& row : scan_settings_rows(env_.read_xml)) {
        const bool excluded =
            std::any_of(env_.excluded->begin(), env_.excluded->end(), [&row](const ExcludedRow& e) {
                return row.row == e.name || row.page == e.name;
            });
        if (excluded) {
            continue;
        }
        const auto action =
            std::find_if(env_.actions->begin(), env_.actions->end(),
                         [&row](const SettingAction& a) { return row.row == a.row; });
        if (action == env_.actions->end()) {
            spdlog::warn("[WebSetup] Settings row '{}' has no action and no exclusion", row.row);
            continue;
        }
        // Shown unless a condition evaluates true; one that cannot be evaluated hides,
        // since what it guards cannot be known.
        const bool hidden = std::any_of(
            row.hidden_when.begin(), row.hidden_when.end(), [this, &row](const auto& e) {
                const auto v = env_.evaluate(e);
                if (!v) {
                    spdlog::warn("[WebSetup] Settings row '{}': cannot evaluate '{}'", row.row, e);
                }
                return !v || *v != 0;
            });
        if (hidden) {
            continue;
        }
        Offered o{std::move(row), &*action, {}, 0, 0};
        if (o.xml.kind == SettingKind::Number) {
            if (!o.action->number || !o.action->number->set || !o.action->number->get) {
                spdlog::warn("[WebSetup] Settings row '{}' is a number with no NumberAction",
                             o.xml.row);
                continue;
            }
        } else if (o.xml.kind == SettingKind::Choice) {
            std::string options = o.xml.options;
            if (!o.xml.options_subject.empty()) {
                options = env_.subject_string(o.xml.options_subject).value_or("");
            }
            o.options = split_lines(options);
            if (o.options.empty()) {
                spdlog::warn("[WebSetup] Settings row '{}' has no options", o.xml.row);
                continue;
            }
        } else if (o.xml.kind == SettingKind::Range) {
            const auto min = text_io::parse_int<int>(o.xml.min.empty() ? "0" : o.xml.min);
            const auto max = text_io::parse_int<int>(o.xml.max.empty() ? "100" : o.xml.max);
            if (!min || !max || *min > *max) {
                spdlog::warn("[WebSetup] Settings row '{}' has no usable bounds", o.xml.row);
                continue;
            }
            o.min = *min;
            o.max = *max;
        }
        out.push_back(std::move(o));
    }
    return out;
}

int SettingsEndpoint::read(const Offered& o) const {
    if (o.action->get_option) {
        const auto it = std::find(o.options.begin(), o.options.end(), o.action->get_option());
        return it == o.options.end() ? -1 : static_cast<int>(it - o.options.begin());
    }
    if (o.action->get) {
        return o.action->get();
    }
    return env_.subject_int(o.xml.subject).value_or(0);
}

SetupReply SettingsEndpoint::get_settings() {
    nlohmann::json groups = nlohmann::json::array();
    for (const Offered& o : offered()) {
        if (o.xml.kind == SettingKind::Choice && !o.xml.options_subject.empty()) {
            served_lists_[o.action->key] = o.options;
        }
        if (groups.empty() || groups.back()["id"] != o.xml.group) {
            groups.push_back({{"id", o.xml.group},
                              {"name", env_.translate(o.xml.group_title)},
                              {"sections", nlohmann::json::array()}});
        }
        nlohmann::json& sections = groups.back()["sections"];
        if (sections.empty() || sections.back()["page"] != o.xml.page) {
            sections.push_back({{"page", o.xml.page},
                                {"name", env_.translate(o.xml.section)},
                                {"settings", nlohmann::json::array()}});
        }
        const int value = o.xml.kind == SettingKind::Number ? 0 : read(o);
        nlohmann::json setting = {
            {"key", o.action->key},
            {"label", env_.translate(o.xml.label)},
            {"description", o.xml.description.empty() ? "" : env_.translate(o.xml.description)},
            {"kind", kind_name(o.xml.kind)},
            {"value", o.xml.kind == SettingKind::Toggle ? nlohmann::json(value != 0)
                                                        : nlohmann::json(value)}};
        if (o.xml.kind == SettingKind::Number) {
            const NumberAction& n = *o.action->number;
            setting["value"] = round_to(n.get(), n.decimals);
            setting["min"] = n.min;
            setting["max"] = n.max;
            setting["step"] = std::pow(10.0, -n.decimals);
            setting["unit"] = n.unit;
        } else if (o.xml.kind == SettingKind::Range) {
            setting["min"] = o.min;
            setting["max"] = o.max;
            setting["step"] = 1;
            setting["unit"] = unit_of(o.xml.value_format);
        } else if (o.xml.kind == SettingKind::Choice) {
            nlohmann::json options = nlohmann::json::array();
            // A bound list is display text already (names, translated rows); a static
            // list is English keys, translated as the dropdown's options_tag is.
            const bool keys = o.xml.options_subject.empty();
            for (size_t i = 0; i < o.options.size(); ++i) {
                options.push_back({{"value", static_cast<int>(i)},
                                   {"label", keys ? env_.translate(o.options[i]) : o.options[i]}});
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
    // Nothing to change: the pending revert stays.
    if (values->empty()) {
        return json_reply(200, {{"values", nlohmann::json::object()}});
    }
    const std::vector<Offered> rows = offered();
    // Every value checked before any action runs: all or nothing.
    std::vector<Change> changes;
    std::vector<Change> before;
    for (const auto& item : values->items()) {
        // Named, not structured bindings: a lambda below captures the key, which a
        // structured binding cannot be in C++17.
        const std::string& key = item.key();
        const nlohmann::ordered_json& value = item.value();
        const auto o = std::find_if(rows.begin(), rows.end(),
                                    [&key](const Offered& r) { return key == r.action->key; });
        if (o == rows.end()) {
            return json_reply(400,
                              {{"error", "not a setting offered now"}, {"key", shown_key(key)}});
        }
        auto bad = [&key](const char* why) {
            return json_reply(400, {{"error", why}, {"key", shown_key(key)}});
        };
        int v = 0;
        if (o->xml.kind == SettingKind::Number) {
            const NumberAction& n = *o->action->number;
            const auto read = json_util::read_scalar<double>(nlohmann::json(value));
            if (!read) {
                return bad("needs a number");
            }
            // The action rounds to its decimals, as the keypad's confirm does.
            const double d = *read;
            if (!(d >= n.min && d <= n.max)) {
                return bad("out of range");
            }
            changes.push_back({key, o->action, o->xml.kind, 0, o->xml.subject, {}, d});
            before.push_back({key, o->action, o->xml.kind, 0, o->xml.subject, Restore(), n.get()});
            continue;
        }
        if (o->xml.kind == SettingKind::Toggle) {
            if (!value.is_boolean()) {
                return bad("needs true or false");
            }
            v = value.get<bool>() ? 1 : 0;
        } else {
            if (!value.is_number_integer()) {
                return bad("needs an integer");
            }
            const long long raw = value.get<long long>();
            const long long lo = o->xml.kind == SettingKind::Range ? o->min : 0;
            const long long hi = o->xml.kind == SettingKind::Range
                                     ? o->max
                                     : static_cast<long long>(o->options.size()) - 1;
            if (raw < lo || raw > hi) {
                return bad("out of range");
            }
            v = static_cast<int>(raw);
        }
        // An index into a list that changed since this browser read it names
        // another entry now.
        if (o->xml.kind == SettingKind::Choice && !o->xml.options_subject.empty()) {
            const auto served = served_lists_.find(key);
            if (served != served_lists_.end() && served->second != o->options) {
                return json_reply(409,
                                  {{"error", "the list changed: reload"}, {"key", shown_key(key)}});
            }
        }
        const int was = read(*o);
        const bool by_option = o->action->set_option != nullptr;
        changes.push_back({key,
                           o->action,
                           o->xml.kind,
                           v,
                           o->xml.subject,
                           {},
                           0.0,
                           by_option ? o->options[static_cast<size_t>(v)] : std::string()});
        before.push_back({key, o->action, o->xml.kind, was, o->xml.subject,
                          o->action->save ? o->action->save() : Restore(), 0.0,
                          by_option ? o->action->get_option() : std::string()});
    }
    for (const Change& c : changes) {
        if (c.kind == SettingKind::Number) {
            c.action->number->set(c.number);
        } else if (c.action->set_option) {
            c.action->set_option(c.option);
        } else {
            c.action->set(c.value);
        }
    }
    revert_ = std::move(before);
    revert_printer_ = env_.printer_id ? env_.printer_id() : std::string();
    spdlog::info("[WebSetup] {} setting(s) changed from the browser", changes.size());
    return json_reply(200, {{"values", values_now(changes)}});
}

void SettingsEndpoint::forget_revert() {
    revert_.clear();
    revert_printer_.clear();
}

SetupReply SettingsEndpoint::revert() {
    if (revert_.empty()) {
        return json_reply(404, {{"reason", "nothing_to_revert"}});
    }
    // Back in reverse order, so a key sent twice ends at what it was before both.
    std::vector<Change> back(revert_.rbegin(), revert_.rend());
    const std::string printer = revert_printer_;
    forget_revert();
    // Per-printer settings saved on one printer are not put on another.
    if (env_.printer_id && env_.printer_id() != printer) {
        spdlog::info("[WebSetup] Revert dropped: made on another printer");
        return json_reply(409, {{"reason", "printer_changed"}});
    }
    // Checked again as a POST is: a row hidden or disabled since, or a value outside
    // what the row offers now, is left alone.
    const std::vector<Offered> rows = offered();
    std::vector<Change> done;
    nlohmann::json skipped = nlohmann::json::array();
    for (const Change& c : back) {
        // By key: two rows that share one (the dim rows) run the same action.
        const auto o = std::find_if(rows.begin(), rows.end(),
                                    [&c](const Offered& r) { return c.key == r.action->key; });
        bool ok = o != rows.end();
        if (ok && c.kind == SettingKind::Number) {
            const NumberAction& n = *c.action->number;
            ok = c.number >= n.min && c.number <= n.max;
            if (ok) {
                n.set(c.number);
            }
        } else if (ok && c.action->set_option) {
            // The option itself, whatever index it sits at now.
            ok = !c.option.empty();
            if (ok) {
                c.action->set_option(c.option);
            }
        } else if (ok && c.restore) {
            ok = c.restore();
        } else if (ok) {
            const int hi = o->xml.kind == SettingKind::Range ? o->max
                           : o->xml.kind == SettingKind::Choice
                               ? static_cast<int>(o->options.size()) - 1
                               : 1;
            const int lo = o->xml.kind == SettingKind::Range ? o->min : 0;
            ok = c.value >= lo && c.value <= hi;
            if (ok) {
                c.action->set(c.value);
            }
        }
        if (ok) {
            done.push_back(c);
        } else {
            spdlog::info("[WebSetup] Revert of {} skipped: not offered as it was", c.key);
            skipped.push_back(c.key);
        }
    }
    spdlog::info("[WebSetup] {} setting(s) reverted from the browser", done.size());
    return json_reply(200, {{"values", values_now(done)}, {"skipped", std::move(skipped)}});
}

nlohmann::json SettingsEndpoint::values_now(const std::vector<Change>& changes) const {
    nlohmann::json out = nlohmann::json::object();
    for (const Change& c : changes) {
        if (c.kind == SettingKind::Number) {
            out[c.key] = round_to(c.action->number->get(), c.action->number->decimals);
            continue;
        }
        if (c.action->set_option) {
            out[c.key] = c.action->get_option() == c.option ? c.value : -1;
            continue;
        }
        const int now =
            c.action->get ? c.action->get() : env_.subject_int(c.subject).value_or(c.value);
        out[c.key] = c.kind == SettingKind::Toggle ? nlohmann::json(now != 0) : nlohmann::json(now);
    }
    return out;
}

namespace {
/// How long a published list of output devices is reused before ALSA is asked again.
constexpr std::chrono::seconds kSoundListMaxAge{10};
} // namespace

std::optional<std::string> read_ui_xml(const std::string& stem) {
    for (const char* dir : {"ui_xml/", "ui_xml/components/"}) {
        std::ifstream in(asset_path(std::string(dir) + stem + ".xml"), std::ios::binary);
        if (in) {
            return std::string(std::istreambuf_iterator<char>(in),
                               std::istreambuf_iterator<char>());
        }
    }
    return std::nullopt;
}

SettingsEndpoint::Env app_settings_env() {
    SettingsEndpoint::Env env;
    env.read_xml = read_ui_xml;
    env.actions = &setting_actions();
    env.excluded = &excluded_rows();
    env.translate = [](const std::string& s) { return std::string(lv_tr(s.c_str())); };
    env.refresh = [] {
        settings::publish_screensaver_choices();
        settings::publish_macro_choices();
        // The output devices come from an ALSA enumeration: at most one per interval.
        static std::optional<std::chrono::steady_clock::time_point> sound_lists_at;
        const auto now = std::chrono::steady_clock::now();
        if (!sound_lists_at || now - *sound_lists_at >= kSoundListMaxAge) {
            AudioSettingsManager::instance().refresh_sound_lists();
            sound_lists_at = now;
        }
    };
    env.printer_id = [] { return Config::get_instance()->get_active_printer_id(); };
    env.evaluate = [](const std::string& expr) -> std::optional<int> {
        lv_xml_expr_t* compiled = lv_xml_expr_compile(
            expr.c_str(), [](void*, const char* name) { return lv_xml_get_subject(nullptr, name); },
            nullptr);
        if (!compiled) {
            return std::nullopt;
        }
        const int value = lv_xml_expr_eval(compiled);
        lv_xml_expr_free(compiled);
        return value;
    };
    env.subject_int = [](const std::string& name) -> std::optional<int> {
        lv_subject_t* s = name.empty() ? nullptr : lv_xml_get_subject(nullptr, name.c_str());
        if (!s || s->type != LV_SUBJECT_TYPE_INT) {
            return std::nullopt;
        }
        return lv_subject_get_int(s);
    };
    env.subject_string = [](const std::string& name) -> std::optional<std::string> {
        lv_subject_t* s = name.empty() ? nullptr : lv_xml_get_subject(nullptr, name.c_str());
        if (!s || s->type != LV_SUBJECT_TYPE_STRING) {
            return std::nullopt;
        }
        return std::string(lv_subject_get_string(s));
    };
    return env;
}

} // namespace helix::web_setup
