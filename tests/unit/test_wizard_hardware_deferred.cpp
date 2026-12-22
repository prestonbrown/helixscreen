// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// #1160: the setup wizard can finish while Klipper is in `error`, so that state
// is not a dead end. But discovery never runs in that state, so every hardware
// picker is empty and the user selects nothing. Committing that emptiness as
// the printer's expected-hardware snapshot would make the first boot where
// Klipper DOES come up report every fan, filament sensor and LED as newly
// appeared.
//
// The snapshot is deferred instead: a per-printer marker records the debt, the
// first successful discovery accepts what is there as expected, and the user is
// offered the hardware steps their broken printer made them skip.
//
// The LVGL-side glue (ui_wizard_complete, the modal, the targeted session) is
// covered by the wizard UI tests; what is exercised here is the decision itself,
// the per-printer storage, and the discovery-side snapshot write.

#include "../helix_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "config.h"
#include "hardware_inventory.h"
#include "hardware_validator.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "wizard_step.h"
#include "wizard_step_logic.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;
using helix::wizard::StepId;
using namespace helix;

namespace {

// Two configured printers, "printer-a" active — the shape that catches a marker
// stored at the config root instead of under df() (cf. #1162 for `preset`).
class DeferredHardwareFixture : public HelixTestFixture {
  protected:
    Config config;
    MoonrakerClientMock client;

    DeferredHardwareFixture() {
        ConfigTestAccess::data(config) = {{"config_version", kCurrentConfigVersion},
                                          {"active_printer_id", "printer-a"},
                                          {"printers",
                                           {{"printer-a", {{"moonraker_host", "192.168.1.10"}}},
                                            {"printer-b", {{"moonraker_host", "192.168.1.11"}}}}}};
        ConfigTestAccess::active_printer_id(config) = "printer-a";
        // In-memory only: an empty path makes save() a no-op, so nothing here
        // touches the real settings.json.
        ConfigTestAccess::path(config) = "";
    }

    std::vector<std::string> expected_hardware() {
        std::vector<std::string> names;
        const auto inventory = helix::inventory::Inventory::load(config);
        for (const auto& [name, state] : inventory.entries()) {
            names.push_back(name);
        }
        return names;
    }

    bool has_expected_key() {
        return ConfigTestAccess::data(config).contains(
            json::json_pointer(config.df() + "hardware/inventory"));
    }

    bool marker_key_present() {
        return ConfigTestAccess::data(config).contains(
            json::json_pointer(config.df() + helix::kWizardHardwareSetupDeferred));
    }

    static std::vector<helix::StepSkip> all_visible() {
        std::vector<helix::StepSkip> v;
        for (int i = 0; i < helix::wizard::STEP_COUNT; ++i) {
            v.push_back({static_cast<StepId>(i), false});
        }
        return v;
    }

    static void skip(std::vector<helix::StepSkip>& v, StepId id) {
        for (auto& e : v) {
            if (e.id == id) {
                e.skipped = true;
            }
        }
    }

    static bool contains(const std::vector<std::string>& v, const std::string& s) {
        return std::find(v.begin(), v.end(), s) != v.end();
    }
};

TEST_CASE_METHOD(DeferredHardwareFixture,
                 "Deferred hardware: only a Klipper-down run with nothing picked records a debt",
                 "[wizard][hardware][deferred][preset]") {
    struct Row {
        const char* name;
        bool owed_before;
        bool discovery_succeeded;
        bool has_entries; // a preset supplies names even with Klipper unreachable
        bool deferred;
    };
    const Row rows[] = {
        {"Klipper down, nothing picked", false, false, false, true},
        {"Klipper down, preset names", false, false, true, false},
        {"Klipper up, everything declined", false, true, false, false},
        {"normal completion", false, true, true, false},
        {"re-run that reaches Klipper", true, true, true, false},
    };
    const auto pristine = ConfigTestAccess::data(config);
    for (const auto& row : rows) {
        INFO(row.name);
        ConfigTestAccess::data(config) = pristine;
        if (row.owed_before) {
            REQUIRE(helix::wizard_apply_hardware_snapshot_decision(&config, false, false));
        }
        CHECK(helix::wizard_apply_hardware_snapshot_decision(&config, row.discovery_succeeded,
                                                             row.has_entries) == row.deferred);
        CHECK(helix::wizard_hardware_setup_deferred(&config) == row.deferred);
        // The snapshot is owed, never written empty, and no debt means no marker.
        CHECK_FALSE(has_expected_key());
        if (!row.owed_before) {
            CHECK(marker_key_present() == row.deferred);
        }
    }
}

TEST_CASE_METHOD(DeferredHardwareFixture,
                 "Deferred hardware: the marker is per-printer, not per-config",
                 "[wizard][hardware][deferred][multi-printer]") {
    REQUIRE(helix::wizard_apply_hardware_snapshot_decision(&config, false, false));

    // A second printer inherits nothing, and settling its absent debt settles nothing.
    REQUIRE(config.set_active_printer("printer-b"));
    CHECK_FALSE(helix::wizard_hardware_setup_deferred(&config));
    CHECK_FALSE(helix::wizard_clear_hardware_setup_deferred(&config));

    // With both owing, settling one leaves the other standing.
    REQUIRE(helix::wizard_apply_hardware_snapshot_decision(&config, false, false));
    CHECK(helix::wizard_clear_hardware_setup_deferred(&config));
    CHECK_FALSE(helix::wizard_hardware_setup_deferred(&config));
    REQUIRE(config.set_active_printer("printer-a"));
    CHECK(helix::wizard_hardware_setup_deferred(&config));

    CHECK(config.get<bool>(
        std::string("/printers/printer-a/") + helix::kWizardHardwareSetupDeferred, false));
    CHECK_FALSE(
        ConfigTestAccess::data(config).contains(std::string(helix::kWizardHardwareSetupDeferred)));
}

TEST_CASE_METHOD(DeferredHardwareFixture,
                 "Deferred hardware: the first successful discovery writes the owed snapshot once",
                 "[wizard][hardware][deferred]") {
    client.set_heaters({"extruder", "heater_bed"});
    client.set_fans({"fan", "heater_fan hotend_fan", "controller_fan board_fan"});
    client.set_leds({"neopixel case_lights"});
    client.set_filament_sensors({"filament_switch_sensor runout"});
    HardwareValidator::set_inventory_state(&config, "AFC", helix::inventory::Stored::Ignored);

    // Config as a Klipper-down wizard leaves it floods with new hardware.
    HardwareValidator before;
    REQUIRE_FALSE(before.validate(&config, client.hardware()).newly_discovered.empty());

    CHECK(HardwareValidator::acknowledge_discovered_hardware(&config, client.hardware()) > 0);
    const auto expected = expected_hardware();
    for (const char* name : {"fan", "heater_fan hotend_fan", "controller_fan board_fan",
                             "neopixel case_lights", "filament_switch_sensor runout"}) {
        CAPTURE(name);
        CHECK(contains(expected, name));
    }
    CHECK(helix::inventory::Inventory::load(config).stored("AFC") ==
          helix::inventory::Stored::Ignored);

    HardwareValidator after;
    CHECK(after.validate(&config, client.hardware()).newly_discovered.empty());

    // A reconnect re-runs discovery: nothing is appended.
    CHECK(HardwareValidator::acknowledge_discovered_hardware(&config, client.hardware()) == 0);
    CHECK(expected_hardware().size() == expected.size());
}

TEST_CASE_METHOD(DeferredHardwareFixture,
                 "Deferred hardware: accepting discovery records the filament system, not its "
                 "sensors",
                 "[wizard][hardware][deferred][ams]") {
    // A detected filament system is accepted like any other hardware, so it warns
    // when it goes away. The backend's own conventional sensors have no row.
    client.set_heaters({"extruder"});
    client.set_fans({"fan"});
    client.set_additional_objects({"mmu"});
    client.set_filament_sensors({"filament_switch_sensor extruder",
                                 "filament_switch_sensor toolhead",
                                 "filament_switch_sensor runout"});

    HardwareValidator::acknowledge_discovered_hardware(&config, client.hardware());

    auto expected = expected_hardware();
    CHECK(contains(expected, "mmu"));
    CHECK_FALSE(contains(expected, "AFC"));
    CHECK_FALSE(contains(expected, "toolchanger"));
    CHECK_FALSE(contains(expected, "filament_switch_sensor extruder"));
    CHECK_FALSE(contains(expected, "filament_switch_sensor toolhead"));
    // The standalone runout switch is not AMS-managed and must be recorded.
    CHECK(contains(expected, "filament_switch_sensor runout"));
}

TEST_CASE_METHOD(DeferredHardwareFixture,
                 "Deferred hardware: the offer runs the visible hardware steps in wizard order",
                 "[wizard][hardware][deferred][steps][preset]") {
    struct Row {
        const char* name;
        std::vector<StepId> skipped;
        std::vector<StepId> offered; // never language, WiFi, connection or the other setup pages
    };
    const Row rows[] = {
        {"everything visible",
         {},
         {StepId::PrinterIdentify, StepId::HeaterSelect, StepId::FanSelect, StepId::AmsIdentify,
          StepId::LedSelect, StepId::FilamentSensor}},
        {"nothing for three of them",
         {StepId::AmsIdentify, StepId::LedSelect, StepId::FilamentSensor},
         {StepId::PrinterIdentify, StepId::HeaterSelect, StepId::FanSelect}},
        {"a preset collapses them all",
         {StepId::PrinterIdentify, StepId::HeaterSelect, StepId::FanSelect, StepId::AmsIdentify,
          StepId::LedSelect, StepId::FilamentSensor},
         {}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        auto v = all_visible();
        for (StepId id : row.skipped) {
            skip(v, id);
        }
        CHECK(helix::wizard_deferred_hardware_steps(v) == row.offered);
    }
}

} // namespace
