// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_nozzle_clean_capability.cpp
 * @brief The nozzle_clean capability sees the user's own macro assignment (#1354), and
 *        PrinterDiscovery and StandardMacros read one name table (macro_patterns.h).
 */

#include "../helix_test_fixture.h"
#include "capability_overrides.h"
#include "config.h"
#include "macro_patterns.h"
#include "printer_discovery.h"
#include "standard_macros.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;

namespace {

/**
 * Config sandboxing comes from HelixTestFixture (reset_config_singleton() gives
 * every test an empty, temp-path Config). StandardMacros is a process singleton
 * whose configured_macro survives reset() by design — it is user config — so the
 * destructor clears it through the same config path init() reads, rather than
 * leaving "CLEAN" latched for every later test in the shard.
 */
class NozzleCleanCapabilityFixture : public HelixTestFixture {
  public:
    NozzleCleanCapabilityFixture() {
        assign_clean_nozzle("");
    }

    ~NozzleCleanCapabilityFixture() override {
        assign_clean_nozzle("");
        helix::PrinterDiscovery empty;
        StandardMacros::instance().init(empty);
        StandardMacros::instance().reset();
    }

    /// Write the user's slot assignment the way Settings > Macro Buttons does.
    static void assign_clean_nozzle(const std::string& macro) {
        helix::Config* cfg = helix::Config::get_instance();
        cfg->set<std::string>("/standard_macros/clean_nozzle", macro);
    }

    /// Build a discovery from a list of Klipper object names.
    static helix::PrinterDiscovery discover(const std::vector<std::string>& objects) {
        helix::PrinterDiscovery hardware;
        json list = json::array();
        for (const auto& name : objects) {
            list.push_back(name);
        }
        hardware.parse_objects(list);
        return hardware;
    }

    /// Run the production resolution order: StandardMacros first, then capabilities.
    static bool resolve_nozzle_clean(const helix::PrinterDiscovery& hardware) {
        StandardMacros::instance().init(hardware);
        CapabilityOverrides overrides;
        overrides.bind_hardware(hardware);
        return overrides.has_nozzle_clean();
    }
};

} // namespace

TEST_CASE_METHOD(NozzleCleanCapabilityFixture,
                 "nozzle_clean - capability from a macro name or the user's assignment",
                 "[1354][printer][overrides][standard_macros]") {
    struct Row {
        const char* name;
        const char* defined;  // the printer's macro
        const char* assigned; // the user's slot assignment
        bool detected, granted, missing;
    };
    const Row rows[] = {
        {"a recognised name", "CLEAN_NOZZLE", "", true, true, false},
        {"a user-assigned macro", "CLEAN", "CLEAN", false, true, false},
        // Presets seed assignments from a template machine; granting one of these
        // advertises a button that only answers "Unknown command".
        {"an assignment the printer lacks", "SOMETHING_ELSE", "CLEAN", false, false, true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        StandardMacros::instance().reset();
        assign_clean_nozzle(row.assigned);
        auto hardware =
            discover({"extruder", "heater_bed", std::string("gcode_macro ") + row.defined});

        CHECK(hardware.has_nozzle_clean_macro() == row.detected);
        CHECK(resolve_nozzle_clean(hardware) == row.granted);
        const auto& slot = StandardMacros::instance().get(StandardMacroSlot::CleanNozzle);
        CHECK(slot.has_missing_macro() == row.missing);
        if (row.granted && *row.assigned) {
            CHECK(slot.get_macro() == row.assigned);
            CHECK(slot.get_source() == MacroSource::CONFIGURED);
        }
        CHECK(StandardMacros::instance().has_configured_macro(
                  StandardMacroSlot::CleanNozzle, hardware) == (row.granted && *row.assigned));

        // A DISABLE override wins over either source.
        CapabilityOverrides overrides;
        overrides.bind_hardware(hardware);
        overrides.set_override(capability::NOZZLE_CLEAN, OverrideState::DISABLE);
        CHECK_FALSE(overrides.has_nozzle_clean());
    }
}

TEST_CASE_METHOD(NozzleCleanCapabilityFixture,
                 "nozzle_clean - both consumers read the same name table",
                 "[1354][printer][overrides][standard_macros]") {
    const auto& patterns = helix::macro_patterns::clean_nozzle();
    REQUIRE_FALSE(patterns.empty());

    // Every name in the shared table must satisfy BOTH consumers. Re-forking
    // either list shows up here as a name one of them no longer accepts.
    for (const auto& name : patterns) {
        INFO("shared pattern: " << name);

        auto hardware = discover({"extruder", "gcode_macro " + name});

        // Consumer 1: PrinterDiscovery's cached scan, which backs the capability.
        REQUIRE(hardware.has_nozzle_clean_macro());
        REQUIRE(hardware.nozzle_clean_macro() == name);

        // Consumer 2: StandardMacros' CleanNozzle slot detection.
        StandardMacros::instance().init(hardware);
        REQUIRE(StandardMacros::instance().get(StandardMacroSlot::CleanNozzle).detected_macro ==
                name);
    }
}
