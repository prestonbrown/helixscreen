// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "settings_manager.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "app_globals.h"
#include "audio_settings_manager.h"
#include "belt_settle.h"
#include "belt_tension_types.h"
#include "config.h"
#include "core/static_subject_registry.h"
#include "display_numbering.h"
#include "display_settings_manager.h"
#include "helix_psram_attr.h"
#include "i_moonraker_client.h"
#include "input_settings_manager.h"
#include "json_utils.h"
#include "lvgl.h"
#include "material_settings_manager.h"
#include "mount_feed_sequence.h"
#include "print_cost.h"
#include "printer_detector.h"
#include "printer_state.h"
#include "remote_screen_settings_manager.h"
#include "runtime_config.h"
#include "safety_settings_manager.h"
#include "spdlog/spdlog.h"
#include "storage_report.h"
#include "system/telemetry_manager.h"
#include "system_settings_manager.h"
#include "unit_colors.h"
#include "wizard_config_paths.h"

#include <algorithm>
#include <cmath>
#include <iterator>

using namespace helix;

namespace {
/// The one place a (mode, ring) pair becomes a config key.
std::string jog_distance_key(helix::JogMode mode, bool outer) {
    const char* mode_name = "coarse";
    switch (mode) {
    case helix::JogMode::Fine:
        mode_name = "fine";
        break;
    case helix::JogMode::Coarse:
        mode_name = "coarse";
        break;
    case helix::JogMode::Turbo:
        mode_name = "turbo";
        break;
    }
    return std::string("motion/") + mode_name + (outer ? "_outer" : "_inner");
}

float jog_distance_default(helix::JogMode mode, bool outer) {
    switch (mode) {
    case helix::JogMode::Fine:
        return outer ? 1.0f : 0.1f;
    case helix::JogMode::Coarse:
        return outer ? 10.0f : 1.0f;
    case helix::JogMode::Turbo:
        return outer ? 50.0f : 10.0f;
    }
    return outer ? 10.0f : 1.0f;
}
} // namespace

using settings::Scope;
// Row order is SettingsManager::Key. PerPrinter rows follow the active printer.
static constexpr settings::PersistedSetting kSettings[] = {
    // 0=Auto, 1=Bed Moves, 2=Nozzle Moves
    {"settings_z_movement_style", "z_movement_style", Scope::PerPrinter, false, 0, 0, 2,
     "z_movement_style"},
    // bed_drying::EnclosureStyle: 0=Auto, 1=Enclosed, 2=Open
    {"settings_enclosure_style", "enclosure_style", Scope::PerPrinter, false, 0, 0, 2,
     "enclosure_style"},
    // build_plate::Plate: 0=Not set, then its plates in order
    {"settings_build_plate", "build_plate", Scope::PerPrinter, false, 0, 0,
     static_cast<int>(helix::build_plate::kPlateCount) - 1, "build_plate"},
    // mm/s
    {"settings_extrude_speed", "filament/extrude_speed", Scope::PerPrinter, false, 5, 1, 50,
     "extrude_speed"},
    // Filament panel length buttons, mm
    {"settings_extrude_length_0", "filament/extrude_length_0", Scope::PerPrinter, false, 5,
     SettingsManager::kExtrudeLengthMinMm, SettingsManager::kExtrudeLengthMaxMm,
     "extrude_length_0"},
    {"settings_extrude_length_1", "filament/extrude_length_1", Scope::PerPrinter, false, 10,
     SettingsManager::kExtrudeLengthMinMm, SettingsManager::kExtrudeLengthMaxMm,
     "extrude_length_1"},
    {"settings_extrude_length_2", "filament/extrude_length_2", Scope::PerPrinter, false, 25,
     SettingsManager::kExtrudeLengthMinMm, SettingsManager::kExtrudeLengthMaxMm,
     "extrude_length_2"},
    // Jog feedrates in mm/min; defaults are the motion panel's shipped speeds.
    {"settings_jog_speed_xy", "motion/jog_speed_xy", Scope::PerPrinter, false, 6000, 60, 60000,
     "jog_speed_xy"},
    {"settings_jog_speed_z", "motion/jog_speed_z", Scope::PerPrinter, false, 600, 60, 60000,
     "jog_speed_z"},
    // Motion panel readout: 0=commanded, 1=actual (live) position
    {"settings_motion_show_actual_position", "motion/show_actual_position", Scope::PerPrinter, true,
     0, 0, 1, "show_actual_position"},
    // Bed tab: mm below which a move lifts Z before travelling
    {"settings_bed_map_clearance", "motion/bed_map_clearance", Scope::PerPrinter, false, 5,
     kBedMapClearanceMinMm, kBedMapClearanceMaxMm, "bed_map_clearance"},
    // MotionLayout: 0=Pad, 1=Arrows, 2=ArrowsHome, 3=AxisRows
    {"settings_motion_layout", "motion/layout", Scope::PerPrinter, false, 0, 0,
     kMotionLayoutCount - 1, "motion_layout"},
    // Lane eject distance magnitude in mm, negated when the backend assembles its
    // eject move. 0 = not chosen: the backend ejecting the lane supplies its own
    // default and range. The telemetry keys keep the analytics series' original names.
    {"settings_ams_eject_distance", "ams/eject_distance", Scope::PerPrinter, false, 0, 0, 2000,
     "qidi_eject_distance"},
    // mm/s, 0 = the backend's default
    {"settings_ams_eject_velocity", "ams/eject_velocity", Scope::PerPrinter, false, 0, 0, 300,
     "qidi_eject_velocity"},
    // Per-printer: AUTO resolves from this printer's type, so the manual
    // override follows the same printer.
    {"settings_toolhead_style", "appearance/toolhead_style", Scope::PerPrinter, false, 0, 0,
     kLastToolheadStyle, "toolhead_style"},
    // helix::ui::ToolNumberStyleSetting: 0=Auto, 1=Physical ("1"), 2=Gcode ("T0")
    {"settings_tool_number_style", "appearance/tool_number_style", Scope::PerPrinter, false, 0, 0,
     2, "tool_number_style"},
    {"show_printer_switcher", "/printers/show_printer_switcher", Scope::Global, true, 0, 0, 1,
     "show_printer_switcher"},
    // Open the Printers dashboard at startup when more than one printer is set up
    {"start_on_dashboard", "/appearance/start_on_dashboard", Scope::Global, true, 0, 0, 1,
     "start_on_dashboard"},
    {"show_widget_labels", "/appearance/show_widget_labels", Scope::Global, true, 1, 0, 1,
     "show_widget_labels"},
    // Off: positional filament mapping
    {"auto_color_map", "filament/auto_color_map", Scope::PerPrinter, true, 0, 0, 1,
     "auto_color_map"},
    // The telemetry key keeps the analytics series' original name.
    {"unload_after_print", "ams/unload_after_print", Scope::PerPrinter, true, 0, 0, 1,
     "afc_unload_after_print"},
    // Bit N = tool N unloads when a print ends.
    {"end_of_print_unload_tools", "ams/end_of_print_unload_tools", Scope::PerPrinter, false, 0, 0,
     255, "end_of_print_unload_tools"},
    // 0 = not chosen, 1 = off, 2 = on (SettingsManager::kTimelapse*)
    {"timelapse_choice", "timelapse/choice", Scope::PerPrinter, false, 0, 0, 2, "timelapse_choice"},
    // Bit N = extruder N has a High Flow nozzle (Klipper keeps no such setting).
    {"nozzle_high_flow_heads", "nozzle/high_flow_heads", Scope::PerPrinter, false, 0, 0, 255,
     "nozzle_high_flow_heads"},
    // Bit N = the user has said what extruder N's flow type is (unset until then).
    {"nozzle_flow_set_heads", "nozzle/flow_set_heads", Scope::PerPrinter, false, 0, 0, 255,
     "nozzle_flow_set_heads"},
    {"ams_always_show_bypass_spool", "ams/always_show_bypass_spool", Scope::PerPrinter, true, 0, 0,
     1, "ams_always_show_bypass_spool"},
    // On: retention is the designed behavior
    {"ams_keep_spool_info_on_eject", "ams/keep_spool_info_on_eject", Scope::PerPrinter, true, 1, 0,
     1, "ams_keep_spool_info_on_eject"},
    {"ams_tag_links_spoolman", "ams/tag_links_spoolman", Scope::PerPrinter, true, 1, 0, 1,
     "ams_tag_links_spoolman"},
    {"ams_force_bypass_controls", "ams/force_bypass_controls", Scope::PerPrinter, true, 0, 0, 1,
     "ams_force_bypass_controls"},
    // Filament systems that run their own cooldown (AFC) want ours off.
    {"filament_auto_cooldown", "filament/auto_cooldown", Scope::PerPrinter, true, 1, 0, 1,
     "filament_auto_cooldown"},
    {"ams_ask_same_spool", "ams/ask_same_spool", Scope::PerPrinter, true, 1, 0, 1,
     "ams_ask_same_spool"},
    // #1335. Off: a popup the user did not ask for is opt-in.
    {"filament_auto_open_editor", "filament/auto_open_editor", Scope::PerPrinter, true, 0, 0, 1,
     "filament_auto_open_editor"},
    // On: a material preset heats the bed and chamber with the nozzle.
    {"material_presets_heat_bed_and_chamber", "filament/presets_heat_bed_and_chamber",
     Scope::PerPrinter, true, 1, 0, 1, "material_presets_heat_bed_and_chamber"},
    // Off: positions count from 1. See helix::ui::lane_number().
    {"number_lanes_from_zero", "ams/number_lanes_from_zero", Scope::PerPrinter, true, 0, 0, 1,
     "number_lanes_from_zero"},
    {"console_filter_temps", "/console/filter_temps", Scope::Global, true, 1, 0, 1,
     "console_filter_temps"},
    {"console_filter_firmware_noise", "/console/filter_firmware_noise", Scope::Global, true, 1, 0,
     1, "console_filter_firmware_noise"},
    {"detection_enabled", "/detection/enabled", Scope::Global, true, 1, 0, 1, "detection_enabled"},
    // Off = warn only for prints HelixScreen pauses; a firmware-paused print
    // always gets the response modal.
    {"detection_pause_on_detect", "/detection/pause_on_detect", Scope::Global, true, 1, 0, 1,
     "detection_pause_on_detect"},
    // Snapmaker U1 built-in detector: 0=Off, 1=NotifyOnly, 2=DeferToSource.
    // Per-printer: the detector only exists on the U1.
    {"detection_policy_u1", "detection/policy_u1", Scope::PerPrinter, false, 2, 0, 2,
     "detection_policy_u1"},
    // helix::zoffset::SaveMode: 0=Auto (off when each tool keeps its own Z
    // offset), 1=Show, 2=Hide. #1766
    {"settings_z_offset_save_mode", "z_offset/save_mode", Scope::PerPrinter, false, 0, 0, 2,
     "z_offset_save_mode"},
    // helix::calibration::BeltLayout: 0=not set, 1=A left, 2=A right, 3=A upper,
    // 4=A lower. Per-printer: belt routing is the machine's.
    {"settings_belt_layout", "belt_tension/layout", Scope::PerPrinter, false, 0, 0,
     helix::calibration::kBeltLayoutCount - 1, "belt_layout"},
    // Belt Tension's settling laps before a sweep or a pluck. Off for a printer
    // whose toolhead cannot lap the bed safely; motors-sync users settle there.
    {"settings_belt_settle_laps", "belt_tension/settle_laps", Scope::PerPrinter, true, 1, 0, 1,
     "belt_settle_laps"},
    // mm the laps keep behind the front of the travel; 0 = Auto (an AWD
    // printer's default, none otherwise). See belt_front_clearance_mm().
    {"settings_belt_front_clearance", "belt_tension/front_clearance", Scope::PerPrinter, false, 0,
     0, helix::calibration::belt_settle::kFrontClearanceMaxMm, "belt_front_clearance"},
    // Temperature graph: stepper driver, MCU and host series are opt-in (#2080).
    {"temp_graph_show_mcu", "temp_graph/show_mcu", Scope::PerPrinter, true, 0, 0, 1,
     "temp_graph_show_mcu"},
    {"temp_graph_show_host", "temp_graph/show_host", Scope::PerPrinter, true, 0, 0, 1,
     "temp_graph_show_host"},
    {"temp_graph_show_drivers", "temp_graph/show_drivers", Scope::PerPrinter, true, 0, 0, 1,
     "temp_graph_show_drivers"},
    // Off: a shell on the host, often as root, is something an owner turns on (#1573).
    {"host_terminal_enabled", "/host_terminal/enabled", Scope::Global, true, 0, 0, 1,
     "host_terminal_enabled"},
    // The one-time warning the terminal shows the first time it opens.
    {"host_terminal_warning_seen", "/host_terminal/warning_seen", Scope::Global, true, 0, 0, 1,
     "host_terminal_warning_seen"},
    // On: a tag read opens the lane picker here; off leaves it to another screen.
    {"spool_tag_pick_here", "spool_tags/pick_here", Scope::PerPrinter, true, 1, 0, 1,
     "spool_tag_pick_here"},
    // On: the file page says when a file names another printer model.
    {"warn_other_printer_files", "fit/warn_other_printer", Scope::PerPrinter, true, 1, 0, 1,
     "warn_other_printer_files"},
    // Megabytes of free space, or storage::kLowSpaceAutomatic / kLowSpaceOff
    {"low_storage_warning_mb", "storage/low_warning_mb", Scope::PerPrinter, false,
     helix::storage::kLowSpaceAutomatic, helix::storage::kLowSpaceAutomatic, 5120,
     "low_storage_warning_mb"},
};

namespace {
/// Push a stored numbering base to the labels and re-render them if it changed.
void apply_lane_numbering(bool from_zero) {
    if (from_zero == helix::ui::lane_numbering_from_zero()) {
        return;
    }
    helix::ui::set_lane_numbering_from_zero(from_zero);
    // Everything that formats a number re-renders on this subject.
    lv_subject_notify(SystemSettingsManager::instance().subject_language());
}
} // namespace

SettingsManager& SettingsManager::instance() {
    static HELIX_PSRAM_BSS SettingsManager instance;
    return instance;
}

settings::TableView SettingsManager::persisted_table() {
    return {kSettings, std::size(kSettings)};
}

SettingsManager::SettingsManager() : settings_(kSettings) {
    spdlog::trace("[SettingsManager] Constructor");
}

void SettingsManager::init_subjects() {
    if (subjects_initialized_) {
        spdlog::debug("[SettingsManager] Subjects already initialized, skipping");
        return;
    }

    spdlog::debug("[SettingsManager] Initializing subjects");

    Config* config = Config::get_instance();

    DisplaySettingsManager::instance().init_subjects();
    SystemSettingsManager::instance().init_subjects();
    InputSettingsManager::instance().init_subjects();
    AudioSettingsManager::instance().init_subjects();
    SafetySettingsManager::instance().init_subjects();
    RemoteScreenSettingsManager::instance().init_subjects();
    MaterialSettingsManager::instance().init();

    settings_.init(subjects_);
    UI_MANAGED_SUBJECT_STRING(toolhead_style_options_subject_, toolhead_style_options_buf_,
                              get_toolhead_style_options().c_str(),
                              "settings_toolhead_style_options", subjects_);
    sync_tool_number_style_mirror();
    resolve_lane_numbering();

    // Apply a non-Auto Z movement override to printer state now, even if
    // set_kinematics() has not run yet (e.g. on reconnect).
    if (get_z_movement_style() != ZMovementStyle::AUTO) {
        get_printer_state().apply_effective_bed_moves();
    }

    load_jog_distances();

    // Chamber assignment (default: "auto" = use name heuristics).
    // Legacy paths (printer/chamber_{sensor,heater}) moved to the canonical flat paths
    // by config migration v11→v12.
    chamber_heater_assignment_ =
        config->get<std::string>(config->df() + wizard::CHAMBER_HEATER, "auto");
    chamber_sensor_assignment_ =
        config->get<std::string>(config->df() + wizard::CHAMBER_SENSOR, "auto");

    // Tool-changer feeder macro overrides (default: "auto" = detected default).
    feeder_open_macro_ = config->get<std::string>(config->df() + wizard::FEEDER_OPEN_MACRO, "auto");
    feeder_close_macro_ =
        config->get<std::string>(config->df() + wizard::FEEDER_CLOSE_MACRO, "auto");
    mount_feed_purge_mm_ = std::clamp(config->get<int>(config->df() + wizard::kMountFeedPurgeMm,
                                                       helix::mount_feed::kDefaultPurgeMm),
                                      0, helix::mount_feed::kMaxPurgeMm);

    // ACE bypass macro overrides (default: "auto" = detected default).
    ace_bypass_on_macro_ =
        config->get<std::string>(config->df() + wizard::kAceBypassOnMacro, "auto");
    ace_bypass_off_macro_ =
        config->get<std::string>(config->df() + wizard::kAceBypassOffMacro, "auto");

    // Load scanner device selection. Global: the scanner is plugged into the
    // host running HelixScreen, not into any one printer.
    scanner_device_id_ = config->get<std::string>("/scanner/usb_vendor_product", "");
    scanner_device_name_ = config->get<std::string>("/scanner/usb_device_name", "");
    if (!scanner_device_id_.empty()) {
        spdlog::info("[SettingsManager] Loaded scanner device: {} ({})", scanner_device_name_,
                     scanner_device_id_);
    }

    scanner_bt_address_ = config->get<std::string>("/scanner/bt_address", "");
    if (!scanner_bt_address_.empty()) {
        spdlog::info("[SettingsManager] Loaded scanner BT address: {}", scanner_bt_address_);
    }

    // Scanner keymap layout — default "qwerty" (US). Valid: qwerty|qwertz|azerty.
    scanner_keymap_ = config->get<std::string>("/scanner/keymap", "qwerty");
    if (scanner_keymap_ != "qwerty" && scanner_keymap_ != "qwertz" && scanner_keymap_ != "azerty") {
        spdlog::warn("[SettingsManager] Invalid scanner keymap '{}' — defaulting to qwerty",
                     scanner_keymap_);
        scanner_keymap_ = "qwerty";
    }
    spdlog::debug("[SettingsManager] Loaded scanner keymap: {}", scanner_keymap_);
    scanner_camera_ = config->get<std::string>("/scanner/camera", "");

    subjects_initialized_ = true;

    // Self-register cleanup — ensures deinit runs before lv_deinit()
    StaticSubjectRegistry::instance().register_deinit("SettingsManager",
                                                      [this]() { deinit_subjects(); });

    spdlog::debug("[SettingsManager] Subjects initialized");
}

void SettingsManager::load_jog_distances() {
    // Jog step distances (Fine/Coarse/Turbo x inner/outer, mm). Read on every
    // jog rather than bound to a widget, so a cache is enough; the settings
    // overlay re-reads on open.
    static_assert(kJogModeCount == 3, "jog_distances_ cache is sized for three modes");
    Config* config = Config::get_instance();
    for (int m = 0; m < kJogModeCount; ++m) {
        const JogMode mode = static_cast<JogMode>(m);
        for (int outer = 0; outer < 2; ++outer) {
            float mm = config->get<float>(config->df() + jog_distance_key(mode, outer),
                                          jog_distance_default(mode, outer));
            jog_distances_[m][outer] = std::clamp(mm, 0.01f, 200.0f);
        }
    }
}

void SettingsManager::set_number_lanes_from_zero(bool enabled) {
    settings_.set(Key::NumberLanesFromZero, enabled);
    apply_lane_numbering(enabled);
}

void SettingsManager::set_lane_numbering_default(bool from_zero) {
    if (lane_numbering_default_ == from_zero) {
        return;
    }
    lane_numbering_default_ = from_zero;
    if (subjects_initialized_) {
        resolve_lane_numbering();
    } else if (!settings_.stored(Key::NumberLanesFromZero)) {
        // Nothing renders yet to be told; init_subjects() resolves again.
        helix::ui::set_lane_numbering_from_zero(from_zero);
    }
}

void SettingsManager::resolve_lane_numbering() {
    if (!settings_.stored(Key::NumberLanesFromZero)) {
        settings_.show_default(Key::NumberLanesFromZero, lane_numbering_default_ ? 1 : 0);
    }
    apply_lane_numbering(get_number_lanes_from_zero());
}

void SettingsManager::reload_from_config() {
    if (!subjects_initialized_) {
        return;
    }
    settings_.reload();
    sync_tool_number_style_mirror();
    resolve_lane_numbering();
    load_jog_distances();
}

void SettingsManager::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }

    spdlog::trace("[SettingsManager] Deinitializing subjects");

    subjects_.deinit_all();

    subjects_initialized_ = false;
    spdlog::trace("[SettingsManager] Subjects deinitialized");
}

// Z MOVEMENT STYLE

void SettingsManager::set_z_movement_style(ZMovementStyle style) {
    settings_.set(Key::ZMovementStyle, static_cast<int>(style));
    get_printer_state().apply_effective_bed_moves();
}

// BED DRYING

void SettingsManager::set_enclosure_style(helix::bed_drying::EnclosureStyle style) {
    settings_.set(Key::EnclosureStyle, static_cast<int>(style));
    get_printer_state().refresh_bed_drying_capability();
}

void SettingsManager::set_build_plate(helix::build_plate::Plate plate) {
    settings_.set(Key::BuildPlate, static_cast<int>(plate));
}

helix::bed_drying::RunRecord SettingsManager::get_bed_drying_record() const {
    helix::bed_drying::RunRecord r;
    Config* config = Config::get_instance();
    const json j = config->get<json>(config->df() + "bed_drying", json::object());
    if (!j.is_object()) {
        return r;
    }
    r.latched = helix::json_util::safe_bool(j, "latched");
    r.start_s = helix::json_util::safe_int64(j, "start_s");
    r.end_s = helix::json_util::safe_int64(j, "end_s");
    r.bed_c = helix::json_util::safe_int(j, "bed_c");
    r.idle_restore_s = helix::json_util::safe_int(j, "idle_restore_s");
    r.appliance = helix::json_util::safe_bool(j, "appliance");
    r.chamber_c = helix::json_util::safe_int(j, "chamber_c");
    r.ended = helix::json_util::safe_bool(j, "ended");
    r.flip_notified = helix::json_util::safe_bool(j, "flip_notified");
    r.placing = helix::json_util::safe_bool(j, "placing");
    r.material = helix::json_util::safe_int(j, "material", -1);
    return r;
}

bool SettingsManager::set_bed_drying_record(const helix::bed_drying::RunRecord& r) {
    Config* config = Config::get_instance();
    config->set<json>(config->df() + "bed_drying", json{{"latched", r.latched},
                                                        {"start_s", r.start_s},
                                                        {"end_s", r.end_s},
                                                        {"bed_c", r.bed_c},
                                                        {"idle_restore_s", r.idle_restore_s},
                                                        {"appliance", r.appliance},
                                                        {"chamber_c", r.chamber_c},
                                                        {"ended", r.ended},
                                                        {"flip_notified", r.flip_notified},
                                                        {"placing", r.placing},
                                                        {"material", r.material}});
    if (!config->save()) {
        spdlog::error("[SettingsManager] Could not save the bed drying record");
        return false;
    }
    return true;
}

bool SettingsManager::clear_bed_drying_record() {
    return set_bed_drying_record(helix::bed_drying::RunRecord{});
}

helix::bed_drying::CustomRun SettingsManager::get_bed_drying_custom() const {
    helix::bed_drying::CustomRun run;
    Config* config = Config::get_instance();
    const json j = config->get<json>(config->df() + "bed_drying_custom", json::object());
    if (j.is_object()) {
        run.bed_c = helix::json_util::safe_int(j, "bed_c", run.bed_c);
        run.hours = helix::json_util::safe_int(j, "hours", run.hours);
    }
    return run;
}

void SettingsManager::set_bed_drying_custom(const helix::bed_drying::CustomRun& run) {
    Config* config = Config::get_instance();
    config->set<json>(config->df() + "bed_drying_custom",
                      json{{"bed_c", run.bed_c}, {"hours", run.hours}});
    if (!config->save()) {
        spdlog::warn("[SettingsManager] Could not save the custom bed drying values");
    }
}

// MAINTENANCE METERS

std::optional<helix::maintenance::State>
SettingsManager::get_maintenance_record(const std::string& printer_prefix) const {
    Config* config = Config::get_instance();
    const json j = config->get<json>(printer_prefix + "maintenance", json());
    if (!j.is_object()) {
        return std::nullopt;
    }
    return helix::maintenance::from_json(j);
}

bool SettingsManager::set_maintenance_record(const std::string& printer_prefix,
                                             const helix::maintenance::State& state) {
    Config* config = Config::get_instance();
    config->set<json>(printer_prefix + "maintenance", helix::maintenance::to_json(state));
    if (!config->save()) {
        spdlog::error("[SettingsManager] Could not save the maintenance meters");
        return false;
    }
    return true;
}

// TOOLHEAD STYLE

ToolheadStyle SettingsManager::get_effective_toolhead_style() const {
    auto style = get_toolhead_style();
    if (style != ToolheadStyle::AUTO) {
        return style;
    }

    // The printer database's native toolhead_style is authoritative, so one
    // lookup covers every printer that declares a style. An explicit "default"
    // pins the printer to the Bambu-like glyph regardless of what a migrated
    // config's type string says.
    Config* config = Config::get_instance();
    std::string printer_type =
        config->get<std::string>(config->df() + helix::wizard::PRINTER_TYPE, "");
    if (!printer_type.empty()) {
        auto db_style = toolhead_style_from_name(PrinterDetector::get_toolhead_style(printer_type));
        if (db_style != ToolheadStyle::AUTO)
            return db_style;
    }

    // Printers the database does not cover: the live filament backend may know.
    auto* backend = AmsState::instance().get_backend();
    if (backend) {
        const ToolheadStyle hinted = backend->toolhead_style_hint();
        if (hinted != ToolheadStyle::AUTO)
            return hinted;
    }
    return ToolheadStyle::DEFAULT;
}

std::string SettingsManager::get_toolhead_style_options() {
    // The first two are words; the rest name toolhead products.
    return std::string(lv_tr("Auto")) + "\n" + lv_tr("Default") +
           "\nA4T\nAntHead\nJabberWocky\nStealthburner"
           "\nCreality K1\nCreality K2\nDragonburner\nMini Stealthburner"
           "\nBambu Lab\nEnder 3\nXOL\nSnapmaker U1"
           "\nFlashForge AD5\nFlashForge Creator 5\nElegoo Centauri\nArtillery M1"
           "\nQidi\nSovol SV08\nMedusaHC\nSovol Zero"
           "\nAnycubic Kobra S1\nEVA\nQidi X-3\nCreality CR-10\nRatRig EVA 3\nRatRig V-Core "
           "4\nPrusa MK4\nElegoo Neptune 4\nSovol SV06\nSovol SV07\nSovol M1D";
}

void SettingsManager::on_language_changed() {
    if (subjects_initialized_) {
        lv_subject_set_string(&toolhead_style_options_subject_,
                              get_toolhead_style_options().c_str());
    }
}

int SettingsManager::toolhead_style_to_dropdown_index(ToolheadStyle style) {
    return static_cast<int>(style);
}

ToolheadStyle SettingsManager::dropdown_index_to_toolhead_style(int index) {
    if (index < 0 || index > kLastToolheadStyle)
        return ToolheadStyle::AUTO;
    return static_cast<ToolheadStyle>(index);
}

// Jog Step Distances

float SettingsManager::get_jog_distance(JogMode mode, bool outer) const {
    // Clamp on read as well as write, so nothing reading the cache can turn a
    // bad value into a zero-length jog. Both writers (the loader and the
    // setter) clamp before the cache ever sees a value, so this binds only
    // for a third writer — do not delete it as redundant.
    return std::clamp(jog_distances_[static_cast<int>(mode)][outer ? 1 : 0], 0.01f, 200.0f);
}

void SettingsManager::set_jog_distance(JogMode mode, bool outer, float mm) {
    mm = std::clamp(mm, 0.01f, 200.0f);
    spdlog::info("[SettingsManager] set_jog_distance({} = {} mm)", jog_distance_key(mode, outer),
                 mm);

    auto old_val = std::to_string(jog_distances_[static_cast<int>(mode)][outer ? 1 : 0]);

    // Update the cache (jogs read it directly)
    jog_distances_[static_cast<int>(mode)][outer ? 1 : 0] = mm;

    Config* config = Config::get_instance();
    config->set<float>(config->df() + jog_distance_key(mode, outer), mm);
    config->save();

    TelemetryManager::instance().notify_setting_changed(jog_distance_key(mode, outer), old_val,
                                                        std::to_string(mm));
}

float SettingsManager::get_jog_distance_default(JogMode mode, bool outer) {
    return jog_distance_default(mode, outer);
}

void SettingsManager::reset_jog_distances() {
    for (int m = 0; m < kJogModeCount; ++m) {
        const JogMode mode = static_cast<JogMode>(m);
        for (int outer = 0; outer < 2; ++outer)
            set_jog_distance(mode, outer, jog_distance_default(mode, outer));
    }
}

namespace {

/// Config pointer holding one layer of a user filter list.
///
/// Global lives at the root and is in force whichever printer is selected;
/// Printer lives under df() so a pattern that only makes sense on one machine
/// stays there. Both layers are read on every console rebuild.
std::string console_filter_path(const char* leaf, ConsoleFilterScope scope) {
    Config* config = Config::get_instance();
    if (scope == ConsoleFilterScope::Printer) {
        return config->df() + "console/" + leaf;
    }
    return std::string("/console/") + leaf;
}

/// Read one layer, treating a malformed list as absent rather than propagating.
std::vector<std::string> read_console_filter_layer(const char* leaf, ConsoleFilterScope scope) {
    const std::string path = console_filter_path(leaf, scope);
    return Config::get_instance()->get<std::vector<std::string>>(path, std::vector<std::string>{});
}

/// Global entries first, then the active printer's, with exact duplicates
/// collapsed so a pattern present in both layers is applied once.
std::vector<std::string> merged_console_filter(const char* leaf) {
    std::vector<std::string> merged = read_console_filter_layer(leaf, ConsoleFilterScope::Global);
    for (const auto& entry : read_console_filter_layer(leaf, ConsoleFilterScope::Printer)) {
        if (std::find(merged.begin(), merged.end(), entry) == merged.end()) {
            merged.push_back(entry);
        }
    }
    return merged;
}

void write_console_filter_layer(const char* leaf, ConsoleFilterScope scope,
                                const std::vector<std::string>& patterns) {
    Config* config = Config::get_instance();
    config->set<std::vector<std::string>>(console_filter_path(leaf, scope), patterns);
    config->save();
}

constexpr const char* kFilterUserAddLeaf = "filter_user_add";
constexpr const char* kFilterUserRemoveLeaf = "filter_user_remove";

} // namespace

std::vector<std::string> SettingsManager::get_console_filter_user_add() const {
    return merged_console_filter(kFilterUserAddLeaf);
}

std::vector<std::string> SettingsManager::get_console_filter_user_remove() const {
    return merged_console_filter(kFilterUserRemoveLeaf);
}

std::vector<std::string>
SettingsManager::get_console_filter_user_add(ConsoleFilterScope scope) const {
    return read_console_filter_layer(kFilterUserAddLeaf, scope);
}

std::vector<std::string>
SettingsManager::get_console_filter_user_remove(ConsoleFilterScope scope) const {
    return read_console_filter_layer(kFilterUserRemoveLeaf, scope);
}

void SettingsManager::set_console_filter_user_add(const std::vector<std::string>& patterns,
                                                  ConsoleFilterScope scope) {
    write_console_filter_layer(kFilterUserAddLeaf, scope, patterns);
}

void SettingsManager::set_console_filter_user_remove(const std::vector<std::string>& patterns,
                                                     ConsoleFilterScope scope) {
    write_console_filter_layer(kFilterUserRemoveLeaf, scope, patterns);
}

// Macro Panel (per-printer hidden macro set)

std::vector<std::string> SettingsManager::get_hidden_macros() const {
    Config* config = Config::get_instance();
    return config->get<std::vector<std::string>>(config->df() + "macros/hidden",
                                                 std::vector<std::string>{});
}

void SettingsManager::set_hidden_macros(const std::vector<std::string>& names) {
    Config* config = Config::get_instance();
    config->set<std::vector<std::string>>(config->df() + "macros/hidden", names);
    config->save();
}

bool SettingsManager::hidden_macros_key_exists() const {
    Config* config = Config::get_instance();
    return config->exists(config->df() + "macros/hidden");
}

std::optional<std::vector<std::string>>
SettingsManager::get_color_recents(const std::string& kind) const {
    Config* config = Config::get_instance();
    const std::string key = "/color_recents/" + kind;
    if (!config->exists(key)) {
        return std::nullopt;
    }
    return config->get<std::vector<std::string>>(key, std::vector<std::string>{});
}

void SettingsManager::set_color_recents(const std::string& kind,
                                        const std::vector<std::string>& hexes) {
    Config* config = Config::get_instance();
    config->set<std::vector<std::string>>("/color_recents/" + kind, hexes);
    config->save();
}

// Spaghetti Detection Settings

bool SettingsManager::is_detection_seeded() const {
    return Config::get_instance()->get<bool>("/detection/seeded", false);
}

void SettingsManager::mark_detection_seeded() {
    Config* config = Config::get_instance();
    config->set<bool>("/detection/seeded", true);
    config->save();
}

bool SettingsManager::is_detection_switch_adopted() const {
    return Config::get_instance()->get<bool>("/detection/switch_adopted", false);
}

void SettingsManager::mark_detection_switch_adopted() {
    Config* config = Config::get_instance();
    config->set<bool>("/detection/switch_adopted", true);
    config->save();
}

std::string SettingsManager::get_feeder_open_macro() const {
    return feeder_open_macro_;
}

void SettingsManager::set_feeder_open_macro(const std::string& value) {
    feeder_open_macro_ = value;
    spdlog::info("[SettingsManager] set_feeder_open_macro({})", value);
    Config* config = Config::get_instance();
    config->set<std::string>(config->df() + wizard::FEEDER_OPEN_MACRO, value);
    config->save();
}

std::string SettingsManager::get_feeder_close_macro() const {
    return feeder_close_macro_;
}

std::string SettingsManager::get_ace_bypass_on_macro() const {
    return ace_bypass_on_macro_;
}

void SettingsManager::set_ace_bypass_on_macro(const std::string& value) {
    ace_bypass_on_macro_ = value;
    spdlog::info("[SettingsManager] set_ace_bypass_on_macro({})", value);
    Config* config = Config::get_instance();
    config->set<std::string>(config->df() + wizard::kAceBypassOnMacro, value);
    config->save();
}

std::string SettingsManager::get_ace_bypass_off_macro() const {
    return ace_bypass_off_macro_;
}

void SettingsManager::set_ace_bypass_off_macro(const std::string& value) {
    ace_bypass_off_macro_ = value;
    spdlog::info("[SettingsManager] set_ace_bypass_off_macro({})", value);
    Config* config = Config::get_instance();
    config->set<std::string>(config->df() + wizard::kAceBypassOffMacro, value);
    config->save();
}

void SettingsManager::set_feeder_close_macro(const std::string& value) {
    feeder_close_macro_ = value;
    spdlog::info("[SettingsManager] set_feeder_close_macro({})", value);
    Config* config = Config::get_instance();
    config->set<std::string>(config->df() + wizard::FEEDER_CLOSE_MACRO, value);
    config->save();
}

int SettingsManager::get_mount_feed_purge_mm() const {
    return mount_feed_purge_mm_;
}

void SettingsManager::set_mount_feed_purge_mm(int mm) {
    mount_feed_purge_mm_ = std::clamp(mm, 0, helix::mount_feed::kMaxPurgeMm);
    spdlog::info("[SettingsManager] set_mount_feed_purge_mm({})", mount_feed_purge_mm_);
    Config* config = Config::get_instance();
    config->set<int>(config->df() + wizard::kMountFeedPurgeMm, mount_feed_purge_mm_);
    config->save();
}

// A unit's picked drawing, per printer: {"<unit identity>": "<shell id>"}.
namespace {
constexpr const char* kAmsUnitDrawingsKey = "ams/unit_drawings";
}

std::map<std::string, std::string> SettingsManager::get_ams_unit_drawings() const {
    std::map<std::string, std::string> out;
    Config* config = Config::get_instance();
    if (!config) {
        return out;
    }
    const json drawings = config->get<json>(config->df() + kAmsUnitDrawingsKey, json::object());
    if (!drawings.is_object()) {
        return out;
    }
    for (auto it = drawings.begin(); it != drawings.end(); ++it) {
        if (it.value().is_string()) {
            out[it.key()] = json_util::as_string(it.value());
        }
    }
    return out;
}

std::string SettingsManager::get_ams_unit_drawing(const std::string& unit_identity) const {
    const auto drawings = get_ams_unit_drawings();
    const auto it = drawings.find(unit_identity);
    return it == drawings.end() ? std::string{} : it->second;
}

void SettingsManager::set_ams_unit_drawing(const std::string& unit_identity,
                                           const std::string& shell_id) {
    Config* config = Config::get_instance();
    if (!config || unit_identity.empty()) {
        return;
    }
    const std::string path = config->df() + kAmsUnitDrawingsKey;
    json drawings = config->get<json>(path, json::object());
    if (!drawings.is_object()) {
        drawings = json::object();
    }
    if (shell_id.empty()) {
        drawings.erase(unit_identity);
    } else {
        drawings[unit_identity] = shell_id;
    }
    spdlog::info("[SettingsManager] set_ams_unit_drawing({}, {})", unit_identity,
                 shell_id.empty() ? "automatic" : shell_id);
    config->set<json>(path, drawings);
    config->save();
}

// Picked colors, per printer, under one key per kind of drawing:
// {"<unit identity or extruder>": {"main": "#RRGGBB", ...}}.
namespace {
constexpr const char* kAmsUnitColorsKey = "ams/unit_colors";
constexpr const char* kToolheadColorsKey = "appearance/toolhead_colors";

helix::UnitColors picked_colors(const char* key, const std::string& id) {
    Config* config = Config::get_instance();
    if (!config || id.empty()) {
        return {};
    }
    const json all = config->get<json>(config->df() + key, json::object());
    if (!all.is_object()) {
        return {};
    }
    const auto it = all.find(id);
    return it == all.end() ? helix::UnitColors{} : helix::unit_colors_from_json(*it);
}

void save_picked_colors(const char* key, const std::string& id, const helix::UnitColors& colors) {
    Config* config = Config::get_instance();
    if (!config || id.empty()) {
        return;
    }
    const std::string path = config->df() + key;
    json all = config->get<json>(path, json::object());
    if (!all.is_object()) {
        all = json::object();
    }
    if (colors.empty()) {
        all.erase(id);
    } else {
        all[id] = helix::unit_colors_to_json(colors);
    }
    spdlog::info("[SettingsManager] {}[{}] = {}", key, id,
                 colors.empty() ? std::string("baked") : all[id].dump());
    config->set<json>(path, all);
    config->save();
}
} // namespace

helix::UnitColors SettingsManager::get_ams_unit_colors(const std::string& unit_identity) const {
    return picked_colors(kAmsUnitColorsKey, unit_identity);
}

void SettingsManager::set_ams_unit_colors(const std::string& unit_identity,
                                          const helix::UnitColors& colors) {
    save_picked_colors(kAmsUnitColorsKey, unit_identity, colors);
}

helix::UnitColors SettingsManager::get_toolhead_colors(const std::string& extruder) const {
    return picked_colors(kToolheadColorsKey, extruder);
}

void SettingsManager::set_toolhead_colors(const std::string& extruder,
                                          const helix::UnitColors& colors) {
    save_picked_colors(kToolheadColorsKey, extruder, colors);
}

// Print cost: prices are global ("/print_cost"), the printer's watts are per printer.
namespace {
constexpr const char* kCostRoot = "/print_cost";
constexpr const char* kCostWattsKey = "print_cost_watts";

json cost_root() {
    const json j = Config::get_instance()->get<json>(kCostRoot, json::object());
    return j.is_object() ? j : json::object();
}

void save_cost_root(const json& j) {
    Config* config = Config::get_instance();
    config->set<json>(kCostRoot, j);
    config->save();
}

double non_negative(double v) {
    return std::isfinite(v) && v > 0.0 ? v : 0.0;
}
} // namespace

helix::print_cost::CostSettings SettingsManager::get_cost_settings() const {
    const json root = cost_root();
    helix::print_cost::CostSettings out;
    out.default_price_per_kg = non_negative(json_util::safe_double(root, "default_price_per_kg"));
    out.price_per_kwh = non_negative(json_util::safe_double(root, "price_per_kwh"));
    out.watts = get_cost_watts();
    if (const json* prices = json_util::find_object(root, "price_per_kg")) {
        for (auto it = prices->begin(); it != prices->end(); ++it) {
            const double v = non_negative(json_util::as_double(it.value()));
            if (v > 0.0) {
                out.price_per_kg[helix::print_cost::material_key(it.key())] = v;
            }
        }
    }
    return out;
}

std::string SettingsManager::get_cost_currency() const {
    const std::string code = json_util::safe_string(cost_root(), "currency");
    return code.empty() ? std::string("USD") : code;
}

void SettingsManager::set_cost_currency(const std::string& code) {
    json root = cost_root();
    root["currency"] = code;
    save_cost_root(root);
}

double SettingsManager::get_cost_price_per_kg(const std::string& material) const {
    const json root = cost_root();
    if (material.empty()) {
        return non_negative(json_util::safe_double(root, "default_price_per_kg"));
    }
    const json* prices = json_util::find_object(root, "price_per_kg");
    return prices ? non_negative(json_util::safe_double(
                        *prices, helix::print_cost::material_key(material).c_str()))
                  : 0.0;
}

void SettingsManager::set_cost_price_per_kg(const std::string& material, double price) {
    json root = cost_root();
    if (material.empty()) {
        root["default_price_per_kg"] = non_negative(price);
    } else {
        if (!root["price_per_kg"].is_object()) {
            root["price_per_kg"] = json::object();
        }
        root["price_per_kg"][helix::print_cost::material_key(material)] = non_negative(price);
    }
    save_cost_root(root);
}

double SettingsManager::get_cost_watts() const {
    Config* config = Config::get_instance();
    return non_negative(config->get<double>(config->df() + kCostWattsKey, 0.0));
}

void SettingsManager::set_cost_watts(double watts) {
    Config* config = Config::get_instance();
    config->set<double>(config->df() + kCostWattsKey, non_negative(watts));
    config->save();
}

double SettingsManager::get_cost_price_per_kwh() const {
    return non_negative(json_util::safe_double(cost_root(), "price_per_kwh"));
}

void SettingsManager::set_cost_price_per_kwh(double price) {
    json root = cost_root();
    root["price_per_kwh"] = non_negative(price);
    save_cost_root(root);
}

// Chamber Assignment

std::string SettingsManager::get_chamber_heater_assignment() const {
    return chamber_heater_assignment_;
}

void SettingsManager::set_chamber_heater_assignment(const std::string& value) {
    chamber_heater_assignment_ = value;
    spdlog::info("[SettingsManager] set_chamber_heater_assignment({})", value);
    Config* config = Config::get_instance();
    config->set<std::string>(config->df() + wizard::CHAMBER_HEATER, value);
    config->save();
}

std::string SettingsManager::get_chamber_sensor_assignment() const {
    return chamber_sensor_assignment_;
}

void SettingsManager::set_chamber_sensor_assignment(const std::string& value) {
    chamber_sensor_assignment_ = value;
    spdlog::info("[SettingsManager] set_chamber_sensor_assignment({})", value);
    Config* config = Config::get_instance();
    config->set<std::string>(config->df() + wizard::CHAMBER_SENSOR, value);
    config->save();
}

// Barcode Scanner Settings

std::string SettingsManager::get_scanner_device_id() const {
    return scanner_device_id_;
}

void SettingsManager::set_scanner_device_id(const std::string& vendor_product) {
    spdlog::info("[SettingsManager] set_scanner_device_id({})", vendor_product);
    scanner_device_id_ = vendor_product;
    Config* config = Config::get_instance();
    config->set<std::string>("/scanner/usb_vendor_product", vendor_product);
    config->save();
}

std::string SettingsManager::get_scanner_device_name() const {
    return scanner_device_name_;
}

void SettingsManager::set_scanner_device_name(const std::string& name) {
    spdlog::info("[SettingsManager] set_scanner_device_name({})", name);
    scanner_device_name_ = name;
    Config* config = Config::get_instance();
    config->set<std::string>("/scanner/usb_device_name", name);
    config->save();
}

std::string SettingsManager::get_scanner_bt_address() const {
    return scanner_bt_address_;
}

void SettingsManager::set_scanner_bt_address(const std::string& address) {
    spdlog::info("[SettingsManager] set_scanner_bt_address({})", address);
    scanner_bt_address_ = address;
    Config* config = Config::get_instance();
    config->set<std::string>("/scanner/bt_address", address);
    config->save();
}

std::string SettingsManager::get_scanner_camera() const {
    return scanner_camera_;
}

void SettingsManager::set_scanner_camera(const std::string& webcam_name) {
    spdlog::info("[SettingsManager] set_scanner_camera('{}')", webcam_name);
    scanner_camera_ = webcam_name;
    Config* config = Config::get_instance();
    config->set<std::string>("/scanner/camera", webcam_name);
    config->save();
}

std::string SettingsManager::get_scanner_keymap() const {
    return scanner_keymap_;
}

void SettingsManager::set_scanner_keymap(const std::string& keymap) {
    if (keymap != "qwerty" && keymap != "qwertz" && keymap != "azerty") {
        spdlog::warn("[SettingsManager] set_scanner_keymap: rejecting invalid value '{}'", keymap);
        return;
    }
    spdlog::info("[SettingsManager] set_scanner_keymap({})", keymap);
    scanner_keymap_ = keymap;
    Config* config = Config::get_instance();
    config->set<std::string>("/scanner/keymap", keymap);
    config->save();
}
