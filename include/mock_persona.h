// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Compiled into every build (src/application/cli_args.cpp includes it), mock or not:
// header-only, std, core/text_io.h and mock_printer_type.h only.

#include "core/text_io.h"
#include "mock_printer_type.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

namespace helix::mock {

/// Bit set of the objects every mock persona inherits by default.
using DefaultObjects = std::uint32_t;
namespace default_object {
inline constexpr DefaultObjects NONE = 0;
inline constexpr DefaultObjects kHappyHareMmu = 1u << 0; // "mmu"
/// Probe objects when HELIX_MOCK_PROBE_TYPE is unset.
inline constexpr DefaultObjects CARTOGRAPHER = 1u << 1;
inline constexpr DefaultObjects kBme280Chamber = 1u << 2; // "bme280 chamber"
inline constexpr DefaultObjects kHtu21dDryer = 1u << 3;   // "htu21d dryer"
inline constexpr DefaultObjects kEbbCanMcu = 1u << 4;     // "mcu EBBCan"
/// "temperature_sensor chamber" (the unconditional push).
inline constexpr DefaultObjects CHAMBER_SENSOR = 1u << 5;
inline constexpr DefaultObjects kWidthSensor = 1u << 6; // "hall_filament_width_sensor"
/// The default "filament_switch_sensor runout_sensor".
inline constexpr DefaultObjects kRunoutSensor = 1u << 7;
/// led_effect objects + LIGHTS_* / LED_* macros.
inline constexpr DefaultObjects kLedEffects = 1u << 8;
/// The toolchanger mock's klipper-toolchanger fans: a `fan_generic T<n>_part_fan`
/// and a `heater_fan T<n>_hotend_fan` per tool, in place of `fan`. A persona whose
/// machine names its own fans omits them and keeps its own.
inline constexpr DefaultObjects kToolchangerToolFans = 1u << 9;
} // namespace default_object

struct AxisMax {
    double x;
    double y;
    double z;
};

/// The hardware a persona's discovery lists name, in discovery order. A list ends
/// at its first empty entry. A heater's own thermistor reads under the bare heater
/// name in `sensors`, as Klipper names it.
struct PersonaHardware {
    std::array<std::string_view, 6> heaters;
    std::array<std::string_view, 8> sensors;
    std::array<std::string_view, 12> fans;
    std::array<std::string_view, 4> leds;
};

inline constexpr PersonaHardware kNoHardware = {};

inline constexpr PersonaHardware kVoron24Hardware = {
    {"heater_bed", "extruder", "heater_generic chamber"},
    {"heater_bed", "extruder", "temperature_sensor chamber", "temperature_sensor raspberry_pi",
     "temperature_sensor mcu_temp", "tmc2240 stepper_x", "tmc2240 stepper_y", "tmc2209 stepper_z"},
    {"heater_fan hotend_fan", "fan", "fan_generic nevermore", "controller_fan controller_fan"},
    {"neopixel chamber_light", "neopixel status_led", "led caselight",
     "output_pin Enclosure_LEDs"}};

inline constexpr PersonaHardware kVoronTridentHardware = {
    {"heater_bed", "extruder"},
    {"heater_bed", "extruder", "temperature_sensor chamber", "temperature_sensor raspberry_pi",
     "temperature_sensor mcu_temp", "temperature_sensor z_thermal_adjust", "tmc2240 stepper_x",
     "tmc2240 stepper_y"},
    {"heater_fan hotend_fan", "fan", "fan_generic exhaust_fan", "controller_fan electronics_fan"},
    {"neopixel sb_leds", "neopixel chamber_leds"}};

/// The Creality K1 family.
inline constexpr PersonaHardware kCrealityK1Hardware = {
    {"heater_bed", "extruder"},
    {"heater_bed", "extruder", "temperature_sensor mcu_temp", "temperature_sensor host_temp"},
    {"heater_fan hotend_fan", "fan", "fan_generic auxiliary_fan"},
    {"neopixel logo_led"}};

/// Fans mirror assets/config/presets/ad5m.json hardware/inventory. No chamber light:
/// a chamber_l* LED is what tells the 5M Pro apart.
inline constexpr PersonaHardware kFlashforgeAd5mHardware = {
    {"heater_bed", "extruder"},
    {"heater_bed", "extruder", "temperature_sensor chamber", "temperature_sensor mcu_temp"},
    {"fan", "heater_fan hotend_fan", "controller_fan stepper_driver_fan"},
    {}};

/// FlashForge Creator 5 Pro, on Reforge or Z-Mod: 4-head tool changer, enclosed, heated
/// chamber. Object names mirror assets/config/presets/creator5_pro.json so the mock
/// and the shipped preset describe the same machine.
inline constexpr PersonaHardware kCreator5Hardware = {
    {"heater_bed", "extruder", "extruder1", "extruder2", "extruder3",
     "heater_generic chamber_heater"},
    {"heater_bed", "extruder", "extruder1", "extruder2", "extruder3",
     "heater_generic chamber_heater", "temperature_sensor mcu_temp"},
    // One part fan, the one M106 drives, and a heater_fan per head.
    {"heater_fan heat_fan", "fan_generic fanM106", "fan_generic chamber_fan",
     "fan_generic chamber_loop_fan", "heater_fan heat_fan1", "heater_fan heat_fan2",
     "heater_fan heat_fan3"},
    {"led chamber_led"}};

inline constexpr PersonaHardware kGenericCorexyHardware = {
    {"heater_bed", "extruder"},
    {"heater_bed", "extruder", "temperature_sensor raspberry_pi"},
    {"heater_fan hotend_fan", "fan"},
    {"neopixel chamber_led"}};

/// A generic bedslinger or linear delta: bare heaters and fans.
inline constexpr PersonaHardware kBareHardware = {
    {"heater_bed", "extruder"}, {"heater_bed", "extruder"}, {"heater_fan hotend_fan", "fan"}, {}};

/// Elegoo Centauri Carbon on COSMOS. Names mirror
/// tests/fixtures/printers/elegoo_centauri_carbon.json and
/// assets/config/presets/cc1.json hardware/inventory.
inline constexpr PersonaHardware kElegooCc1Hardware = {
    {"heater_bed", "extruder"},
    {"heater_bed", "extruder", "temperature_sensor chamber", "temperature_sensor mcu_toolhead",
     "temperature_sensor mcu_bed"},
    {"heater_fan extruder", "fan", "fan_generic aux_fan", "fan_generic case_fan",
     "temperature_fan mainboard"},
    {"led case", "led hotend"}};

/// Elegoo Centauri Carbon 2 on COSMOS, from its centauri-carbon-2 machine.cfg and the
/// enclosed.cfg COSMOS includes on the enclosed model.
inline constexpr PersonaHardware kElegooCc2Hardware = {
    {"heater_bed", "extruder"},
    {"heater_bed", "extruder", "temperature_sensor chamber"},
    {"heater_fan extruder", "fan", "fan_generic aux_fan", "fan_generic case_fan",
     "temperature_fan mainboard"},
    {"led case"}};

/// Fans and LEDs mirror assets/config/presets/ad5x.json hardware/inventory.
inline constexpr PersonaHardware kFlashforgeAd5xHardware = {
    {"heater_bed", "extruder"},
    {"heater_bed", "extruder", "temperature_sensor chamber"},
    {"fan_generic fanM106", "heater_fan heat_fan", "fan_generic chamber_fan",
     "controller_fan driver_fan"},
    {"led chamber_led", "led chamber_light"}};

/// Names mirror tests/fixtures/printers/creality_k2_plus.json and
/// assets/config/presets/k2.json hardware/inventory. `temperature_fan chamber_fan` is
/// the M141 thermostat half of the chamber pair (its PTC-fan twin is the heater_fan of
/// the same bare name), and a sensor too: subscription and status emission key on the
/// sensors list.
inline constexpr PersonaHardware kCrealityK2PlusHardware = {
    {"heater_bed", "extruder", "heater_generic chamber_heater"},
    {"heater_bed", "extruder", "temperature_sensor chamber_temp", "temperature_fan chamber_fan"},
    {"fan", "heater_fan chamber_fan", "temperature_fan chamber_fan", "output_pin fan0",
     "output_pin fan1", "output_pin fan2"},
    {"output_pin LED"}};

/// Four independent extruders. Names mirror tests/fixtures/printers/snapmaker_u1.json
/// and assets/config/presets/snapmaker_u1.json.
inline constexpr PersonaHardware kSnapmakerU1Hardware = {
    {"heater_bed", "extruder", "extruder1", "extruder2", "extruder3"},
    {"heater_bed", "extruder", "extruder1", "extruder2", "extruder3", "temperature_sensor cavity"},
    {"fan", "heater_fan power_fan", "fan_generic cavity_fan", "heater_fan e0_nozzle_fan",
     "fan_generic e1_fan", "heater_fan e1_nozzle_fan", "fan_generic e2_fan",
     "heater_fan e2_nozzle_fan", "fan_generic e3_fan", "heater_fan e3_nozzle_fan"},
    {"led cavity_led"}};

inline constexpr PersonaHardware kMultiExtruderHardware = {
    {"heater_bed", "extruder", "extruder1"},
    {"heater_bed", "extruder", "extruder1", "temperature_sensor chamber",
     "temperature_sensor mcu_temp"},
    {"heater_fan hotend_fan", "heater_fan hotend_fan1", "fan", "fan_generic exhaust_fan"},
    {"neopixel chamber_light"}};

/// Sovol M1D, Essential and Advanced. The six docked nozzle heaters do not fit these
/// lists: the mock adds them beside the toolchanger's (append_m1d_heaters()).
inline constexpr PersonaHardware kSovolM1dHardware = {
    {"heater_bed", "extruder"},
    {"heater_bed", "extruder", "temperature_sensor Host_temp"},
    {"fan_generic fan0", "fan_generic fan1", "fan_generic fan2", "fan_generic fan3",
     "heater_fan extruder_fan", "heater_fan Nozzle_fan_1", "heater_fan Nozzle_fan_2",
     "heater_fan Nozzle_fan_3", "heater_fan Nozzle_fan_4", "heater_fan Nozzle_fan_5",
     "heater_fan Nozzle_fan_6"},
    {"output_pin main_led", "neopixel feed_neopixel"}};

inline constexpr PersonaHardware kSovolM1dAdvancedHardware = {
    {"heater_bed", "extruder", "heater_generic chamber_temp"},
    {"heater_bed", "extruder", "heater_generic chamber_temp",
     "temperature_sensor chamber_outlet_temp", "temperature_sensor Host_temp"},
    {"fan_generic fan0", "fan_generic fan1", "fan_generic fan2", "fan_generic fan3",
     "heater_fan extruder_fan", "heater_fan Nozzle_fan_1", "heater_fan Nozzle_fan_2",
     "heater_fan Nozzle_fan_3", "heater_fan Nozzle_fan_4", "heater_fan Nozzle_fan_5",
     "heater_fan Nozzle_fan_6"},
    {"output_pin main_led", "neopixel feed_neopixel"}};

/// What a PrinterType presents to HelixScreen.
struct PersonaDescriptor {
    std::string_view hostname; // printer.info hostname
    /// stepper_* position_min/max == toolhead axis_minimum/maximum == mesh/grid
    /// bounds. A centre-origin printer (a Voron) carries negative mins.
    AxisMax axis_max;
    std::string_view kinematics;       // configfile [printer] kinematics
    DefaultObjects omit;               // inherited defaults this persona does not have
    std::string_view default_mock_ams; // HELIX_MOCK_AMS when unset; "" = none chosen
    /// A production backend drives the persona's own objects with no AMS mode
    /// (implies --real-ams). A persona whose default_mock_ams is mock hardware
    /// gets --real-ams through that mode instead.
    bool hardware_persona;
    const PersonaHardware* hardware; // never null
    /// Probe profile (HELIX_MOCK_PROBE_TYPE value) reported in place of the
    /// default cartographer when the persona omits CARTOGRAPHER; "" = no probe.
    std::string_view probe = {};

    /// Where each axis starts; {0, 0, 0} is a corner-origin bed.
    AxisMax axis_min = {};
};

[[nodiscard]] constexpr PersonaDescriptor descriptor(PrinterType type) {
    using namespace default_object;
    constexpr AxisMax standard{250.0, 250.0, 300.0};
    switch (type) {
    case PrinterType::CREALITY_K1:
        return {"k1c-mock", {229.0, 227.0, 255.0}, "corexy", NONE, "", false, &kCrealityK1Hardware};
    case PrinterType::CREALITY_K1_MAX:
        return {"k1max-mock", {300.0, 307.5, 300.0}, "corexy", NONE, "",
                false,        &kCrealityK1Hardware};
    case PrinterType::FLASHFORGE_AD5M:
        return {"ad5m-mock", {220.0, 220.0, 220.0},   "corexy", NONE, "",
                false,       &kFlashforgeAd5mHardware};
    case PrinterType::FLASHFORGE_CREATOR5:
        return {"mock-printer", standard, "corexy",          kToolchangerToolFans,
                "toolchanger",  false,    &kCreator5Hardware};
    case PrinterType::ELEGOO_CC1:
        return {"cosmos",
                {256.0, 265.0, 258.0},
                "corexy",
                kHappyHareMmu | CARTOGRAPHER | kBme280Chamber | kHtu21dDryer | kEbbCanMcu |
                    kWidthSensor | kRunoutSensor | kLedEffects,
                "",
                false,
                &kElegooCc1Hardware,
                "load_cell_probe"};
    case PrinterType::ELEGOO_CC2:
        // The Combo: COSMOS with its CANVAS enabled, under COSMOS's image-default hostname.
        return {"cosmos",
                {256.5, 270.0, 258.0},
                "corexy",
                kHappyHareMmu | CARTOGRAPHER | kBme280Chamber | kHtu21dDryer | kEbbCanMcu |
                    kWidthSensor | kRunoutSensor | kLedEffects,
                "canvas",
                false,
                &kElegooCc2Hardware,
                "load_cell_probe"};
    case PrinterType::FLASHFORGE_AD5X:
        return {"ad5x-mock",
                {220.0, 220.0, 220.0},
                "corexy",
                kHappyHareMmu | CARTOGRAPHER | kBme280Chamber | kHtu21dDryer | kEbbCanMcu |
                    kWidthSensor | kRunoutSensor | kLedEffects,
                "ifs",
                false,
                &kFlashforgeAd5xHardware,
                "loadcell"};
    case PrinterType::CREALITY_K2_PLUS:
        // Chamber reads from "temperature_sensor chamber_temp", not the default one.
        return {"K2Plus-50C1",
                {352.5, 400.0, 360.0},
                "corexy",
                kHappyHareMmu | CARTOGRAPHER | kBme280Chamber | kHtu21dDryer | kEbbCanMcu |
                    CHAMBER_SENSOR | kWidthSensor | kRunoutSensor | kLedEffects,
                "cfs",
                false,
                &kCrealityK2PlusHardware};
    case PrinterType::SNAPMAKER_U1:
        return {"snapmaker-u1",
                {270.0, 270.0, 400.0},
                "cartesian",
                kHappyHareMmu | CARTOGRAPHER | kBme280Chamber | kHtu21dDryer | kEbbCanMcu |
                    CHAMBER_SENSOR | kWidthSensor | kRunoutSensor,
                "snapmaker",
                false,
                &kSnapmakerU1Hardware};
    case PrinterType::FLASHFORGE_CREATOR5_AFC:
        // Reforge as its master ships it: AFC over ff_toolchange, driven by the
        // production AFC backend.
        return {
            "mock-printer", standard,          "corexy", kHappyHareMmu | kToolchangerToolFans, "",
            true,           &kCreator5Hardware};
    case PrinterType::FLASHFORGE_CREATOR5_ZMOD:
        // Travel as a Z-Mod Creator 5 Pro reports it: the purge chute sits
        // beyond the bed at X275 Y254.
        return {"mock-printer",
                {310.0, 260.0, 270.0},
                "corexy",
                kHappyHareMmu | kToolchangerToolFans,
                "",
                true,
                &kCreator5Hardware,
                {},
                {-5.0, -5.0, -10.0}};
    case PrinterType::SOVOL_M1D:
    case PrinterType::SOVOL_M1D_ADVANCED:
        // The production tool changer backend drives it. The travel is T0's carriage.
        return {"mock-printer",
                {304.0, 305.0, 355.0},
                "cartesian",
                kHappyHareMmu | CARTOGRAPHER | kBme280Chamber | kHtu21dDryer | kEbbCanMcu |
                    CHAMBER_SENSOR | kWidthSensor | kRunoutSensor | kLedEffects,
                "",
                true,
                type == PrinterType::SOVOL_M1D ? &kSovolM1dHardware : &kSovolM1dAdvancedHardware,
                {},
                {-13.0, -1.0, -5.0}};
    case PrinterType::VORON_24:
        return {"mock-printer",
                {175.0, 175.0, 300.0},
                "corexy",
                NONE,
                "",
                false,
                &kVoron24Hardware,
                {},
                {-175.0, -175.0, 0.0}};
    case PrinterType::VORON_TRIDENT:
        return {"mock-printer",
                {125.0, 125.0, 300.0},
                "corexy",
                NONE,
                "",
                false,
                &kVoronTridentHardware,
                {},
                {-125.0, -125.0, 0.0}};
    case PrinterType::GENERIC_COREXY:
        return {"mock-printer", standard, "corexy", NONE, "", false, &kGenericCorexyHardware};
    case PrinterType::DELTA:
        return {"mock-printer", standard, "delta", NONE, "", false, &kBareHardware};
    case PrinterType::GENERIC_BEDSLINGER:
        return {"mock-printer", standard, "cartesian", NONE, "", false, &kBareHardware};
    case PrinterType::MULTI_EXTRUDER:
        return {"mock-printer", standard, "cartesian", NONE, "", false, &kMultiExtruderHardware};
    }
    return {"mock-printer", standard, "corexy", NONE, "", false, &kNoHardware};
}

/// True when `type` keeps the default object(s) `object` (its descriptor does not omit them).
[[nodiscard]] constexpr bool inherits_default(PrinterType type, DefaultObjects object) {
    return (descriptor(type).omit & object) == 0;
}

/// One HELIX_MOCK_PRINTER value.
struct PersonaEntry {
    std::string_view id; // HELIX_MOCK_PRINTER value
    PrinterType type;
    /// Logged as "[MoonrakerManager] Creating MOCK client (<display_name>, Nx speed)".
    std::string_view display_name;
    /// Printer type written before detection; "" = let detection decide.
    std::string_view saved_type;
};

/// Every HELIX_MOCK_PRINTER value. Row 0 is the default persona. One row per
/// line: scripts/screenshot.sh extracts the ids with sed.
// clang-format off
inline constexpr std::array<PersonaEntry, 19> kPersonas = {{
    {"voron_24", PrinterType::VORON_24, "Voron 2.4", ""},
    {"voron_trident", PrinterType::VORON_TRIDENT, "Voron Trident", ""},
    {"k1", PrinterType::CREALITY_K1, "Creality K1", "Creality K1C"},
    {"k1max", PrinterType::CREALITY_K1_MAX, "Creality K1 Max", "Creality K1 Max"},
    {"ad5m", PrinterType::FLASHFORGE_AD5M, "Flashforge AD5M", ""},
    {"creator5", PrinterType::FLASHFORGE_CREATOR5, "FlashForge Creator 5 Pro", ""},
    {"creator5_zmod", PrinterType::FLASHFORGE_CREATOR5_ZMOD, "FlashForge Creator 5 Pro (Z-Mod)", ""},
    {"creator5_afc", PrinterType::FLASHFORGE_CREATOR5_AFC, "FlashForge Creator 5 Pro (Reforge AFC)", ""},
    {"generic_corexy", PrinterType::GENERIC_COREXY, "Generic CoreXY", ""},
    {"generic_bedslinger", PrinterType::GENERIC_BEDSLINGER, "Generic Bedslinger", ""},
    {"multi_extruder", PrinterType::MULTI_EXTRUDER, "Multi-Extruder", ""},
    {"delta", PrinterType::DELTA, "Generic Delta", ""},
    {"snapmaker_u1", PrinterType::SNAPMAKER_U1, "Snapmaker U1", ""},
    {"cc1", PrinterType::ELEGOO_CC1, "Elegoo Centauri Carbon", ""},
    {"cc2", PrinterType::ELEGOO_CC2, "Elegoo Centauri Carbon 2 Combo", ""},
    {"ad5x", PrinterType::FLASHFORGE_AD5X, "Flashforge AD5X (Z-Mod IFS)", ""},
    {"k2", PrinterType::CREALITY_K2_PLUS, "Creality K2 Plus", ""},
    {"m1d", PrinterType::SOVOL_M1D, "Sovol M1D Essential", ""},
    {"m1d_advanced", PrinterType::SOVOL_M1D_ADVANCED, "Sovol M1D Advanced", ""},
}};
// clang-format on

/// The persona whose id is exactly `id` (case-sensitive), or nullptr.
[[nodiscard]] inline const PersonaEntry* find_persona(std::string_view id) {
    for (const auto& p : kPersonas) {
        if (p.id == id) {
            return &p;
        }
    }
    return nullptr;
}

/// The persona a HELIX_MOCK_PRINTER value selects. Unset and "" select the
/// default persona and count as recognised; any other unknown value also falls
/// back to the default, with *recognised set false so the caller can warn.
[[nodiscard]] inline const PersonaEntry& resolve_persona(const char* env,
                                                         bool* recognised = nullptr) {
    const PersonaEntry* found = (env && env[0]) ? find_persona(env) : &kPersonas[0];
    if (recognised) {
        *recognised = found != nullptr;
    }
    return found ? *found : kPersonas[0];
}

/// Every persona id, comma-separated in table order.
[[nodiscard]] inline std::string persona_ids() {
    std::string out;
    for (const auto& p : kPersonas) {
        if (!out.empty()) {
            out += ", ";
        }
        out += p.id;
    }
    return out;
}

/// The mock AMS mode in effect: an explicit non-empty HELIX_MOCK_AMS
/// (lowercased) always wins; otherwise the HELIX_MOCK_PRINTER persona's
/// default; otherwise "". Every HELIX_MOCK_AMS reader goes through this.
[[nodiscard]] inline std::string effective_mock_ams(const char* ams_env, const char* printer_env) {
    if (ams_env && ams_env[0]) {
        return helix::text_io::to_lower(ams_env);
    }
    if (printer_env) {
        if (const PersonaEntry* p = find_persona(printer_env)) {
            return std::string(descriptor(p->type).default_mock_ams);
        }
    }
    return {};
}

/// The tool a toolchanger mock starts with mounted: HELIX_MOCK_TOOLCHANGER_TOOL,
/// 0 when unset or outside 0..@p tool_count-1. The printer mock and the mock
/// tool changer backend both read it, so they agree on the mounted tool.
[[nodiscard]] inline int toolchanger_start_tool(const char* env, int tool_count) {
    const int tool = env ? helix::text_io::parse_leading<int>(env).value_or(0) : 0;
    return tool >= 0 && tool < tool_count ? tool : 0;
}

/// The lane count a mock AMS mode builds when HELIX_AMS_GATES asks for `requested`: a mode
/// that stands for a real product keeps the count inside the range that product is built in.
/// Modes whose count is free (selector rails, KMS, HTLF, the scenario rigs) keep `requested`.
[[nodiscard]] inline int mock_real_lane_count(std::string_view mode, int requested) {
    struct Row {
        std::string_view mode;
        int min_lanes;
        int max_lanes;
    };
    static constexpr Row kRows[] = {
        {"quattro_box", 4, 4}, {"quattrobox", 4, 4},    {"ace", 4, 4},      {"afc_ace", 4, 4},
        {"afc-ace", 4, 4},     {"afc_cfs", 4, 4},       {"afc-cfs", 4, 4},  {"hh_qidi", 4, 4},
        {"hh_vivid", 4, 4},    {"hh_night_owl", 2, 2},  {"afc", 2, 8},      {"box_turtle", 2, 8},
        {"boxturtle", 2, 8},   {"hh_box_turtle", 2, 8}, {"hh_yammu", 4, 4}, {"afc_bmcu", 4, 4},
        {"afc-bmcu", 4, 4},    {"afc_ace2", 4, 4},      {"afc-ace2", 4, 4},
    };
    for (const Row& row : kRows) {
        if (mode == row.mode) {
            return std::clamp(requested, row.min_lanes, row.max_lanes);
        }
    }
    return requested;
}

/// The one Happy Hare unit a mock AMS mode runs, as Happy Hare's mmu_unit publishes it.
struct HappyHareMockUnit {
    std::string_view mode;
    std::string_view vendor;       ///< mmu_unit vendor: what the unit art keys on
    std::string_view display_name; ///< mmu_unit display_name: the unit's shown name
    /// "VirtualSelector" is a Type B unit whose lanes meet at a hub; every other selector
    /// moves one path across the gates.
    std::string_view selector_type;
};

/// The default persona's unit.
inline constexpr HappyHareMockUnit kHappyHareErcf = {"", "ERCF", "ERCF", "LinearSelector"};

/// The Happy Hare unit @p mode stands for: a selector rail or a vendor we have art for, the
/// ERCF for the plain Happy Hare modes, nullptr for any other mode.
[[nodiscard]] inline const HappyHareMockUnit* happy_hare_mock_unit(std::string_view mode) {
    static constexpr HappyHareMockUnit kRows[] = {
        {"ercf", "ERCF", "ERCF", "LinearSelector"},
        {"tradrack", "Tradrack", "Tradrack", "LinearSelector"},
        {"kms", "KMS", "KMS", "VirtualSelector"},
        {"hh_vivid", "VVD", "BTT ViViD", "IndexedSelector"},
        {"hh_qidi", "QIDI", "QIDI Box", "VirtualSelector"},
        {"hh_htlf", "HTLF", "HTLF", "RotarySelector"},
        {"hh_night_owl", "NightOwl", "Night Owl", "VirtualSelector"},
        {"hh_box_turtle", "BoxTurtle", "Box Turtle", "VirtualSelector"},
        {"hh_mmx", "MMX", "MMX", "ServoSelector"},
        {"hh_3ms", "3MS", "3MS", "VirtualSelector"},
        {"hh_emu", "EMU", "EMU", "VirtualSelector"},
        // A YAMMU reports vendor "Other"; only its display_name names it.
        {"hh_yammu", "Other", "YAMMU", "VirtualSelector"},
        // Happy Hare's vendor for hardware it has no constant for: nothing names the unit.
        {"hh_other", "Other", "MMU", "VirtualSelector"},
    };
    if (mode.empty() || mode == "happy_hare" || mode == "hh") {
        return &kHappyHareErcf;
    }
    for (const HappyHareMockUnit& row : kRows) {
        if (row.mode == mode) {
            return &row;
        }
    }
    return nullptr;
}

/// Which MedusaHC shipping configuration a mock AMS mode emulates. Every
/// MedusaHC mode is mock HARDWARE: the CLI's --real-ams implication, AmsBackend's
/// mock selection and MoonrakerClientMock all classify the mode through this.
enum class MedusaVariant {
    NONE, ///< Not a MedusaHC mode
    /// The stock install: [medusahc] + [pin_watch io], four tools, no
    /// klipper-toolchanger. T<n> macros -> SET -> MHC_SET, DROP_TOOL parks.
    CONTROLLER,
    /// The same controller with the optional klipper-toolchanger beside it
    /// (pin_watch sync_toolchanger: 1), which only mirrors the docks' tool.
    CONTROLLER_KTC,
    /// A six-tool machine on the controller alone, own T<n> macros.
    CONTROLLER_TN,
};

[[nodiscard]] inline MedusaVariant medusa_variant(std::string_view mode) {
    if (mode == "medusahc" || mode == "medusa" || mode == "mhc") {
        return MedusaVariant::CONTROLLER;
    }
    if (mode == "medusahc-ktc" || mode == "medusa-ktc") {
        return MedusaVariant::CONTROLLER_KTC;
    }
    if (mode == "medusahc-tn" || mode == "medusa-tn") {
        return MedusaVariant::CONTROLLER_TN;
    }
    return MedusaVariant::NONE;
}

/// True when a HELIX_MOCK_PRINTER value names a mock HARDWARE persona: the
/// persona publishes the Klipper objects and status a real machine runs, and a
/// production backend is meant to drive them rather than a mock backend. The
/// CLI's --real-ams implication and AmsBackend's mock selection both
/// route through this rule. Exact and case-sensitive, like the persona
/// selection itself.
[[nodiscard]] inline bool is_hardware_persona(std::string_view persona) {
    const PersonaEntry* p = find_persona(persona);
    return p && descriptor(p->type).hardware_persona;
}

/// HELIX_MOCK_* variables only AmsBackendMock reads: its scenarios, dryer, environment,
/// remap and buffer demos, which no production backend's frames express.
inline constexpr std::array<const char*, 12> kMockBackendKnobs = {
    "HELIX_MOCK_AMS_STATE",   "HELIX_MOCK_DRYER",        "HELIX_MOCK_DRYING",
    "HELIX_MOCK_DRYER_SPEED", "HELIX_MOCK_AMS_ENV",      "HELIX_MOCK_DRYER_HUMIDITY_TARGET",
    "HELIX_MOCK_REMAP",       "HELIX_MOCK_REMAP_READY",  "HELIX_MOCK_DRYER_DEFAULT_HUMIDITY",
    "HELIX_MOCK_NO_HUMIDITY", "HELIX_MOCK_BUFFER_STATE", "HELIX_MOCK_AMS_UNITS"};

/// True when any kMockBackendKnobs variable is set and not empty
/// (HELIX_MOCK_AMS_STATE=idle is the default scenario and does not count).
[[nodiscard]] inline bool mock_backend_knob_set() {
    for (const char* name : kMockBackendKnobs) {
        const char* value = std::getenv(name);
        if (value && value[0] &&
            !(std::string_view(name) == "HELIX_MOCK_AMS_STATE" &&
              helix::text_io::to_lower(value) == "idle")) {
            return true;
        }
    }
    return false;
}

/// The production backend a mock AMS selection stands up, as a log label, or nullptr when
/// AmsBackendMock simulates it. A non-null answer means mock HARDWARE: MoonrakerClientMock
/// publishes the objects and frames that firmware does, and real discovery builds the
/// backend against them. `mode` is effective_mock_ams()'s answer. The CLI's --real-ams
/// implication and AmsBackend's mock selection both decide through this one table.
[[nodiscard]] inline const char* mock_hardware_backend(std::string_view mode,
                                                       const char* printer_env) {
    struct Row {
        std::string_view mode;
        const char* backend;
    };
    static constexpr Row kRows[] = {
        {"ifs-module", "AD5X IFS"},
        {"ifs_module", "AD5X IFS"},
        {"ad5x-module", "AD5X IFS"},
        {"ifs-jacker", "AD5X IFS"},
        {"ifs_jacker", "AD5X IFS"},
        {"ifs", "AD5X IFS"},
        {"ad5x", "AD5X IFS"},
        {"ad5x_ifs", "AD5X IFS"},
        {"cfs", "CFS"},
        {"cfs-k1", "CFS"},
        {"openams", "OpenAMS"},
        {"ace", "ACE"},
        {"multiace", "multiACE-on-U1"},
        {"indx", "INDX"},
        {"lane_status", "lane_status"},
        {"toolchanger", "tool-changer"},
        {"tool_changer", "tool-changer"},
        {"tc", "tool-changer"},
        {"vrtx", "tool-changer"},
        {"a4tc", "tool-changer"},
        {"a4t-c", "tool-changer"},
        {"afc", "AFC"},
        {"box_turtle", "AFC"},
        {"boxturtle", "AFC"},
        {"afc_ace", "AFC"},
        {"afc-ace", "AFC"},
        {"afc_ace2", "AFC"},
        {"afc-ace2", "AFC"},
        {"afc_cfs", "AFC"},
        {"afc-cfs", "AFC"},
        {"quattro_box", "AFC"},
        {"quattrobox", "AFC"},
        {"afc_bmcu", "AFC"},
        {"afc-bmcu", "AFC"},
        {"multi", "AFC"},
        {"mixed", "AFC"},
        {"vivid", "AFC"},
        {"htlf", "AFC"},
        {"htlf_tc", "AFC"},
        {"htlf_toolchanger", "AFC"},
        {"torture", "AFC"},
        {"stealth", "AFC"},
        {"afc_direct", "AFC"},
        {"canvas", "AFC"},
        {"afc_canvas", "AFC"},
        {"snapmaker", "Snapmaker"},
        {"snapswap", "Snapmaker"},
        {"u1", "Snapmaker"},
    };
    if (medusa_variant(mode) != MedusaVariant::NONE) {
        return "tool-changer";
    }
    for (const Row& row : kRows) {
        if (mode == row.mode) {
            return row.backend;
        }
    }
    if (mode.empty() && printer_env && is_hardware_persona(printer_env)) {
        return "persona";
    }
    // Happy Hare is the default: a persona that publishes `mmu` runs the production
    // backend, unless a knob only the mock backend serves asks for its scenario. A mode
    // that names a Happy Hare unit runs it whatever the knobs say.
    const bool happy_hare_mode = !mode.empty() && happy_hare_mock_unit(mode) != nullptr;
    if ((happy_hare_mode || (mode.empty() && !mock_backend_knob_set())) &&
        inherits_default(resolve_persona(printer_env).type, default_object::kHappyHareMmu)) {
        return "Happy Hare";
    }
    return nullptr;
}

} // namespace helix::mock
