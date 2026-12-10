// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Exercises the v35 -> v36 config migration: a printer whose preset was merged
// without its wizard completing records that preset as applied, and nothing else
// about it changes.

#include "config.h"
#include "config_migrations.h"
#include "wizard_config_paths.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using nlohmann::json;

namespace {

json migrate(json printers) {
    json config{{"config_version", 35}, {"printers", std::move(printers)}};
    helix::config::detail::run_versioned_migrations(config, "");
    REQUIRE(config["config_version"] == helix::kCurrentConfigVersion);
    return config["printers"];
}

} // namespace

TEST_CASE("v36 marks a printer whose preset was merged without the wizard as provisioned",
          "[config][migration][1888]") {
    const json added = {{"type", "Elegoo Centauri Carbon"},
                        {"preset", "cc1"},
                        {"fans", {{"part", "fan_generic aux_fan"}}}};
    const json printers = migrate({{"printer-2", added}});

    json expected = added;
    expected[helix::wizard::kPresetApplied] = "cc1";
    CHECK(printers["printer-2"] == expected);
}

TEST_CASE("v36 leaves printers it cannot call provisioned as they are",
          "[config][migration][1888]") {
    const json printers = {
        {"wizard_done", {{"type", "Voron 2.4"}, {"preset", "voron"}, {"wizard_completed", true}}},
        {"no_type", {{"preset", "cc1"}}},
        {"marked",
         {{"type", "Elegoo Centauri Carbon"},
          {"preset", "cc1"},
          {helix::wizard::kPresetApplied, "cc1_variant"}}}};
    CHECK(migrate(printers) == printers);
}

// The saved-type connect path merges the preset the type resolves to without saving its
// name, and resolving it needs the printer database, so the mark records the type.
TEST_CASE("v36 marks a printer with a type and no preset name by its type",
          "[config][migration][1888]") {
    const json added = {{"type", "Elegoo Centauri Carbon"},
                        {"fans", {{"part", "fan_generic aux_fan"}}}};
    const json printers = migrate({{"printer-2", added}});

    json expected = added;
    expected[helix::wizard::kPresetApplied] =
        std::string(helix::wizard::kPresetAppliedForType) + "Elegoo Centauri Carbon";
    CHECK(printers["printer-2"] == expected);
}
