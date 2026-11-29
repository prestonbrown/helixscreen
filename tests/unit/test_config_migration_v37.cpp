// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Exercises the v36 -> v37 config migration: a filament sensor stored at role "none" is
// kept as the user's choice, and no other sensor changes.

#include "config.h"
#include "config_migrations.h"
#include "json_utils.h"
#include "wizard_config_paths.h"

#include <optional>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using nlohmann::json;

namespace {

json migrate(json sensors) {
    json config{{"config_version", 36},
                {"printers",
                 {{"default",
                   {{"wizard_completed", true},
                    {"filament_sensors", {{"master_enabled", true}, {"sensors", sensors}}}}}}}};
    helix::config_detail::run_versioned_migrations(config, "");
    REQUIRE(config["config_version"] == helix::kCurrentConfigVersion);
    return config["printers"]["default"]["filament_sensors"]["sensors"];
}

} // namespace

TEST_CASE("v37 keeps a filament sensor stored at none as the user's choice",
          "[config][migration][1888]") {
    const json sensors =
        migrate(json::array({{{"klipper_name", "filament_switch_sensor a"}, {"role", "none"}},
                             {{"klipper_name", "filament_switch_sensor b"}}}));
    for (const auto& sensor : sensors) {
        CAPTURE(sensor.dump());
        CHECK(helix::json_util::read_field<bool>(sensor, helix::wizard::kSensorRoleUserSet) ==
              std::optional<bool>(true));
    }
}

TEST_CASE("v37 leaves an assigned or already marked filament sensor as it is",
          "[config][migration][1888]") {
    const json sensors =
        json::array({{{"klipper_name", "filament_switch_sensor a"}, {"role", "runout"}},
                     {{"klipper_name", "filament_switch_sensor b"},
                      {"role", "none"},
                      {helix::wizard::kSensorRoleUserSet, false}}});
    CHECK(migrate(sensors) == sensors);
}
