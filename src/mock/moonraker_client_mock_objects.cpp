// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/text_io.h"
#include "env_knobs.h"
#include "json_utils.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock_internal.h"
#include "printer_discovery.h"
#include "timelapse_host_mock.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <string>
#include <string_view>

namespace helix::sim {

MockFilamentSensorEnvState mock_filament_sensor_env_state(const std::string& short_name) {
    MockFilamentSensorEnvState out;
    // A U1 head whose spool ran out at its port (HELIX_MOCK_U1_EMPTY_PORTS) has
    // no filament at its toolhead switch either: a runout empties both.
    if (const char* ports = std::getenv("HELIX_MOCK_U1_EMPTY_PORTS")) {
        for (const char* c = ports; *c != '\0'; ++c) {
            if (*c >= '0' && *c <= '9' && short_name == std::string("e") + *c + "_filament") {
                out.filament_detected = false;
            }
        }
    }
    const char* env = std::getenv("HELIX_MOCK_FILAMENT_STATE");
    if (!env) {
        return out;
    }
    std::string_view rest(env);
    while (!rest.empty()) {
        const size_t comma = rest.find(',');
        const std::string_view token = rest.substr(0, comma);
        rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
        const size_t colon = token.find(':');
        if (colon == std::string_view::npos || token.substr(0, colon) != short_name) {
            continue;
        }
        const std::string_view state = token.substr(colon + 1);
        if (state == "disabled") {
            out.enabled = false;
        } else {
            out.filament_detected = state != "empty" && state != "0" && state != "false";
        }
    }
    return out;
}

std::vector<std::string> mock_padded_macro_names() {
    std::vector<std::string> names;
    if (const char* v = std::getenv("HELIX_MOCK_MACRO_COUNT"); v && *v) {
        const int want = atoi(v);
        for (int i = 0; i < want; i++) {
            names.push_back(fmt::format("MOCK_MACRO_{:03d}", i));
        }
    }
    return names;
}

} // namespace helix::sim

namespace mock_internal {

static bool is_mock_kalico() {
    return helix::env_flag("HELIX_MOCK_KALICO");
}

// Snapmaker's firmware refuses PID calibration of the U1's bed.
static json pid_lock_configfile_sections(const MoonrakerClientMock* self) {
    if (self->get_printer_type() != MoonrakerClientMock::PrinterType::SNAPMAKER_U1) {
        return json::object();
    }
    return {{"heater_bed", {{"allow_pid_calibrate", false}}}};
}

// Configfile sections for the resolved chamber heater, so
// TemperatureController::ensure_limits sees a real ceiling in --test.
// VENDOR_OK: the mock simulates a dragonbreath-equipped printer; the 75 C
// configfile ceiling is part of that vendor simulation (mirror of the schema
// knowledge in chamber_heater_backend_dragonbreath.cpp). Empty when the
// resolved chamber heater runs no backend that reports one.
//
// A chamber cooling-fan thermostat carries its configured resting target, the
// value M141 S0 parks the fan at and the marker the live resting-read keys on:
// 35 C is the K2's stock chamber_fan target_temp (captured live in
// docs/devel/CHAMBER_HEATER.md's verification log).
static json chamber_heater_configfile_sections(const MoonrakerClientMock* self) {
    json sections = json::object();
    const auto hw = self->hardware();
    if (hw.has_chamber_heater() && hw.chamber_heater_backend_id() == "dragonbreath") {
        sections[hw.chamber_heater_name()] = {{"max_temp", 75.0}};
    }
    const auto& objects = hw.printer_objects();
    const std::string chamber_fan = "temperature_fan chamber_fan";
    if (std::find(objects.begin(), objects.end(), chamber_fan) != objects.end()) {
        sections[chamber_fan] = {{"target_temp", mock_internal::kMockK2ChamberFanRestingC}};
    }
    return sections;
}

// The toolchanger persona's calibration macro, as klipper-toolchanger's
// example config defines it. Its description: is what the Tool Offsets
// panel shows as the instruction text, read through MacroParamCache like
// every other macro description; empty when the printer has no toolchanger,
// as the object list then has no such macro either.
static json toolchanger_configfile_sections(const MoonrakerClientMock* self) {
    json sections = json::object();
    if (self->hardware().has_tool_changer() && !MoonrakerClientMock::Impl::mock_vrtx_selected()) {
        sections["gcode_macro CALIBRATE_TOOL_OFFSETS"] = {
            {"gcode", "_CALIBRATE_TOOL_OFFSETS_IMPL"},
            {"description",
             "Measures every tool's XYZ offset on the nozzle sensor. Clean all nozzles first."}};
    }
    sections.merge_patch(self->impl().medusa_config_sections());
    if (self->impl().is_mock_indx()) {
        sections.merge_patch(self->impl().indx_config_sections());
    }
    // Every tool has its own [extruderN] heater section, as a real toolchanger's config
    // does; the nozzle size reads each head's diameter from it.
    if (self->impl().is_mock_toolchanger() || self->impl().is_mock_medusahc()) {
        const int tools = self->impl().is_mock_medusahc()
                              ? MoonrakerClientMock::Impl::medusa_tool_count()
                              : MoonrakerClientMock::Impl::toolchanger_tool_count();
        for (int t = 1; t < tools; ++t) {
            sections["extruder" + std::to_string(t)] = {
                {"min_temp", self->impl().get_extruder_min_temp()},
                {"max_temp", self->impl().get_extruder_max_temp()},
                {"min_extrude_temp", self->impl().get_extruder_min_extrude_temp()},
                {"nozzle_diameter", 0.4}};
        }
    }
    if (self->impl().has_toolchanger_tool_fans()) {
        // Klipper keys configfile.settings sections lowercased.
        for (int t = 0; t < MoonrakerClientMock::Impl::toolchanger_tool_count(); ++t) {
            sections[helix::text_io::to_lower("heater_fan " +
                                              mock_internal::toolchanger_hotend_fan(t))] = {
                {"heater", t == 0 ? std::string("extruder") : "extruder" + std::to_string(t)},
                {"fan_speed", mock_internal::toolchanger_hotend_fan_speed(t)}};
        }
    }
    return sections;
}

// configfile sections of the Z-Mod persona's door buttons. Z-Mod's own config
// prompts on release ("Front Door is Open!") and clears the prompt on press, so
// the printer announces a door opening itself.
static json input_button_configfile_sections(const MoonrakerClientMock* self) {
    json sections = json::object();
    if (self->impl().get_printer_type() == helix::mock::PrinterType::FLASHFORGE_CREATOR5_ZMOD) {
        for (const char* door : {"frontDoor", "topDoor"}) {
            sections[std::string("gcode_button ") + door] = {
                {"pin", "!PB0"},
                {"press_gcode", "\nRESPOND TYPE=command MSG=action:prompt_end"},
                {"release_gcode", "\nRESPOND TYPE=command MSG=action:prompt_begin Door is Open!"}};
        }
    }
    return sections;
}

// configfile section of stock FlashForge's [pa_adjust] (creator5_zmod persona).
// It has no status object, so this section is the only sign of it.
static json pa_adjust_configfile_sections(const MoonrakerClientMock* self) {
    json sections = json::object();
    if (self->impl().get_printer_type() == helix::mock::PrinterType::FLASHFORGE_CREATOR5_ZMOD) {
        sections["pa_adjust"] = json::object();
    }
    return sections;
}

// configfile sections of the led_effect objects populate_capabilities()
// lists; empty for a persona that omits them.
static json led_effect_configfile_sections(const MoonrakerClientMock* self) {
    json sections = json::object();
    if (helix::mock::descriptor(self->impl().get_printer_type()).omit &
        helix::mock::default_object::kLedEffects) {
        return sections;
    }
    sections["led_effect breathing"] = {
        {"leds", "neopixel:chamber_light"}, {"autostart", "false"}, {"frame_rate", "24"}};
    sections["led_effect fire_comet"] = {
        {"leds", "neopixel:chamber_light (1-10)"}, {"autostart", "false"}, {"frame_rate", "24"}};
    sections["led_effect rainbow"] = {
        {"leds", "neopixel:status_led"}, {"autostart", "false"}, {"frame_rate", "24"}};
    sections["led_effect static_white"] = {
        {"leds", "neopixel:chamber_light"}, {"autostart", "false"}, {"frame_rate", "24"}};
    return sections;
}

// LED effect status from the mock's enabled-effect set. Shared by the query
// and subscribe handlers so both answer the same question the same way.
static void append_led_effect_status(json& status_obj, const json& objects,
                                     const MoonrakerClientMock* self) {
    for (auto it = objects.begin(); it != objects.end(); ++it) {
        if (it.key().rfind("led_effect ", 0) == 0) {
            status_obj[it.key()] = {{"enabled", self->impl().led_effect_enabled(it.key())},
                                    {"run_complete", false},
                                    {"frame_rate", 24.0}};
        }
    }
}

json get_mock_gcode_macro_config(helix::mock::PrinterType type) {
    json cfg;
    const auto padded = helix::sim::mock_padded_macro_names();
    for (size_t i = 0; i < padded.size(); i++) {
        json& entry = cfg["gcode_macro " + padded[i]];
        entry["gcode"] = "G28";
        if (i % 3 == 0) {
            entry["description"] = "Padded mock macro with a description long enough to wrap "
                                   "onto a second line of its row";
        }
    }
    cfg["gcode_macro clean_nozzle"] = {
        {"gcode", "{% set PURGE_LEN = params.PURGE_LEN|default(10)|float %}\n"
                  "{% set PURGE_TEMP = params.PURGE_TEMP|default(240)|int %}\nG1 ..."},
        {"description", "Wipe and purge the nozzle using the brush at the rear of the bed, "
                        "with configurable purge length and temperature"},
        {"variable_start_x", "265"},
        {"variable_start_y", "298"},
        {"variable_wipe_qty", "4"}};
    cfg["gcode_macro print_start"] = {
        {"gcode", "{% set BED_TEMP = params.BED_TEMP|default(60)|float %}\n"
                  "{% set EXTRUDER_TEMP = params.EXTRUDER_TEMP|default(190)|float %}\n"
                  "G28\nM190 S{BED_TEMP}"},
        {"description", "Home, heat bed and nozzle, then start printing"}};
    cfg["gcode_macro start_print"] = {
        {"gcode", "{% set BED_TEMP = params.BED_TEMP|default(60)|float %}\n"
                  "{% set EXTRUDER_TEMP = params.EXTRUDER_TEMP|default(200)|float %}\n"
                  "{% set CHAMBER_TEMP = params.CHAMBER_TEMP|default(0)|float %}\nG28"},
        {"description", "Full print start sequence: homes all axes, heats bed to target, "
                        "waits for chamber soak if specified, performs QGL and adaptive bed "
                        "mesh, then heats nozzle and primes"}};
    // Wrappers every mock file runs: Klipper gives each listed macro a body.
    cfg["gcode_macro g28"] = {{"rename_existing", "G28.1"}, {"gcode", "G28.1 {rawparams}"}};
    cfg["gcode_macro set_print_stats_info"] = {{"rename_existing", "SET_PRINT_STATS_INFO_BASE"},
                                               {"gcode", "SET_PRINT_STATS_INFO_BASE {rawparams}"}};
    cfg["gcode_macro pause"] = {{"gcode", "SAVE_GCODE_STATE\nBASE_PAUSE"}};
    cfg["gcode_macro resume"] = {{"gcode", "RESTORE_GCODE_STATE\nBASE_RESUME"}};
    cfg["gcode_macro cancel_print"] = {{"gcode", "TURN_OFF_HEATERS\nCANCEL_PRINT_BASE"},
                                       {"description", "Cancel print and turn off heaters"}};
    cfg["gcode_macro end_print"] = {{"gcode", "G91\nG1 Z5\nG90\nTURN_OFF_HEATERS"}};
    cfg["gcode_macro load_filament"] = {
        {"gcode", "{% set TEMP = params.TEMP|default(220)|int %}\n"
                  "{% set SPEED = params.SPEED|default(300)|int %}\nM109 S{TEMP}"},
        {"description", "Heat nozzle and load filament"}};
    cfg["gcode_macro unload_filament"] = {{"gcode",
                                           "{% set TEMP = params.TEMP|default(220)|int %}\n"
                                           "M109 S{TEMP}\nG1 E-50 F300"}};
    if (helix::mock::timelapse_helix_macros_loaded()) {
        // As the pack ships it: no brush position.
        cfg["gcode_macro HELIX_CLEAN_NOZZLE"] = {
            {"gcode", "{% if brush_x >= 0 %}G0 X{brush_x}{% else %}G1 E-2{% endif %}"},
            {"variable_brush_x", "-1"},
            {"variable_brush_y", "-1"}};
    }
    if (type == helix::mock::PrinterType::FLASHFORGE_CREATOR5_ZMOD) {
        // Z-Mod's own (ghzserg/z_c5pro base.cfg): with no T it mounts and purges T0.
        cfg["gcode_macro PURGE_FILAMENT"] = {{"gcode",
                                              "{% set t = params.T|default(0)|int %}\n"
                                              "{% set trash = params.TRASH|default(0)|int %}\n"
                                              "_T_IN T={t}\n"
                                              "{% set speed = params.SPEED|default(450)|int %}\n"
                                              "G1 E25 F{speed}"}};
    }
    return cfg;
}

json get_mock_accel_config() {
    return {{"adxl345", json::object()}, {"resonance_tester", json::object()}};
}

std::string mock_probe_type(helix::mock::PrinterType type) {
    const char* probe_env = std::getenv("HELIX_MOCK_PROBE_TYPE");
    if (probe_env && probe_env[0]) {
        return probe_env;
    }
    if (helix::mock::inherits_default(type, helix::mock::default_object::CARTOGRAPHER)) {
        return "cartographer";
    }
    const std::string_view own = helix::mock::descriptor(type).probe;
    return own.empty() ? "none" : std::string(own);
}

namespace {
// A probe's saved calibration sections, as SAVE_CONFIG writes them.
json probe_saved_sections(helix::mock::PrinterType type) {
    json cfg = json::object();
    if (mock_probe_type(type) == "cartographer") {
        // The scan model its status names as current_model: a calibrated scan.
        cfg["cartographer scan_model default"] = {{"z_offset", "0.000"}};
    }
    return cfg;
}
} // namespace

json get_mock_probe_config(helix::mock::PrinterType type) {
    const std::string probe_type = mock_probe_type(type);

    json cfg = json::object();
    if (probe_type == "none") {
        return cfg;
    }
    if (probe_type == "cartographer") {
        cfg["cartographer"] = {{"z_offset", "0.000"}, {"speed", "5"}};
        cfg.merge_patch(probe_saved_sections(type));
    } else if (probe_type == "beacon") {
        // accel_axes_map is what a Beacon with its onboard accelerometer configures.
        cfg["beacon"] = {{"z_offset", "0.000"}, {"speed", "5"}, {"accel_axes_map", "x,y,z"}};
    } else if (probe_type == "bltouch") {
        cfg["bltouch"] = {
            {"z_offset", "-1.850"}, {"x_offset", "-40.0"}, {"y_offset", "-10.0"}, {"speed", "5"}};
    } else if (probe_type == "loadcell") {
        // Status reports z_offset: null for this one — the config is the only
        // place the persisted offset exists.
        cfg["probe"] = {{"z_offset", "-0.185"}, {"speed", "5"}};
    } else if (probe_type == "eddy_ng") {
        cfg["probe_eddy_ng btt_eddy"] = {{"x_offset", "0"}, {"y_offset", "25"}};
    } else if (probe_type == "load_cell_probe") {
        cfg["load_cell_probe"] = {{"z_offset", "0.000"}, {"speed", "5"}};
    } else {
        // tap, klicky, standard, ... → generic [probe]
        cfg["probe"] = {{"z_offset", "-0.250"}, {"speed", "5"}};
    }
    return cfg;
}

void register_object_handlers(std::unordered_map<std::string, MethodHandler>& registry) {
    // printer.objects.list - List available printer objects
    // When Klippy is in STARTUP or ERROR state, Klipper returns JSON-RPC error -32601
    registry["printer.objects.list"] =
        [](MoonrakerClientMock* self, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        auto klippy = self->impl().get_klippy_state();

        // When Klippy is not ready (STARTUP/ERROR), Klipper returns Method not found
        if (klippy == MoonrakerClientMock::KlippyState::STARTUP ||
            klippy == MoonrakerClientMock::KlippyState::ERROR) {
            spdlog::debug("[MoonrakerClientMock] printer.objects.list: Klippy not ready, "
                          "returning error -32601");
            if (error_cb) {
                MoonrakerError err;
                err.code = -32601;
                err.message = "Method not found";
                error_cb(err);
            }
            return true;
        }

        // Build the object list from the mock's discovered hardware
        // This mirrors what populate_capabilities() populates
        const auto& hw = self->hardware();
        json objects = json::array();
        for (const auto& obj : hw.printer_objects()) {
            objects.push_back(obj);
        }

        spdlog::debug("[MoonrakerClientMock] printer.objects.list: returning {} objects",
                      objects.size());

        if (success_cb) {
            json response = {{"result", {{"objects", objects}}}};
            success_cb(response);
        }
        return true;
    };

    // server.gcode_store - Only what clients sent; no answers
    registry["server.gcode_store"] =
        [](MoonrakerClientMock* self, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        json entries = json::array();
        for (const auto& script : self->gcode_script_history()) {
            entries.push_back({{"message", script}, {"time", 0.0}, {"type", "command"}});
        }
        if (success_cb) {
            success_cb({{"result", {{"gcode_store", entries}}}});
        }
        return true;
    };

    // printer.gcode.help - The registered commands that carry a description
    registry["printer.gcode.help"] =
        [](MoonrakerClientMock* self, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        static const std::pair<const char*, const char*> kCommands[] = {
            {"ACCEPT", "Accept the current Z position"},
            {"ABORT", "Abort manual Z probing tool"},
            {"TESTZ", "Move to new Z height"},
            {"PROBE_CALIBRATE", "Calibrate the probe's z_offset"},
            {"PROBE_ACCURACY", "Probe Z-height accuracy at current XY position"},
            {"Z_OFFSET_APPLY_PROBE", "Adjust the probe's z_offset"},
            {"Z_ENDSTOP_CALIBRATE", "Calibrate a Z endstop"},
            {"Z_OFFSET_APPLY_ENDSTOP", "Adjust the z endstop_position"},
            {"SET_GCODE_OFFSET", "Set a virtual offset to g-code positions"},
            {"SAVE_CONFIG", "Overwrite config file and restart"},
            {"RESPOND", "Echo the message prepended with a prefix"},
            {"RESTART", "Reload config file and restart host software"},
            {"FIRMWARE_RESTART", "Restart firmware, host, and reload config"},
        };
        json commands = json::object();
        for (const auto& [name, desc] : kCommands) {
            if (!self->impl().is_gcode_command_unregistered(name)) {
                commands[name] = desc;
            }
        }
        if (self->impl().get_printer_type() == MoonrakerClientMock::PrinterType::CREALITY_K2_PLUS) {
            commands["SET_NOZZLE_DIAMETER"] = "Set the nozzle diameter";
        }
        if (self->impl().is_mock_cfs() && std::getenv("HELIX_MOCK_CFS_FORK") != nullptr) {
            commands["NOZZLE_CLEAN"] = "Clean the nozzle; RETURN=1 comes back afterwards";
        }
        if (self->impl().is_mock_afc_rig()) {
            // The AFC DEV lane commands the AFC mock answers.
            commands["AFC_SET_SPOOL_TEMP"] = "Set spool temperatures for a lane";
            commands["SET_FILAMENT_INFO"] = "Sets filament vendor and name for a lane";
        }
        if (success_cb) {
            success_cb(json{{"result", commands}});
        }
        return true;
    };

    // printer.objects.query - Query printer object state
    registry["printer.objects.query"] =
        [](MoonrakerClientMock* self, const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        (void)error_cb;
        json status_obj = json::object();
        // Volume the persona reports through configfile settings and toolhead.
        const auto& persona = helix::mock::descriptor(self->impl().get_printer_type());
        const auto axis_max = persona.axis_max;
        const auto axis_min = persona.axis_min;

        if (const json* objects_field = helix::json_util::find_member(params, "objects")) {
            const json& objects = *objects_field;

            // webhooks state
            if (objects.contains("webhooks")) {
                auto klippy = self->impl().get_klippy_state();
                std::string state_str = "ready";
                switch (klippy) {
                case MoonrakerClientMock::KlippyState::STARTUP:
                    state_str = "startup";
                    break;
                case MoonrakerClientMock::KlippyState::SHUTDOWN:
                    state_str = "shutdown";
                    break;
                case MoonrakerClientMock::KlippyState::ERROR:
                    state_str = "error";
                    break;
                default:
                    break;
                }
                status_obj["webhooks"] = {{"state", state_str}};
            }

            // Each queried extruder's live target, as a heater's owner reads it back.
            for (const auto& [name, fields] : objects.items()) {
                (void)fields;
                if (name == "extruder") {
                    status_obj[name] = {{"target", self->impl().extruder_target()}};
                } else if (name.size() > 8 && name.rfind("extruder", 0) == 0) {
                    const int index =
                        helix::text_io::parse_leading<int>(name.substr(8)).value_or(-1);
                    if (index >= 1) {
                        status_obj[name] = {
                            {"target", self->impl().secondary_extruder_target(index)}};
                    }
                }
            }

            // print_stats (for get_print_state)
            if (objects.contains("print_stats")) {
                // Use get_print_phase to derive print state string
                auto phase = self->impl().get_print_phase();
                std::string state_str = "standby";
                switch (phase) {
                case MoonrakerClientMock::MockPrintPhase::IDLE:
                    state_str = "standby";
                    break;
                case MoonrakerClientMock::MockPrintPhase::PREHEAT:
                case MoonrakerClientMock::MockPrintPhase::PRINTING:
                    state_str = "printing";
                    break;
                case MoonrakerClientMock::MockPrintPhase::PAUSED:
                    state_str = "paused";
                    break;
                case MoonrakerClientMock::MockPrintPhase::COMPLETE:
                    state_str = "complete";
                    break;
                case MoonrakerClientMock::MockPrintPhase::CANCELLED:
                    state_str = "cancelled";
                    break;
                case MoonrakerClientMock::MockPrintPhase::ERROR:
                    state_str = "error";
                    break;
                }
                status_obj["print_stats"] = {{"state", state_str}};
            }

            // configfile (for update_safety_limits_from_printer + input shaper config)
            if (objects.contains("configfile")) {
                // Build config section with input_shaper if configured
                json config_section = {{"printer", {{"kinematics", self->impl().kinematics()}}}};

                // Accelerometer. The subscribe handler below and
                // populate_capabilities() both already report it; without it
                // here the query handler was the odd one out, so the discovery
                // sequence saw a printer with no accelerometer.
                config_section.merge_patch(get_mock_accel_config());

                if (self->impl().is_input_shaper_configured()) {
                    config_section["input_shaper"] = self->impl().build_input_shaper_config();
                }

                // Bed screws. PrinterDiscovery detects the capability from
                // `config` (the section has no get_status(), so it never appears
                // in objects/list), while the screws-tilt panel reads the thread
                // from `settings`. The mock needs both or --test can't reach the
                // panel at all.
                config_section["screws_tilt_adjust"] = {{"screw_thread", kMockScrewThread},
                                                        {"speed", "50"},
                                                        {"horizontal_move_z", "10"}};

                config_section.merge_patch(led_effect_configfile_sections(self));

                // Gcode macro templates for param detection testing
                config_section.merge_patch(
                    get_mock_gcode_macro_config(self->impl().get_printer_type()));

                // Probe section — where ProbeSensorManager::on_discovered()
                // reads z_offset from on the real discovery path.
                config_section.merge_patch(get_mock_probe_config(self->impl().get_printer_type()));

                // Build extruder settings based on HELIX_MOCK_KALICO env var
                json extruder_settings = {
                    {"min_temp", self->impl().get_extruder_min_temp()},
                    {"max_temp", self->impl().get_extruder_max_temp()},
                    {"min_extrude_temp", self->impl().get_extruder_min_extrude_temp()},
                    {"nozzle_diameter", self->impl().extruder_nozzle_diameter()}};
                extruder_settings.update(helix::mock::kMockExtruderDrive);
                if (is_mock_kalico() && self->impl().kalico_extruder_control() == "mpc") {
                    extruder_settings["control"] = "mpc";
                    extruder_settings["heater_power"] = 50.0;
                    if (!self->impl().extruder_cooling_fan().empty()) {
                        extruder_settings["cooling_fan"] = self->impl().extruder_cooling_fan();
                    }
                } else {
                    extruder_settings["control"] = "pid";
                    extruder_settings["pid_kp"] = 22.865;
                    extruder_settings["pid_ki"] = 1.292;
                    extruder_settings["pid_kd"] = 101.178;
                }

                // A probe used as the Z endstop reports null; see
                // set_stepper_z_endstop_null().
                json stepper_z_settings = {
                    {"position_min", axis_min.z},
                    {"position_max", axis_max.z},
                    {"position_endstop", self->impl().stepper_z_position_endstop()}};

                status_obj["configfile"] = {
                    {"settings",
                     {{"printer",
                       {{"max_velocity", 500.0},
                        {"max_accel", 10000.0},
                        // Same kinematics the config payload reports, so a
                        // settings reader (belt hardware detect) and a config
                        // reader (bed moves detection) see the same machine.
                        {"kinematics", self->impl().kinematics()}}},
                      {"stepper_x",
                       {{"position_min", axis_min.x},
                        {"position_max", axis_max.x},
                        {"rotation_distance", 40.0},
                        {"full_steps_per_rotation", 200}}},
                      {"stepper_y",
                       {{"position_min", axis_min.y},
                        {"position_max", axis_max.y},
                        {"rotation_distance", 40.0},
                        {"full_steps_per_rotation", 200}}},
                      {"stepper_z", stepper_z_settings},
                      {"extruder", extruder_settings},
                      // Resonance sweep bounds — the input shaper collector
                      // reads these to scale sweep progress to the range this
                      // printer will actually test.
                      {"resonance_tester", self->impl().resonance_tester_settings()},
                      // Bed screw geometry — the screws-tilt panel reads
                      // screw_thread from here to size its level tolerance,
                      // and counts the screwN entries for its intro. The
                      // screws match MockScrewsTiltState's.
                      {"screws_tilt_adjust",
                       {{"screw_thread", kMockScrewThread},
                        {"screw1", {30.0, 30.0}},
                        {"screw1_name", "front_left"},
                        {"screw2", {200.0, 30.0}},
                        {"screw2_name", "front_right"},
                        {"screw3", {200.0, 200.0}},
                        {"screw3_name", "rear_right"},
                        {"screw4", {30.0, 200.0}},
                        {"screw4_name", "rear_left"},
                        {"speed", 50.0},
                        {"horizontal_move_z", 10.0}}},
                      // [respond]: the mock answers RESPOND as Klipper's module does.
                      {"respond", {{"default_type", "echo"}, {"default_prefix", "echo:"}}},
                      {"heater_bed",
                       {{"min_temp", 0.0},
                        {"max_temp", 120.0},
                        {"control", "pid"},
                        {"pid_kp", 73.517},
                        {"pid_ki", 1.132},
                        {"pid_kd", 1194.093}}}}},
                    {"config", config_section}};

                // Chamber heater section (settings + config) — e.g. the
                // dragonbreath trio's max_temp 75 from HELIX_MOCK_OBJECTS.
                const json chamber_sections = chamber_heater_configfile_sections(self);
                status_obj["configfile"]["settings"].merge_patch(chamber_sections);
                // Klipper lists every gcode_macro in settings too, with its gcode
                // text; the macro call-graph analyzers read them from there.
                status_obj["configfile"]["settings"].merge_patch(
                    get_mock_gcode_macro_config(self->impl().get_printer_type()));
                // A probe's saved calibration, which the Calibration hub reads from settings.
                status_obj["configfile"]["settings"].merge_patch(
                    probe_saved_sections(self->impl().get_printer_type()));
                status_obj["configfile"]["settings"].merge_patch(self->impl().skew_sections());
                const json skip_sections = self->impl().skip_wrapper_sections();
                status_obj["configfile"]["settings"].merge_patch(skip_sections);
                status_obj["configfile"]["settings"].merge_patch(
                    self->impl().awd_stepper_sections());
                status_obj["configfile"]["config"].merge_patch(skip_sections);
                status_obj["configfile"]["config"].merge_patch(chamber_sections);
                status_obj["configfile"]["settings"].merge_patch(
                    pid_lock_configfile_sections(self));
                for (const auto& [name, settings] : self->impl().extra_config_settings().items()) {
                    status_obj["configfile"]["settings"][name] = settings;
                }
                const json toolchanger_sections = toolchanger_configfile_sections(self);
                status_obj["configfile"]["settings"].merge_patch(toolchanger_sections);
                status_obj["configfile"]["config"].merge_patch(toolchanger_sections);
                status_obj["configfile"]["settings"].merge_patch(
                    self->impl().m1d_config_sections(/*as_settings=*/true));
                status_obj["configfile"]["config"].merge_patch(
                    self->impl().m1d_config_sections(/*as_settings=*/false));
                status_obj["configfile"]["config"].merge_patch(
                    input_button_configfile_sections(self));
                status_obj["configfile"]["config"].merge_patch(
                    helix::mock::mock_temperature_sensor_config(self->hardware().sensors()));
                status_obj["configfile"]["config"].merge_patch(pa_adjust_configfile_sections(self));
                status_obj["configfile"]["settings"].merge_patch(
                    pa_adjust_configfile_sections(self));
                const json reforge_sections = self->impl().reforge_afc_config_sections();
                status_obj["configfile"]["settings"].merge_patch(reforge_sections);
                status_obj["configfile"]["config"].merge_patch(reforge_sections);
                const json afc_sections = self->impl().afc_rig_config_sections();
                status_obj["configfile"]["settings"].merge_patch(afc_sections);
                status_obj["configfile"]["config"].merge_patch(afc_sections);
                status_obj["configfile"]["settings"].merge_patch(
                    self->impl().happy_hare_config_sections());

                // Whether a SAVE_CONFIG is owed, and for what. Klipper publishes
                // these on configfile itself, not under settings/config, and
                // anything routed through configfile.set() - here
                // SAVE_TOOL_PARAMETER - sets them.
                status_obj["configfile"]["save_config_pending"] =
                    self->impl().save_config_pending();
                status_obj["configfile"]["save_config_pending_items"] =
                    self->impl().save_config_pending_items();

                // [bed_mesh] probe_count — the print-start collector's
                // entry-time query reads this to size the mesh denominator.
                if (const auto* probe_count = self->impl().config_bed_mesh_probe_count()) {
                    status_obj["configfile"]["settings"]["bed_mesh"] = {
                        {"probe_count", json::array({probe_count->first, probe_count->second})}};
                }
            }

            // bed_mesh (stored profiles, read around a mesh calibration)
            if (objects.contains("bed_mesh")) {
                status_obj["bed_mesh"] = self->impl().bed_mesh_status();
            }

            // toolhead (for get_machine_limits)
            if (objects.contains("toolhead")) {
                status_obj["toolhead"] = {
                    {"max_velocity", 500.0},
                    {"max_accel", 10000.0},
                    {"max_accel_to_decel", 5000.0},
                    {"square_corner_velocity", 5.0},
                    {"max_z_velocity", 40.0},
                    {"max_z_accel", 1000.0},
                    {"position", {0.0, 0.0, 0.0, 0.0}},
                    {"axis_minimum", mock_internal::toolhead_axis_minimum(persona)},
                    {"axis_maximum", mock_internal::toolhead_axis_maximum(persona)},
                    {"homed_axes", self->impl().get_homed_axes()},
                    {"extruder", self->impl().toolhead_extruder()}};
            }

            self->impl().append_m1d_status(status_obj, objects);
            if (objects.contains("load_cell_probe") && self->impl().has_load_cell_probe()) {
                status_obj["load_cell_probe"] = self->impl().load_cell_status();
            }

            // stepper_enable (for motors_enabled state - immediate response to M84)
            if (objects.contains("stepper_enable")) {
                bool enabled = self->impl().are_motors_enabled();
                status_obj["stepper_enable"] = {{"steppers",
                                                 {{"stepper_x", enabled},
                                                  {"stepper_y", enabled},
                                                  {"stepper_z", enabled},
                                                  {"extruder", enabled}}}};
            }

            // idle_timeout (for printer activity state)
            if (objects.contains("idle_timeout")) {
                // Derive state from print phase and idle_timeout_triggered:
                // - "Printing" when active print in progress
                // - "Idle" when idle timeout has triggered
                // - "Ready" when active but not printing
                std::string idle_state;
                auto phase = self->impl().get_print_phase();
                if (phase == MoonrakerClientMock::MockPrintPhase::PRINTING ||
                    phase == MoonrakerClientMock::MockPrintPhase::PREHEAT) {
                    idle_state = "Printing";
                } else if (self->impl().is_idle_timeout_triggered()) {
                    idle_state = "Idle";
                } else {
                    idle_state = "Ready";
                }
                status_obj["idle_timeout"] = {{"state", idle_state}};
            }

            // MedusaHC (HELIX_MOCK_AMS=medusahc[-ktc|-tn]). Emitted only for
            // the objects this variant actually ships, so a consumer that reads
            // the wrong schema finds nothing rather than a convenient default.
            if (objects.contains("medusahc")) {
                if (auto medusa = self->impl().medusa_status_json(); !medusa.empty()) {
                    status_obj["medusahc"] = medusa;
                }
            }
            const auto medusa_macros = self->impl().medusa_macro_status_json();
            for (const auto& [name, value] : medusa_macros.items()) {
                if (objects.contains(name)) {
                    status_obj[name] = value;
                }
            }
            // CFS (HELIX_MOCK_AMS=cfs): the `box` frame a fresh read gets, as the
            // Communication Test asks for it.
            if (objects.contains("box") && self->impl().is_mock_cfs()) {
                status_obj["box"] = self->impl().cfs_box_status_json();
            }
            // INDX (HELIX_MOCK_AMS=indx): only the objects asked for.
            if (self->impl().is_mock_indx()) {
                const auto indx = self->impl().indx_status_json();
                for (const auto& [name, value] : indx.items()) {
                    if (objects.contains(name)) {
                        status_obj[name] = value;
                    }
                }
            }
            // OpenAMS (HELIX_MOCK_AMS=openams): the claim query and the
            // subscribe snapshot both read the manager's status.
            if (objects.contains("oams_manager") && self->impl().is_mock_openams()) {
                status_obj["oams_manager"] = self->impl().openams_status_json();
            }
            if (objects.contains("lane_status") && self->impl().is_mock_lane_status()) {
                status_obj["lane_status"] = self->impl().lane_status_json();
            }
            if (objects.contains(MoonrakerClientMock::Impl::kMockLaneTagsObject) &&
                self->impl().is_mock_lane_tags()) {
                status_obj[MoonrakerClientMock::Impl::kMockLaneTagsObject] =
                    self->impl().lane_tags_json();
            }
            self->impl().merge_mock_ams_hardware_status(status_obj, &objects);
            if (objects.contains("save_variables")) {
                const json hh_variables = self->impl().happy_hare_save_variables();
                for (const auto& [key, value] : hh_variables.items()) {
                    status_obj["save_variables"]["variables"][key] = value;
                }
            }
            // multiACE on a U1: both feeder sides at rest, so the backend's
            // first frame carries each head's channel state and Auto loading, and
            // the ACE units with them, so the backend reports every unit at once.
            if (self->impl().is_mock_multiace()) {
                if (objects.contains("ace")) {
                    status_obj["ace"] = self->impl().multiace_status_json();
                }
                if (objects.contains("print_task_config")) {
                    status_obj["print_task_config"] =
                        self->impl().multiace_print_task_config_json();
                }
                if (objects.contains("filament_feed left")) {
                    status_obj["filament_feed left"] = self->impl().u1_feed_side_json(0);
                }
                if (objects.contains("filament_feed right")) {
                    status_obj["filament_feed right"] = self->impl().u1_feed_side_json(2);
                }
            }
            // Z-Mod's colour registry (creator5_zmod persona) and IFS state
            // (HELIX_MOCK_AMS=ifs-jacker).
            if (objects.contains("zmod_color")) {
                status_obj["zmod_color"] = self->impl().zmod_color_status();
            }
            if (objects.contains("zmod_ifs")) {
                if (auto ifs = self->impl().zmod_ifs_status(); !ifs.empty()) {
                    status_obj["zmod_ifs"] = std::move(ifs);
                }
            }
            // Stock FlashForge driver-latch pins (creator5_zmod persona).
            for (const char* pin : {"output_pin enable_pin_tmc_x", "output_pin enable_pin_tmc_y"}) {
                if (objects.contains(pin)) {
                    if (auto st = self->impl().pa_latch_pin_status(pin); !st.empty()) {
                        status_obj[pin] = st;
                    }
                }
            }
            // The U1 defect_detection module's stored config.
            if (objects.contains("defect_detection")) {
                if (auto dd = self->impl().defect_detection_status(); !dd.empty()) {
                    status_obj["defect_detection"] = dd;
                }
            }
            // The ff-vds module's chambers (HELIX_MOCK_FF_VDS).
            if (objects.contains("ff_vds")) {
                if (auto vds = self->impl().ff_vds_status(); !vds.empty()) {
                    status_obj["ff_vds"] = vds;
                }
            }
            // lanetag-klipper (HELIX_MOCK_LANETAG).
            if (objects.contains("lanetag_klipper")) {
                if (auto tags = self->impl().lanetag_status(); !tags.empty()) {
                    status_obj["lanetag_klipper"] = tags;
                }
            }
            // The U1 top module's purifier, which reports the top fitted.
            if (objects.contains("purifier")) {
                if (auto purifier = self->impl().purifier_status(); !purifier.empty()) {
                    status_obj["purifier"] = purifier;
                }
            }
            if (objects.contains("stepper_resonance_calibrate")) {
                if (auto ps = self->impl().phase_stepping_status(); !ps.empty()) {
                    status_obj["stepper_resonance_calibrate"] = ps;
                }
            }
            for (auto it = objects.begin(); it != objects.end(); ++it) {
                if (it.key() != "pin_watch" && it.key().rfind("pin_watch ", 0) != 0) {
                    continue;
                }
                if (auto pw = self->impl().pin_watch_status_json(); !pw.empty()) {
                    status_obj[it.key()] = pw;
                }
            }

            // MCU objects (for discovery - chip type and firmware version)
            for (const auto& [key, val] : objects.items()) {
                if (key == "mcu" || key.rfind("mcu ", 0) == 0) {
                    json mcu_obj = json::object();
                    // Provide mock mcu_constants and mcu_version
                    if (key == "mcu") {
                        mcu_obj["mcu_constants"] = {{"MCU", "stm32f446xx"}};
                        mcu_obj["mcu_version"] = "v0.12.0-155-g4cfa273e";
                    } else {
                        // Secondary MCU (e.g., "mcu EBBCan")
                        mcu_obj["mcu_constants"] = {{"MCU", "stm32g0b1xx"}};
                        mcu_obj["mcu_version"] = "v0.12.0-155-g4cfa273e";
                    }
                    status_obj[key] = mcu_obj;
                }
            }

            // Per-tool objects. Needed here and not only in subscribe: the
            // subscribe snapshot lands before ToolState has built its tool list
            // and is dropped, so ToolState re-asks through this path once the
            // tools exist (ToolState::query_tool_offsets).
            for (auto it = objects.begin(); it != objects.end(); ++it) {
                const std::string& key = it.key();
                if (key.rfind("tool ", 0) != 0) {
                    continue;
                }
                const std::string tool_suffix = key.substr(5); // after "tool "
                int tool_number = 0;
                if (tool_suffix.size() >= 2 && tool_suffix[0] == 'T' &&
                    std::isdigit(static_cast<unsigned char>(tool_suffix[1]))) {
                    tool_number = tool_suffix[1] - '0';
                }
                status_obj[key] = {
                    {"gcode_x_offset", self->impl().tool_offset(tool_number, helix::Axis::X)},
                    {"gcode_y_offset", self->impl().tool_offset(tool_number, helix::Axis::Y)},
                    {"gcode_z_offset", self->impl().tool_offset(tool_number, helix::Axis::Z)}};
            }

            // LED effect objects (enabled state of the SET_LED_EFFECT model)
            append_led_effect_status(status_obj, objects, self);

            // HELIX_MOCK_SKIP_WRAPPERS: the skip flags and leveling `applied`.
            const json wrapper_status = self->impl().skip_wrapper_status();
            for (const auto& [name, status] : wrapper_status.items()) {
                if (objects.contains(name)) {
                    status_obj[name] = status;
                }
            }
            const json layer_pause_status = self->impl().layer_pause_status();
            for (const auto& [name, status] : layer_pause_status.items()) {
                if (objects.contains(name)) {
                    status_obj[name] = status;
                }
            }
            // Held in a local: items() over the returned temporary would outlive it.
            const json led_idle_status = self->impl().led_idle_status();
            for (const auto& [name, status] : led_idle_status.items()) {
                if (objects.contains(name)) {
                    status_obj[name] = status;
                }
            }

            if (self->impl().get_printer_type() ==
                    MoonrakerClientMock::PrinterType::CREALITY_K2_PLUS &&
                objects.contains("extruder")) {
                status_obj["extruder"]["nozzle_diameter"] =
                    self->impl().fitted_nozzle(0).diameter_mm;
            }

            if (self->impl().get_printer_type() == MoonrakerClientMock::PrinterType::SNAPMAKER_U1) {
                if (objects.contains("machine_state_manager")) {
                    status_obj["machine_state_manager"]["main_state"] =
                        self->impl().u1_main_state();
                }
                // The U1 reports each head's calibrated offset and fitted nozzle (kept
                // outside the config; printer.control.nozzle_properties changes it) on
                // its extruder, and the offset-calibration state on machine_state_manager.
                for (int head = 0; head < 4; ++head) {
                    const std::string name =
                        head == 0 ? std::string("extruder") : "extruder" + std::to_string(head);
                    if (objects.contains(name)) {
                        const auto o = self->impl().nozzle_offset(head);
                        status_obj[name]["extruder_offset"] = {o[0], o[1], o[2]};
                        const auto fitted = self->impl().fitted_nozzle(head);
                        status_obj[name]["nozzle_diameter"] = fitted.diameter_mm;
                        status_obj[name]["nozzle_volume_type"] = fitted.volume_type;
                    }
                }
            }

            // Test-set status objects (set_object_status()): served only when
            // the query asks for the object, like every branch above.
            for (const auto& [name, status] : self->impl().object_status_overrides().items()) {
                if (objects.contains(name)) {
                    status_obj[name] = status;
                }
            }
        }

        if (success_cb) {
            json response = {{"result", {{"status", status_obj}}}};
            success_cb(response);
        }
        return true;
    };

    // printer.objects.subscribe - Subscribe to printer object updates
    // Returns initial state with eventtime (subsequent updates come via notify_status_update)
    registry["printer.objects.subscribe"] =
        [](MoonrakerClientMock* self, const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        (void)error_cb;

        // Get current time as eventtime (seconds since epoch with microsecond precision)
        auto now = std::chrono::system_clock::now();
        auto epoch = now.time_since_epoch();
        double eventtime =
            std::chrono::duration_cast<std::chrono::microseconds>(epoch).count() / 1000000.0;

        json status_obj = json::object();
        // Volume the persona reports through configfile settings and toolhead.
        const auto& persona = helix::mock::descriptor(self->impl().get_printer_type());
        const auto axis_max = persona.axis_max;
        const auto axis_min = persona.axis_min;

        if (const json* objects_field = helix::json_util::find_member(params, "objects")) {
            const json& objects = *objects_field;

            // webhooks state
            if (objects.contains("webhooks")) {
                auto klippy = self->impl().get_klippy_state();
                std::string state_str = "ready";
                switch (klippy) {
                case MoonrakerClientMock::KlippyState::STARTUP:
                    state_str = "startup";
                    break;
                case MoonrakerClientMock::KlippyState::SHUTDOWN:
                    state_str = "shutdown";
                    break;
                case MoonrakerClientMock::KlippyState::ERROR:
                    state_str = "error";
                    break;
                default:
                    break;
                }
                status_obj["webhooks"] = {{"state", state_str}, {"state_message", ""}};
            }

            // print_stats
            if (objects.contains("print_stats")) {
                auto phase = self->impl().get_print_phase();
                std::string state_str = "standby";
                switch (phase) {
                case MoonrakerClientMock::MockPrintPhase::IDLE:
                    state_str = "standby";
                    break;
                case MoonrakerClientMock::MockPrintPhase::PREHEAT:
                case MoonrakerClientMock::MockPrintPhase::PRINTING:
                    state_str = "printing";
                    break;
                case MoonrakerClientMock::MockPrintPhase::PAUSED:
                    state_str = "paused";
                    break;
                case MoonrakerClientMock::MockPrintPhase::COMPLETE:
                    state_str = "complete";
                    break;
                case MoonrakerClientMock::MockPrintPhase::CANCELLED:
                    state_str = "cancelled";
                    break;
                case MoonrakerClientMock::MockPrintPhase::ERROR:
                    state_str = "error";
                    break;
                }
                status_obj["print_stats"] = {
                    {"state", state_str},
                    {"filename", self->impl().print_filename()},
                    {"total_duration", 0.0},
                    {"print_duration", 0.0},
                    {"filament_used", 0.0},
                    {"message", ""},
                    {"info", {{"total_layer", nullptr}, {"current_layer", nullptr}}}};
            }

            // heater_bed
            if (objects.contains("heater_bed")) {
                status_obj["heater_bed"] = {{"temperature", 25.0}, {"target", 0.0}, {"power", 0.0}};
            }

            // extruder
            if (objects.contains("extruder")) {
                status_obj["extruder"] = {{"temperature", 25.0}, {"target", 0.0}, {"power", 0.0}};
                status_obj["extruder"].update(self->impl().pressure_advance_status(
                    self->impl().pressure_advance_for("extruder")));
            }

            // Toolchanger secondary extruders (HELIX_MOCK_AMS=toolchanger and
            // medusahc register them as heaters), each with its own reading and
            // target. The contains() guard is self-limiting: these heaters only
            // exist in those modes.
            for (int t = 1; t <= 5; ++t) {
                const std::string ext = "extruder" + std::to_string(t);
                if (objects.contains(ext)) {
                    const double target = self->impl().secondary_extruder_target(t);
                    status_obj[ext] = {{"temperature", self->impl().secondary_extruder_temp(t)},
                                       {"target", target},
                                       {"power", target > 0 ? 0.5 : 0.0}};
                    status_obj[ext].update(self->impl().pressure_advance_status(
                        self->impl().pressure_advance_for(ext)));
                }
            }

            // The K2 reports its nozzle on `extruder` (SET_NOZZLE_DIAMETER changes it).
            if (self->impl().get_printer_type() ==
                    MoonrakerClientMock::PrinterType::CREALITY_K2_PLUS &&
                objects.contains("extruder")) {
                status_obj["extruder"]["nozzle_diameter"] =
                    self->impl().fitted_nozzle(0).diameter_mm;
            }

            // The U1 reports each head's fitted nozzle on its extruder; the app reads
            // it from this snapshot.
            if (self->impl().get_printer_type() == MoonrakerClientMock::PrinterType::SNAPMAKER_U1) {
                for (int head = 0; head < 4; ++head) {
                    const std::string name =
                        head == 0 ? std::string("extruder") : "extruder" + std::to_string(head);
                    if (objects.contains(name)) {
                        const auto fitted = self->impl().fitted_nozzle(head);
                        status_obj[name]["nozzle_diameter"] = fitted.diameter_mm;
                        status_obj[name]["nozzle_volume_type"] = fitted.volume_type;
                    }
                }
            }

            // toolhead
            if (objects.contains("toolhead")) {
                status_obj["toolhead"] = {
                    {"max_velocity", 500.0},
                    {"max_accel", 10000.0},
                    {"max_accel_to_decel", 5000.0},
                    {"square_corner_velocity", 5.0},
                    {"position", {0.0, 0.0, 0.0, 0.0}},
                    {"axis_minimum", mock_internal::toolhead_axis_minimum(persona)},
                    {"axis_maximum", mock_internal::toolhead_axis_maximum(persona)},
                    {"homed_axes", self->impl().get_homed_axes()},
                    {"extruder", self->impl().toolhead_extruder()},
                    {"print_time", 0.0},
                    {"estimated_print_time", 0.0},
                    {"extruder",
                     self->impl().is_mock_toolchanger() && self->impl().toolchanger_tool() > 0
                         ? "extruder" + std::to_string(self->impl().toolchanger_tool())
                         : std::string("extruder")}};
            }

            // virtual_sdcard
            if (objects.contains("virtual_sdcard")) {
                status_obj["virtual_sdcard"] = {{"file_path", ""},
                                                {"progress", 0.0},
                                                {"is_active", false},
                                                {"file_position", 0}};
            }

            // fan (part cooling fan)
            if (objects.contains("fan")) {
                status_obj["fan"] = mock_internal::tach_fan_status(0.0);
            }

            // Print-start / state macros — the discovery sequence subscribes to
            // these to learn when the slicer prep phase has completed and the
            // actual print has started. Emit the boolean flag fields the
            // PrintStartCollector parser expects.
            if (objects.contains("gcode_macro _START_PRINT")) {
                status_obj["gcode_macro _START_PRINT"] = {{"print_started", false}};
            }
            if (objects.contains("gcode_macro START_PRINT")) {
                status_obj["gcode_macro START_PRINT"] = {{"preparation_done", false}};
            }
            const json material_zoffset = self->impl().material_zoffset_status_json();
            for (const auto& [name, value] : material_zoffset.items()) {
                if (objects.contains(name)) {
                    status_obj[name] = value;
                }
            }
            if (objects.contains("gcode_macro _HELIX_STATE")) {
                status_obj["gcode_macro _HELIX_STATE"] = {{"print_started", false}};
            }

            // fan_feedback (Creality tachometer module — fan0_speed..fan9_speed RPM).
            if (objects.contains("fan_feedback")) {
                status_obj["fan_feedback"] = {{"fan0_speed", 0.0}, {"fan1_speed", 0.0},
                                              {"fan2_speed", 0.0}, {"fan3_speed", 0.0},
                                              {"fan4_speed", 0.0}, {"fan5_speed", 0.0},
                                              {"fan6_speed", 0.0}, {"fan7_speed", 0.0},
                                              {"fan8_speed", 0.0}, {"fan9_speed", 0.0}};
            }

            // OpenAMS (HELIX_MOCK_AMS=openams): the subscribe snapshot.
            if (objects.contains("oams_manager") && self->impl().is_mock_openams()) {
                status_obj["oams_manager"] = self->impl().openams_status_json();
            }
            if (objects.contains("lane_status") && self->impl().is_mock_lane_status()) {
                status_obj["lane_status"] = self->impl().lane_status_json();
            }
            if (objects.contains(MoonrakerClientMock::Impl::kMockLaneTagsObject) &&
                self->impl().is_mock_lane_tags()) {
                status_obj[MoonrakerClientMock::Impl::kMockLaneTagsObject] =
                    self->impl().lane_tags_json();
            }
            if (const json* mmu_fields = helix::json_util::find_member(objects, "mmu")) {
                self->impl().set_happy_hare_subscribed_fields(*mmu_fields);
            }
            self->impl().merge_mock_ams_hardware_status(status_obj, &objects);
            // multiACE on a U1: both feeder sides at rest, so the backend's
            // first frame carries each head's channel state and Auto loading, and
            // the ACE units with them, so the backend reports every unit at once.
            if (self->impl().is_mock_multiace()) {
                if (objects.contains("ace")) {
                    status_obj["ace"] = self->impl().multiace_status_json();
                }
                if (objects.contains("print_task_config")) {
                    status_obj["print_task_config"] =
                        self->impl().multiace_print_task_config_json();
                }
                if (objects.contains("filament_feed left")) {
                    status_obj["filament_feed left"] = self->impl().u1_feed_side_json(0);
                }
                if (objects.contains("filament_feed right")) {
                    status_obj["filament_feed right"] = self->impl().u1_feed_side_json(2);
                }
            }

            // MedusaHC (HELIX_MOCK_AMS=medusahc[-ktc|-tn]). Emitted only for
            // the objects this variant actually ships, so a consumer that reads
            // the wrong schema finds nothing rather than a convenient default.
            if (objects.contains("medusahc")) {
                if (auto medusa = self->impl().medusa_status_json(); !medusa.empty()) {
                    status_obj["medusahc"] = medusa;
                }
            }
            const auto medusa_macros = self->impl().medusa_macro_status_json();
            for (const auto& [name, value] : medusa_macros.items()) {
                if (objects.contains(name)) {
                    status_obj[name] = value;
                }
            }
            // INDX (HELIX_MOCK_AMS=indx): only the objects asked for.
            if (self->impl().is_mock_indx()) {
                const auto indx = self->impl().indx_status_json();
                for (const auto& [name, value] : indx.items()) {
                    if (objects.contains(name)) {
                        status_obj[name] = value;
                    }
                }
            }
            // Z-Mod's colour registry (creator5_zmod persona) and IFS state
            // (HELIX_MOCK_AMS=ifs-jacker).
            if (objects.contains("zmod_color")) {
                status_obj["zmod_color"] = self->impl().zmod_color_status();
            }
            if (objects.contains("zmod_ifs")) {
                if (auto ifs = self->impl().zmod_ifs_status(); !ifs.empty()) {
                    status_obj["zmod_ifs"] = std::move(ifs);
                }
            }
            // Stock FlashForge driver-latch pins (creator5_zmod persona).
            for (const char* pin : {"output_pin enable_pin_tmc_x", "output_pin enable_pin_tmc_y"}) {
                if (objects.contains(pin)) {
                    if (auto st = self->impl().pa_latch_pin_status(pin); !st.empty()) {
                        status_obj[pin] = st;
                    }
                }
            }
            // The U1 defect_detection module's stored config.
            if (objects.contains("defect_detection")) {
                if (auto dd = self->impl().defect_detection_status(); !dd.empty()) {
                    status_obj["defect_detection"] = dd;
                }
            }
            // The ff-vds module's chambers (HELIX_MOCK_FF_VDS).
            if (objects.contains("ff_vds")) {
                if (auto vds = self->impl().ff_vds_status(); !vds.empty()) {
                    status_obj["ff_vds"] = vds;
                }
            }
            // lanetag-klipper (HELIX_MOCK_LANETAG).
            if (objects.contains("lanetag_klipper")) {
                if (auto tags = self->impl().lanetag_status(); !tags.empty()) {
                    status_obj["lanetag_klipper"] = tags;
                }
            }
            // The U1 top module's purifier, which reports the top fitted.
            if (objects.contains("purifier")) {
                if (auto purifier = self->impl().purifier_status(); !purifier.empty()) {
                    status_obj["purifier"] = purifier;
                }
            }
            if (objects.contains("stepper_resonance_calibrate")) {
                if (auto ps = self->impl().phase_stepping_status(); !ps.empty()) {
                    status_obj["stepper_resonance_calibrate"] = ps;
                }
            }
            for (auto it = objects.begin(); it != objects.end(); ++it) {
                if (it.key() != "pin_watch" && it.key().rfind("pin_watch ", 0) != 0) {
                    continue;
                }
                if (auto pw = self->impl().pin_watch_status_json(); !pw.empty()) {
                    status_obj[it.key()] = pw;
                }
            }

            // Width sensors (hall_filament_width_sensor, tsl1401cl_filament_width_sensor)
            for (auto it = objects.begin(); it != objects.end(); ++it) {
                if (it.key().find("filament_width_sensor") != std::string::npos ||
                    it.key().find("fila_switch") != std::string::npos) {
                    status_obj[it.key()] = {
                        {"Diameter", 1.75}, {"Raw", 500.0}, {"is_active", true}};
                }
            }

            // Filament runout sensors — emit detection_count alongside the
            // detected/enabled flags so the FilamentSensorManager reads it.
            for (auto it = objects.begin(); it != objects.end(); ++it) {
                if (it.key().rfind("filament_switch_sensor ", 0) == 0 ||
                    it.key().rfind("filament_motion_sensor ", 0) == 0) {
                    const auto env = helix::sim::mock_filament_sensor_env_state(
                        it.key().substr(it.key().find(' ') + 1));
                    // The K2 Plus's toolhead switch follows the loaded bay.
                    const bool detected = it.key() == "filament_switch_sensor filament_sensor" &&
                                                  self->impl().get_printer_type() ==
                                                      helix::mock::PrinterType::CREALITY_K2_PLUS
                                              ? self->impl().cfs_toolhead_filament_detected()
                                              : env.filament_detected;
                    status_obj[it.key()] = {{"filament_detected", detected},
                                            {"enabled", env.enabled},
                                            {"detection_count", 0}};
                }
            }

            // Toolchanger + per-tool objects — emit when discovered so
            // ToolState parsers can populate AmsState.
            if (objects.contains("toolchanger")) {
                // klipper-toolchanger lists every numbered tool, tool_numbers
                // ascending and tool_names ("tool T0") in the same order. The
                // mock's tools are "T<n>", numbered n.
                std::vector<std::pair<int, std::string>> numbered;
                for (auto it = objects.begin(); it != objects.end(); ++it) {
                    const std::string& key = it.key();
                    if (key.rfind("tool T", 0) != 0) {
                        continue;
                    }
                    if (auto n = helix::text_io::parse_leading<int>(key.substr(6))) {
                        numbered.emplace_back(*n, key);
                    }
                }
                std::sort(numbered.begin(), numbered.end());
                json tool_numbers = json::array();
                json tool_names = json::array();
                for (const auto& [number, name] : numbered) {
                    tool_numbers.push_back(number);
                    tool_names.push_back(name);
                }
                // Beside a MedusaHC, pin_watch keeps tool_number on the docks' tool.
                const int tool_number = self->impl().is_mock_medusahc()
                                            ? self->impl().sync_medusa_toolchanger_tool()
                                            : self->impl().toolchanger_tool();
                status_obj["toolchanger"] = {{"status", "ready"},
                                             {"tool_number", tool_number},
                                             {"tool_numbers", tool_numbers},
                                             {"tool_names", tool_names}};
            }
            for (auto it = objects.begin(); it != objects.end(); ++it) {
                if (it.key().rfind("tool ", 0) == 0) {
                    // Faithfully map each tool to its own extruder (T0→extruder,
                    // T1→extruder1, ...) when the matching heater is registered
                    // (toolchanger mode). Not read by ToolState — which maps by
                    // sorted heater index — but keeps the tool object self-consistent.
                    std::string extruder_for_tool = "extruder";
                    const std::string tool_suffix = it.key().substr(5); // after "tool "
                    if (tool_suffix.size() >= 2 && tool_suffix[0] == 'T' &&
                        std::isdigit(static_cast<unsigned char>(tool_suffix[1]))) {
                        int tool_idx = tool_suffix[1] - '0';
                        if (tool_idx > 0) {
                            std::string candidate = "extruder" + std::to_string(tool_idx);
                            if (objects.contains(candidate)) {
                                extruder_for_tool = candidate;
                            }
                        }
                    }
                    int tool_number = 0;
                    if (tool_suffix.size() >= 2 && tool_suffix[0] == 'T' &&
                        std::isdigit(static_cast<unsigned char>(tool_suffix[1]))) {
                        tool_number = tool_suffix[1] - '0';
                    }
                    status_obj[it.key()] = {
                        {"active", false},
                        {"mounted", true},
                        {"detect_state", "OK"},
                        // Distinct per tool and axis, and
                        // live: a SET_TOOL_PARAMETER earlier
                        // in the session must be reflected
                        // here, or a reconnect would
                        // silently revert what the user set.
                        {"gcode_x_offset", self->impl().tool_offset(tool_number, helix::Axis::X)},
                        {"gcode_y_offset", self->impl().tool_offset(tool_number, helix::Axis::Y)},
                        {"gcode_z_offset", self->impl().tool_offset(tool_number, helix::Axis::Z)},
                        {"extruder", extruder_for_tool},
                        {"fan", self->impl().has_toolchanger_tool_fans()
                                    ? mock_internal::toolchanger_part_fan(tool_number)
                                    : std::string("fan")}};
                }
            }

            self->impl().append_m1d_status(status_obj, objects);
            if (objects.contains("load_cell_probe") && self->impl().has_load_cell_probe()) {
                status_obj["load_cell_probe"] = self->impl().load_cell_status();
            }

            // gcode_move
            if (objects.contains("gcode_move")) {
                status_obj["gcode_move"] = {{"speed", 100.0},
                                            {"speed_factor", 1.0},
                                            {"extrude_factor", 1.0},
                                            {"absolute_coordinates", true},
                                            {"absolute_extrude", true},
                                            {"homing_origin", {0.0, 0.0, 0.0, 0.0}},
                                            {"position", {0.0, 0.0, 0.0, 0.0}},
                                            {"gcode_position", {0.0, 0.0, 0.0, 0.0}}};
            }

            // stepper_enable (for motor state)
            if (objects.contains("stepper_enable")) {
                bool enabled = self->impl().are_motors_enabled();
                status_obj["stepper_enable"] = {{"steppers",
                                                 {{"stepper_x", enabled},
                                                  {"stepper_y", enabled},
                                                  {"stepper_z", enabled},
                                                  {"extruder", enabled}}}};
            }

            // idle_timeout (for activity state)
            if (objects.contains("idle_timeout")) {
                std::string idle_state;
                auto phase = self->impl().get_print_phase();
                if (phase == MoonrakerClientMock::MockPrintPhase::PRINTING ||
                    phase == MoonrakerClientMock::MockPrintPhase::PREHEAT) {
                    idle_state = "Printing";
                } else if (self->impl().is_idle_timeout_triggered()) {
                    idle_state = "Idle";
                } else {
                    idle_state = "Ready";
                }
                status_obj["idle_timeout"] = {{"state", idle_state}, {"printing_time", 0.0}};
            }

            // motion_report (for live position updates)
            if (objects.contains("motion_report")) {
                status_obj["motion_report"] = {{"live_position", {0.0, 0.0, 0.0, 0.0}},
                                               {"live_velocity", 0.0},
                                               {"live_extruder_velocity", 0.0}};
            }

            // display_status (for progress/message display)
            if (objects.contains("display_status")) {
                status_obj["display_status"] = {
                    {"progress", 0.0}, {"message", self->impl().current_display_message()}};
            }

            // LED effect objects (for tracking enabled state)
            append_led_effect_status(status_obj, objects, self);

            // HELIX_MOCK_SKIP_WRAPPERS: the skip flags and leveling `applied`.
            const json wrapper_status = self->impl().skip_wrapper_status();
            for (const auto& [name, status] : wrapper_status.items()) {
                if (objects.contains(name)) {
                    status_obj[name] = status;
                }
            }
            const json layer_pause_status = self->impl().layer_pause_status();
            for (const auto& [name, status] : layer_pause_status.items()) {
                if (objects.contains(name)) {
                    status_obj[name] = status;
                }
            }
            // Held in a local: items() over the returned temporary would outlive it.
            const json led_idle_status = self->impl().led_idle_status();
            for (const auto& [name, status] : led_idle_status.items()) {
                if (objects.contains(name)) {
                    status_obj[name] = status;
                }
            }

            // configfile (printer configuration)
            if (objects.contains("configfile")) {
                // Build extruder settings based on HELIX_MOCK_KALICO env var
                json extruder_settings2 = {
                    {"min_temp", 0.0}, {"max_temp", 300.0}, {"min_extrude_temp", 170.0}};
                extruder_settings2.update(helix::mock::kMockExtruderDrive);
                if (is_mock_kalico()) {
                    extruder_settings2["control"] = "mpc";
                    extruder_settings2["heater_power"] = 50.0;
                } else {
                    extruder_settings2["control"] = "pid";
                    extruder_settings2["pid_kp"] = 22.865;
                    extruder_settings2["pid_ki"] = 1.292;
                    extruder_settings2["pid_kd"] = 101.178;
                }

                status_obj["configfile"] = {
                    {"settings",
                     {{"printer",
                       {{"max_velocity", 500.0},
                        {"max_accel", 10000.0},
                        // Same kinematics the config payload reports, so a
                        // settings reader (belt hardware detect) and a config
                        // reader (bed moves detection) see the same machine.
                        {"kinematics", self->impl().kinematics()}}},
                      {"stepper_x",
                       {{"position_min", axis_min.x},
                        {"position_max", axis_max.x},
                        {"rotation_distance", 40.0},
                        {"full_steps_per_rotation", 200}}},
                      {"stepper_y",
                       {{"position_min", axis_min.y},
                        {"position_max", axis_max.y},
                        {"rotation_distance", 40.0},
                        {"full_steps_per_rotation", 200}}},
                      {"stepper_z",
                       {{"position_min", axis_min.z},
                        {"position_max", axis_max.z},
                        {"position_endstop", self->impl().stepper_z_position_endstop()}}},
                      {"extruder", extruder_settings2},
                      {"resonance_tester", self->impl().resonance_tester_settings()},
                      {"heater_bed",
                       {{"min_temp", 0.0},
                        {"max_temp", 120.0},
                        {"control", "pid"},
                        {"pid_kp", 73.517},
                        {"pid_ki", 1.132},
                        {"pid_kd", 1194.093}}}}},
                    // config section contains raw Klipper config keys (used for sensor discovery)
                    {"config", [&]() {
                         json cfg = get_mock_accel_config();
                         cfg["printer"] = {{"kinematics", self->impl().kinematics()}};
                         if (self->impl().is_input_shaper_configured()) {
                             cfg["input_shaper"] = self->impl().build_input_shaper_config();
                         }
                         cfg.merge_patch(led_effect_configfile_sections(self));
                         // Gcode macro templates for param detection testing
                         cfg.merge_patch(
                             get_mock_gcode_macro_config(self->impl().get_printer_type()));
                         cfg.merge_patch(get_mock_probe_config(self->impl().get_printer_type()));
                         return cfg;
                     }()}};

                // Chamber heater section — e.g. the dragonbreath trio's
                // max_temp 75 from HELIX_MOCK_OBJECTS.
                const json chamber_sections = chamber_heater_configfile_sections(self);
                status_obj["configfile"]["settings"].merge_patch(chamber_sections);
                // Klipper lists every gcode_macro in settings too, with its gcode
                // text; the macro call-graph analyzers read them from there.
                status_obj["configfile"]["settings"].merge_patch(
                    get_mock_gcode_macro_config(self->impl().get_printer_type()));
                // A probe's saved calibration, which the Calibration hub reads from settings.
                status_obj["configfile"]["settings"].merge_patch(
                    probe_saved_sections(self->impl().get_printer_type()));
                status_obj["configfile"]["settings"].merge_patch(self->impl().skew_sections());
                const json skip_sections = self->impl().skip_wrapper_sections();
                status_obj["configfile"]["settings"].merge_patch(skip_sections);
                status_obj["configfile"]["settings"].merge_patch(
                    self->impl().awd_stepper_sections());
                status_obj["configfile"]["config"].merge_patch(skip_sections);
                status_obj["configfile"]["config"].merge_patch(chamber_sections);
                status_obj["configfile"]["settings"].merge_patch(
                    pid_lock_configfile_sections(self));
                for (const auto& [name, settings] : self->impl().extra_config_settings().items()) {
                    status_obj["configfile"]["settings"][name] = settings;
                }
                const json toolchanger_sections = toolchanger_configfile_sections(self);
                status_obj["configfile"]["settings"].merge_patch(toolchanger_sections);
                status_obj["configfile"]["config"].merge_patch(toolchanger_sections);
                status_obj["configfile"]["settings"].merge_patch(
                    self->impl().m1d_config_sections(/*as_settings=*/true));
                status_obj["configfile"]["config"].merge_patch(
                    self->impl().m1d_config_sections(/*as_settings=*/false));
                status_obj["configfile"]["config"].merge_patch(
                    input_button_configfile_sections(self));
                status_obj["configfile"]["config"].merge_patch(
                    helix::mock::mock_temperature_sensor_config(self->hardware().sensors()));
                status_obj["configfile"]["config"].merge_patch(pa_adjust_configfile_sections(self));
                status_obj["configfile"]["settings"].merge_patch(
                    pa_adjust_configfile_sections(self));
                const json reforge_sections = self->impl().reforge_afc_config_sections();
                status_obj["configfile"]["settings"].merge_patch(reforge_sections);
                status_obj["configfile"]["config"].merge_patch(reforge_sections);
                const json afc_sections = self->impl().afc_rig_config_sections();
                status_obj["configfile"]["settings"].merge_patch(afc_sections);
                status_obj["configfile"]["config"].merge_patch(afc_sections);
                status_obj["configfile"]["settings"].merge_patch(
                    self->impl().happy_hare_config_sections());

                // Whether a SAVE_CONFIG is owed, and for what. Klipper publishes
                // these on configfile itself, not under settings/config, and
                // anything routed through configfile.set() - here
                // SAVE_TOOL_PARAMETER - sets them.
                status_obj["configfile"]["save_config_pending"] =
                    self->impl().save_config_pending();
                status_obj["configfile"]["save_config_pending_items"] =
                    self->impl().save_config_pending_items();
            }

            // Chamber backend diagnostics + filter pin initial state (e.g.
            // dragonbreath trio via HELIX_MOCK_OBJECTS), limited to the
            // objects this subscription asked for.
            self->impl().append_chamber_backend_status(status_obj, 0.0, &objects);
        }

        if (success_cb) {
            json response = {{"result", {{"eventtime", eventtime}, {"status", status_obj}}}};
            success_cb(response);
        }
        return true;
    };
}

} // namespace mock_internal

namespace helix::sim {

json mock_probe_status(helix::mock::PrinterType type) {
    const std::string probe_type = mock_internal::mock_probe_type(type);

    // Klipper's ProbeCommandHelper.get_status(); last_probe_position is a
    // gcode.Coord, which pads to four elements.
    const auto helper_status = [](const char* name, double last_z_result) {
        return json{{"name", name},
                    {"last_query", false},
                    {"last_probe_position", json::array({0.0, 0.0, 0.0, 0.0})},
                    {"last_z_result", last_z_result}};
    };

    json st = json::object();
    if (probe_type == "none") {
        return st;
    }
    if (probe_type == "cartographer") {
        const json mode = {
            {"current_model", "default"}, {"models", "default"}, {"last_z_result", nullptr}};
        // Scan only unless HELIX_MOCK_CARTOGRAPHER_TOUCH=1 loads a touch model: a touch
        // model means the printer sets Z by touch, which drops the Z offset step.
        const bool touch = helix::env_flag("HELIX_MOCK_CARTOGRAPHER_TOUCH");
        const json no_touch = {
            {"current_model", "none"}, {"models", ""}, {"last_z_result", nullptr}};
        st["cartographer"] = {{"scan", mode},
                              {"touch", touch ? mode : no_touch},
                              {"mcu", {{"last_sample", nullptr}, {"constants", nullptr}}}};
        st["probe"] = {{"name", "cartographer"},
                       {"last_query", 0},
                       {"last_z_result", -0.425},
                       {"last_probe_position", json::array({0.0, 0.0, 0.0, 0.0})}};
    } else if (probe_type == "beacon") {
        st["beacon"] = {
            {"last_sample", nullptr},       {"last_received_sample", nullptr},
            {"last_z_result", -0.312},      {"last_probe_position", json::array({0.0, 0.0})},
            {"last_probe_result", nullptr}, {"last_offset_result", nullptr},
            {"last_poke_result", nullptr},  {"model", "default"}};
        st["probe"] = {{"name", "beacon"}};
    } else if (probe_type == "bltouch") {
        st["bltouch"] = helper_status("bltouch", 0.130);
        st["probe"] = st["bltouch"];
    } else if (probe_type == "loadcell") {
        // No z_offset on this probe: Klipper answers the requested key with null.
        st["probe"] = {{"last_z_result", 0.0}, {"z_offset", nullptr}};
    } else if (probe_type == "eddy_ng") {
        st["probe_eddy_ng btt_eddy"] = helper_status("probe_eddy_ng btt_eddy", 0.0);
        st["probe"] = st["probe_eddy_ng btt_eddy"];
    } else if (probe_type == "load_cell_probe") {
        // Mainline [load_cell_probe] registers the probe alias too.
        st["load_cell_probe"] = helper_status("load_cell_probe", 0.0);
        st["probe"] = st["load_cell_probe"];
    } else {
        // tap, klicky, standard, ... → generic [probe]
        st["probe"] = helper_status("probe", 0.0);
    }
    return st;
}

} // namespace helix::sim

namespace helix::mock {

nlohmann::json mock_tmc_drv_status(const std::string& driver_object) {
    const size_t space = driver_object.find(' ');
    const std::string stepper =
        space == std::string::npos ? driver_object : driver_object.substr(space + 1);
    nlohmann::json status = {{"cs_actual", 16}};
    const char* env = std::getenv("HELIX_MOCK_TMC_OVERTEMP");
    if (env == nullptr) {
        return status;
    }
    const std::string list = env;
    size_t start = 0;
    while (start <= list.size()) {
        const size_t comma = std::min(list.find(',', start), list.size());
        const std::string item = list.substr(start, comma - start);
        if (item == stepper) {
            status["otpw"] = 1;
        } else if (item == stepper + ":ot") {
            status["otpw"] = 1;
            status["ot"] = 1;
        }
        start = comma + 1;
    }
    return status;
}

nlohmann::json mock_temperature_sensor_config(const std::vector<std::string>& sensor_objects) {
    nlohmann::json sections = json::object();
    constexpr std::string_view kPrefix = "temperature_sensor ";
    for (const auto& name : sensor_objects) {
        if (name.rfind(kPrefix, 0) != 0) {
            continue;
        }
        const std::string instance = name.substr(kPrefix.size());
        if (instance.find("mcu") != std::string::npos) {
            sections[name] = {{"sensor_type", "temperature_mcu"}};
        } else if (instance.find("raspberry") != std::string::npos || instance == "host_temp") {
            sections[name] = {{"sensor_type", "temperature_host"}};
        }
    }
    return sections;
}

} // namespace helix::mock
