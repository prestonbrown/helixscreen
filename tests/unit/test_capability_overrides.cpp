// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "capability_overrides.h"
#include "config.h"
#include "printer_discovery.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;

// OverrideState Parsing Tests

TEST_CASE("CapabilityOverrides - parse_state", "[printer][overrides]") {
    SECTION("Parses 'auto' variants") {
        REQUIRE(CapabilityOverrides::parse_state("auto") == OverrideState::AUTO);
        REQUIRE(CapabilityOverrides::parse_state("AUTO") == OverrideState::AUTO);
        REQUIRE(CapabilityOverrides::parse_state("Auto") == OverrideState::AUTO);
    }

    SECTION("Parses 'enable' variants") {
        REQUIRE(CapabilityOverrides::parse_state("enable") == OverrideState::ENABLE);
        REQUIRE(CapabilityOverrides::parse_state("enabled") == OverrideState::ENABLE);
        REQUIRE(CapabilityOverrides::parse_state("ENABLE") == OverrideState::ENABLE);
        REQUIRE(CapabilityOverrides::parse_state("on") == OverrideState::ENABLE);
        REQUIRE(CapabilityOverrides::parse_state("true") == OverrideState::ENABLE);
        REQUIRE(CapabilityOverrides::parse_state("yes") == OverrideState::ENABLE);
        REQUIRE(CapabilityOverrides::parse_state("1") == OverrideState::ENABLE);
    }

    SECTION("Parses 'disable' variants") {
        REQUIRE(CapabilityOverrides::parse_state("disable") == OverrideState::DISABLE);
        REQUIRE(CapabilityOverrides::parse_state("disabled") == OverrideState::DISABLE);
        REQUIRE(CapabilityOverrides::parse_state("DISABLE") == OverrideState::DISABLE);
        REQUIRE(CapabilityOverrides::parse_state("off") == OverrideState::DISABLE);
        REQUIRE(CapabilityOverrides::parse_state("false") == OverrideState::DISABLE);
        REQUIRE(CapabilityOverrides::parse_state("no") == OverrideState::DISABLE);
        REQUIRE(CapabilityOverrides::parse_state("0") == OverrideState::DISABLE);
    }

    SECTION("Unrecognized values default to AUTO") {
        REQUIRE(CapabilityOverrides::parse_state("") == OverrideState::AUTO);
        REQUIRE(CapabilityOverrides::parse_state("maybe") == OverrideState::AUTO);
        REQUIRE(CapabilityOverrides::parse_state("unknown") == OverrideState::AUTO);
    }
}

// Three-State Logic Tests

TEST_CASE("CapabilityOverrides - is_available logic", "[printer][overrides]") {
    CapabilityOverrides overrides;

    // Create mock printer hardware
    helix::PrinterDiscovery hardware;
    json objects = {"bed_mesh", "quad_gantry_level", "gcode_macro CLEAN_NOZZLE"};
    hardware.parse_objects(objects);
    overrides.bind_hardware(hardware);

    SECTION("AUTO uses detected value") {
        // bed_mesh is detected, should be available
        overrides.set_override(capability::BED_MESH, OverrideState::AUTO);
        REQUIRE(overrides.is_available(capability::BED_MESH));

        // QGL is detected, should be available
        overrides.set_override(capability::QGL, OverrideState::AUTO);
        REQUIRE(overrides.is_available(capability::QGL));

        // z_tilt is NOT detected, should NOT be available
        overrides.set_override(capability::Z_TILT, OverrideState::AUTO);
        REQUIRE_FALSE(overrides.is_available(capability::Z_TILT));

        // chamber is NOT detected, should NOT be available
        overrides.set_override(capability::CHAMBER, OverrideState::AUTO);
        REQUIRE_FALSE(overrides.is_available(capability::CHAMBER));
    }

    SECTION("ENABLE forces capability on") {
        // z_tilt is NOT detected, but ENABLE forces it on
        overrides.set_override(capability::Z_TILT, OverrideState::ENABLE);
        REQUIRE(overrides.is_available(capability::Z_TILT));

        // heat_soak is NOT detected, but ENABLE forces it on
        overrides.set_override(capability::HEAT_SOAK, OverrideState::ENABLE);
        REQUIRE(overrides.is_available(capability::HEAT_SOAK));
    }

    SECTION("DISABLE forces capability off") {
        // bed_mesh IS detected, but DISABLE forces it off
        overrides.set_override(capability::BED_MESH, OverrideState::DISABLE);
        REQUIRE_FALSE(overrides.is_available(capability::BED_MESH));

        // QGL IS detected, but DISABLE forces it off
        overrides.set_override(capability::QGL, OverrideState::DISABLE);
        REQUIRE_FALSE(overrides.is_available(capability::QGL));
    }
}

TEST_CASE("CapabilityOverrides - speaker and LED overrides", "[printer][overrides]") {
    struct Row {
        const char* capability;
        const char* detected_object;
        bool (CapabilityOverrides::*has)() const;
    };
    const Row rows[] = {
        {capability::SPEAKER, "output_pin beeper", &CapabilityOverrides::has_speaker},
        {capability::LED, "led chamber_light", &CapabilityOverrides::has_led},
    };
    for (const auto& row : rows) {
        INFO(row.capability);
        CapabilityOverrides overrides;
        helix::PrinterDiscovery with, without;
        with.parse_objects(json{row.detected_object});
        without.parse_objects(json{"bed_mesh"});

        // AUTO follows detection (unit tests have no sound backend to add a speaker).
        overrides.set_override(row.capability, OverrideState::AUTO);
        overrides.bind_hardware(with);
        CHECK((overrides.*row.has)());
        overrides.bind_hardware(without);
        CHECK_FALSE((overrides.*row.has)());

        overrides.set_override(row.capability, OverrideState::ENABLE);
        CHECK((overrides.*row.has)());
        CHECK(overrides.is_forced_on(row.capability));

        overrides.bind_hardware(with);
        overrides.set_override(row.capability, OverrideState::DISABLE);
        CHECK_FALSE((overrides.*row.has)());
    }
}

TEST_CASE("CapabilityOverrides - a saved override loads back from the printer's config",
          "[printer][overrides]") {
    CapabilityOverrides overrides;
    helix::Config* cfg = helix::Config::get_instance();
    const std::string path = cfg->df() + "capability_overrides/led";
    const std::string before = cfg->get<std::string>(path, "auto");
    cfg->set<std::string>(path, "disable");
    overrides.load_from_config();
    cfg->set<std::string>(path, before);
    CHECK(overrides.get_override(capability::LED) == OverrideState::DISABLE);
}

TEST_CASE("CapabilityOverrides - only Kalico offers heater interrupt and MPC",
          "[printer][overrides]") {
    for (const auto supports : {&CapabilityOverrides::supports_heater_interrupt,
                                &CapabilityOverrides::supports_mpc_calibration}) {
        CapabilityOverrides overrides;
        // No hardware yet: nothing is supported.
        CHECK_FALSE((overrides.*supports)());
        helix::PrinterDiscovery hardware;
        overrides.bind_hardware(hardware);
        CHECK_FALSE((overrides.*supports)());
        hardware.set_is_kalico(true);
        overrides.bind_hardware(hardware);
        CHECK((overrides.*supports)());
    }
}

TEST_CASE("CapabilityOverrides - is_forced_on", "[capability_overrides]") {
    CapabilityOverrides overrides;

    SECTION("ENABLE on an undetected capability is forced on") {
        helix::PrinterDiscovery hardware;
        overrides.bind_hardware(hardware);
        overrides.set_override(capability::QGL, OverrideState::ENABLE);
        CHECK(overrides.is_forced_on(capability::QGL));
    }

    SECTION("ENABLE on a detected capability is not") {
        helix::PrinterDiscovery hardware;
        hardware.parse_objects(json{"quad_gantry_level"});
        overrides.bind_hardware(hardware);
        overrides.set_override(capability::QGL, OverrideState::ENABLE);
        CHECK_FALSE(overrides.is_forced_on(capability::QGL));
    }

    SECTION("AUTO and DISABLE are not") {
        helix::PrinterDiscovery hardware;
        overrides.bind_hardware(hardware);
        overrides.set_override(capability::QGL, OverrideState::AUTO);
        CHECK_FALSE(overrides.is_forced_on(capability::QGL));
        overrides.set_override(capability::QGL, OverrideState::DISABLE);
        CHECK_FALSE(overrides.is_forced_on(capability::QGL));
    }
}
