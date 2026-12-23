// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "capability_overrides.h"
#include "config.h"
#include "printer_discovery.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;

// Three-State Logic Tests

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
