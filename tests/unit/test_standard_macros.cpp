// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "config.h"
#include "macro_patterns.h"
#include "moonraker_api.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "quick_action_slots.h"
#include "standard_macros.h"
#include "wizard_config_paths.h"

#include <algorithm>
#include <array>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;
using namespace helix;
using helix::kQuickSlotLight;
using helix::QuickSlotInput;
using helix::QuickSlotKind;
using helix::resolve_quick_slots;

// StandardMacroInfo Tests

// Slot Name Conversion Tests

TEST_CASE("StandardMacros - slot_to_name", "[standard_macros]") {
    REQUIRE(StandardMacros::slot_to_name(StandardMacroSlot::LoadFilament) == "load_filament");
    REQUIRE(StandardMacros::slot_to_name(StandardMacroSlot::UnloadFilament) == "unload_filament");
    REQUIRE(StandardMacros::slot_to_name(StandardMacroSlot::Purge) == "purge");
    REQUIRE(StandardMacros::slot_to_name(StandardMacroSlot::Pause) == "pause");
    REQUIRE(StandardMacros::slot_to_name(StandardMacroSlot::Resume) == "resume");
    REQUIRE(StandardMacros::slot_to_name(StandardMacroSlot::Cancel) == "cancel");
    REQUIRE(StandardMacros::slot_to_name(StandardMacroSlot::BedMesh) == "bed_mesh");
    REQUIRE(StandardMacros::slot_to_name(StandardMacroSlot::BedLevel) == "bed_level");
    REQUIRE(StandardMacros::slot_to_name(StandardMacroSlot::CleanNozzle) == "clean_nozzle");
    REQUIRE(StandardMacros::slot_to_name(StandardMacroSlot::HeatSoak) == "heat_soak");
}

// Auto-Detection Tests

// HELIX Fallback Tests

TEST_CASE("StandardMacros - HELIX fallbacks", "[standard_macros]") {
    auto& macros = StandardMacros::instance();
    macros.reset();

    helix::PrinterDiscovery hardware;
    json objects = {"extruder", "gcode_macro HELIX_BED_MESH_IF_NEEDED",
                    "gcode_macro HELIX_CLEAN_NOZZLE", "gcode_macro HELIX_BED_MESH_IF_NEEDED"};
    hardware.parse_objects(objects);

    macros.init(hardware);

    SECTION("CleanNozzle: a brush makes the fallback, the firmware's own command beats it") {
        const auto& clean = macros.get(StandardMacroSlot::CleanNozzle);
        const auto reads = [&](const char* y, const char* gcode) {
            const json section = {
                {"gcode", gcode}, {"variable_brush_x", "10"}, {"variable_brush_y", y}};
            hardware.parse_config_keys({{"gcode_macro HELIX_CLEAN_NOZZLE", section}});
            macros.init(hardware);
            return clean.get_macro();
        };
        CHECK(reads("-1", "G0 X{brush_x}").empty());
        CHECK(reads("0", "G0 X{brush_x}") == "HELIX_CLEAN_NOZZLE");
        CHECK(reads("-1", "MY_WIPE") == "HELIX_CLEAN_NOZZLE");
        hardware.parse_gcode_help({{"result", {{"NOZZLE_CLEAN", "Clean the nozzle"}}}});
        macros.init(hardware);
        // A reconnect resolves the slots before the command list is read again.
        hardware.parse_objects(objects);
        macros.init(hardware);
        CHECK(clean.get_macro() == "NOZZLE_CLEAN");
        Config* config = Config::get_instance();
        config->set<std::string>(config->df() + "moonraker_host", "another-printer");
        macros.init(hardware);
        CHECK(clean.is_empty());
    }

    SECTION("BedMesh has HELIX fallback when installed") {
        const auto& bed_mesh = macros.get(StandardMacroSlot::BedMesh);
        REQUIRE(bed_mesh.fallback_macro == "HELIX_BED_MESH_IF_NEEDED");
        REQUIRE(bed_mesh.get_source() == MacroSource::FALLBACK);
    }

    SECTION("Other slots have no fallbacks") {
        for (const auto& slot : macros.all()) {
            INFO(slot.slot_name);
            CHECK((slot.fallback_macro.empty() || slot.slot == StandardMacroSlot::BedMesh));
        }
    }
}

// Reset and Initialization State Tests

// ScrewsTilt slot

TEST_CASE("StandardMacros - ScrewsTilt slot", "[standard_macros][screws_tilt]") {
    auto& macros = StandardMacros::instance();
    macros.reset();

    SECTION("The bare command outranks the heating wrapper") {
        // ZMOD ships both. BED_LEVEL_SCREWS_TUNE does more - homes, heats to
        // 130/80, blocks on TEMPERATURE_WAIT, tares, then calls
        // SCREWS_TILT_CALCULATE - so auto-selecting it would silently turn a ~90s
        // operation into a multi-minute heat cycle for every existing ZMOD user.
        // Probe preparation supplies the tare, so the wrapper stays opt-in.
        helix::PrinterDiscovery zmod;
        json objects = {"extruder", "screws_tilt_adjust", "gcode_macro BED_LEVEL_SCREWS_TUNE",
                        "gcode_macro SCREWS_TILT_CALCULATE"};
        zmod.parse_objects(objects);
        macros.init(zmod);

        REQUIRE(macros.get(StandardMacroSlot::ScrewsTilt).detected_macro ==
                "SCREWS_TILT_CALCULATE");
    }

    SECTION("The wrapper is still taken when it is the only one offered") {
        helix::PrinterDiscovery only_wrapper;
        json objects = {"extruder", "gcode_macro BED_LEVEL_SCREWS_TUNE"};
        only_wrapper.parse_objects(objects);
        macros.init(only_wrapper);

        REQUIRE(macros.get(StandardMacroSlot::ScrewsTilt).detected_macro ==
                "BED_LEVEL_SCREWS_TUNE");
    }

    SECTION("A printer with neither leaves the slot empty - there is no fallback") {
        // Nothing generic can synthesize screw guidance, so unlike BedMesh this
        // slot must NOT acquire a HELIX_* fallback.
        helix::PrinterDiscovery none;
        json objects = {"extruder", "heater_bed"};
        none.parse_objects(objects);
        macros.init(none);

        REQUIRE(macros.get(StandardMacroSlot::ScrewsTilt).is_empty());
    }

    SECTION("A user assignment outranks detection") {
        helix::PrinterDiscovery zmod;
        json objects = {"extruder", "gcode_macro BED_LEVEL_SCREWS_TUNE",
                        "gcode_macro SCREWS_TILT_CALCULATE"};
        zmod.parse_objects(objects);
        macros.init(zmod);
        macros.set_macro(StandardMacroSlot::ScrewsTilt, "BED_LEVEL_SCREWS_TUNE");

        REQUIRE(macros.get(StandardMacroSlot::ScrewsTilt).get_macro() == "BED_LEVEL_SCREWS_TUNE");
    }

    SECTION("Adding the slot did not disturb its neighbours") {
        // The enum is indexed into slots_, so an insertion in the middle is
        // exactly how adjacent slots get silently reassigned.
        helix::PrinterDiscovery hw;
        json objects = {"extruder", "gcode_macro QUAD_GANTRY_LEVEL", "gcode_macro CLEAN_NOZZLE",
                        "gcode_macro BED_MESH_CALIBRATE"};
        hw.parse_objects(objects);
        macros.init(hw);

        REQUIRE(macros.get(StandardMacroSlot::BedLevel).detected_macro == "QUAD_GANTRY_LEVEL");
        REQUIRE(macros.get(StandardMacroSlot::CleanNozzle).detected_macro == "CLEAN_NOZZLE");
        REQUIRE(macros.get(StandardMacroSlot::BedMesh).detected_macro == "BED_MESH_CALIBRATE");
        REQUIRE(macros.get(StandardMacroSlot::ScrewsTilt).is_empty());
    }
}

// ParkToolhead slot

TEST_CASE_METHOD(HelixTestFixture,
                 "Purge and HeatSoak slots agree with discovery's capability scan",
                 "[standard_macros][printer_discovery][macro_patterns]") {
    auto& macros = StandardMacros::instance();

    // Every name either owner has ever recognised. Losing one from the shared
    // table drops it from both the slot and the capability.
    const std::vector<std::string> purge_names = {"PURGE",          "PURGE_LINE", "PRIME_LINE",
                                                  "PURGE_FILAMENT", "LINE_PURGE", "INTRO_LINE"};
    const std::vector<std::string> soak_names = {"HEAT_SOAK", "CHAMBER_SOAK", "SOAK", "BED_SOAK"};
    for (const auto& name : purge_names) {
        INFO("expected purge name: " << name);
        const auto& table = helix::macro_patterns::purge();
        REQUIRE(std::find(table.begin(), table.end(), name) != table.end());
    }
    for (const auto& name : soak_names) {
        INFO("expected heat soak name: " << name);
        const auto& table = helix::macro_patterns::heat_soak();
        REQUIRE(std::find(table.begin(), table.end(), name) != table.end());
    }

    // A printer defining only that one macro: discovery must report the
    // capability with it, and the slot must detect the same macro.
    for (const auto& name : helix::macro_patterns::purge()) {
        INFO("purge name: " << name);
        helix::PrinterDiscovery hw;
        hw.parse_objects(json::array({"extruder", "gcode_macro " + name}));
        macros.reset();
        macros.init(hw);

        REQUIRE(hw.has_purge_line_macro());
        REQUIRE(hw.purge_line_macro() == name);
        REQUIRE(macros.get(StandardMacroSlot::Purge).detected_macro == name);
    }
    for (const auto& name : helix::macro_patterns::heat_soak()) {
        INFO("heat soak name: " << name);
        helix::PrinterDiscovery hw;
        hw.parse_objects(json::array({"extruder", "gcode_macro " + name}));
        macros.reset();
        macros.init(hw);

        REQUIRE(hw.has_heat_soak_macro());
        REQUIRE(hw.heat_soak_macro() == name);
        REQUIRE(macros.get(StandardMacroSlot::HeatSoak).detected_macro == name);
    }

    macros.reset();
}

TEST_CASE_METHOD(HelixTestFixture, "ParkToolhead user override round-trips through config",
                 "[standard_macros][park_toolhead]") {
    auto& macros = StandardMacros::instance();

    // The way Settings persists a pick: the config path, read back by init().
    helix::Config::get_instance()->set<std::string>("/standard_macros/park_toolhead", "MY_PARK");

    macros.reset();
    helix::PrinterDiscovery hw;
    json objects = {"extruder", "gcode_macro MY_PARK"};
    hw.parse_objects(objects);
    macros.init(hw);

    REQUIRE(macros.get(StandardMacroSlot::ParkToolhead).configured_macro == "MY_PARK");
    REQUIRE(macros.get(StandardMacroSlot::ParkToolhead).get_macro() == "MY_PARK");
    REQUIRE(macros.get(StandardMacroSlot::ParkToolhead).get_source() == MacroSource::CONFIGURED);

    // set_macro saves every slot; the park pick must survive a save of another one.
    macros.set_macro(StandardMacroSlot::Purge, "PURGE");
    REQUIRE(helix::Config::get_instance()->get<std::string>("/standard_macros/park_toolhead", "") ==
            "MY_PARK");
}

// Shipped tier — the sequence the printer database ships for one machine

TEST_CASE("StandardMacros - init fills the shipped tier from the printer database",
          "[standard_macros][shipped_macro]") {
    auto& macros = StandardMacros::instance();
    helix::PrinterDiscovery hardware;
    json objects = {"extruder", "heater_bed", "gcode_macro BED_MESH_CALIBRATE"};
    hardware.parse_objects(objects);

    SECTION("a printer with no shipped sequence keeps detection") {
        macros.init(hardware, "Some Random Printer");
        const auto& info = macros.get(StandardMacroSlot::BedMesh);
        CHECK(info.shipped_macro.empty());
        CHECK(info.get_source() == MacroSource::DETECTED);
    }

    SECTION("an unnamed printer fills nothing") {
        // Tests and early startup both reach init() before the printer is known.
        macros.init(hardware, "");
        CHECK(macros.get(StandardMacroSlot::BedMesh).shipped_macro.empty());
    }

    SECTION("the Centauri Carbon's mesh sequence reaches the slot") {
        macros.init(hardware, "Elegoo Centauri Carbon");
        const auto& info = macros.get(StandardMacroSlot::BedMesh);
        REQUIRE_FALSE(info.shipped_macro.empty());
        // The firmware's own mesh macro prepares the machine, takes the bed
        // temperature, and stores the mesh wherever PROFILE= names.
        CHECK(info.shipped_macro.find("BED_TEMP={bed_temp}") != std::string::npos);
        CHECK(info.shipped_macro.find("{profile_arg}") != std::string::npos);
        CHECK(info.get_source() == MacroSource::SHIPPED);
        CHECK(info.get_macro() == info.shipped_macro);
        CHECK(info.shipped_self_prepares);
    }

    macros.reset();
}

TEST_CASE("StandardMacros - the Centauri Carbon's screws tilt follows COSMOS's wrapper",
          "[standard_macros][shipped_macro][screws_tilt]") {
    auto& macros = StandardMacros::instance();
    helix::PrinterDiscovery hardware;
    hardware.parse_objects(json{"extruder", "heater_bed", "gcode_macro SCREWS_TILT_CALCULATE"});
    macros.init(hardware, "Elegoo Centauri Carbon");
    const auto& info = macros.get(StandardMacroSlot::ScrewsTilt);
    REQUIRE(info.get_source() == MacroSource::SHIPPED);

    SECTION("with the wrapper, Klipper's calculation runs under its renamed name") {
        const auto r =
            resolve_macro_script(info, {.screws_tilt_builtin = "SCREWS_TILT_CALCULATE_BASE"});
        CHECK(r.script == "LOAD_CELL_CALIBRATE TARE=TRUE SAVE=TRUE\n"
                          "SCREWS_TILT_CALCULATE_BASE\n"
                          "G90\n"
                          "G1 X128 Y220 Z20 F6000");
        CHECK(r.shipped);
        CHECK(r.self_prepares);
    }

    SECTION("without the wrapper, the stock command runs and gets the app's preparation") {
        const auto r = resolve_macro_script(info, {});
        CHECK(r.script == "SCREWS_TILT_CALCULATE");
        CHECK_FALSE(r.shipped);
        CHECK_FALSE(r.self_prepares);
    }

    macros.reset();
}

namespace {
QuickSlotInput unset(const char* def = "", bool renders = false) {
    return {false, def, renders};
}
QuickSlotInput set(std::string v, bool renders = false) {
    return {true, std::move(v), renders};
}
} // namespace

TEST_CASE("Quick slots: four slots and the LED resolve to what each shows", "[quick_slots]") {
    const auto E = QuickSlotKind::Empty;
    const auto M = QuickSlotKind::Macro;
    const auto L = QuickSlotKind::Light;
    const std::string light(kQuickSlotLight);
    struct Row {
        const char* name;
        std::array<QuickSlotInput, 4> in;
        bool led;
        std::array<QuickSlotKind, 4> shows;
    };
    const Row rows[] = {
        {"light fills the first never-set empty slot",
         {unset("clean_nozzle"), unset("bed_level"), unset(), unset()},
         true,
         {L, E, E, E}},
        {"defaults that resolve keep their macros",
         {unset("clean_nozzle", true), unset("bed_level", true), unset(), unset()},
         true,
         {M, M, L, E}},
        {"cleared slots are never filled",
         {set(""), set(""), set(""), set("")},
         true,
         {E, E, E, E}},
        {"four macros leave no room",
         {set("clean_nozzle", true), set("bed_level", true), set("purge", true),
          set("heat_soak", true)},
         true,
         {M, M, M, M}},
        {"an assigned light shows once",
         {unset("clean_nozzle"), unset("bed_level"), set(light), unset()},
         true,
         {E, E, L, E}},
        {"no controllable LED",
         {set(light), unset("bed_level"), unset(), unset()},
         false,
         {E, E, E, E}},
        // Assigned-but-missing counts as rendering: it shows greyed out.
        {"an assigned macro keeps its slot",
         {set("clean_nozzle", true), unset(), unset(), unset()},
         true,
         {M, L, E, E}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(resolve_quick_slots(row.in, row.led) == row.shows);
    }
}

TEST_CASE("Quick slot picker: shows the resolved value", "[quick_slots]") {
    const std::vector<std::string> names = {"load_filament", "clean_nozzle", "bed_level"};
    // A slot the light fills by default stores "" but shows Light (last entry).
    CHECK(helix::quick_slot_picker_index(QuickSlotKind::Light, "", names) == 4);
    // An assigned light shows Light too.
    CHECK(helix::quick_slot_picker_index(QuickSlotKind::Light, std::string(kQuickSlotLight),
                                         names) == 4);
    // A macro shows its own entry, and an empty slot "(Empty)".
    CHECK(helix::quick_slot_picker_index(QuickSlotKind::Macro, "clean_nozzle", names) == 2);
    CHECK(helix::quick_slot_picker_index(QuickSlotKind::Empty, "", names) == 0);
    // A stored slot this printer cannot run still shows what the user chose.
    CHECK(helix::quick_slot_picker_index(QuickSlotKind::Empty, "bed_level", names) == 3);
}
