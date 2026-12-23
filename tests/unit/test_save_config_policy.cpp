// SPDX-License-Identifier: GPL-3.0-or-later

// Whether a SAVE_CONFIG may skip the Klipper restart. Only a firmware that takes
// RESTART=0 (Kalico) may, and only when every pending item is one the command
// that staged it already applied to the running Klipper. Anything else keeps
// its old value until a restart, so it restarts.

#include "moonraker_advanced_api.h"
#include "printer_discovery.h"
#include "save_config_live.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterDiscovery;
using helix::save_config::restart_required;
using nlohmann::json;

namespace {

PrinterDiscovery kalico(json objects = json::array()) {
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    hw.apply_printer_info(json{{"app", "Kalico"}, {"software_version", "v2025.1"}});
    return hw;
}

} // namespace

TEST_CASE("save config: on Kalico a PID result is live and an MPC result is not",
          "[save_config_policy]") {
    const PrinterDiscovery hw = kalico();
    CHECK_FALSE(restart_required(
        hw, json{{"extruder", {{"pid_version", "1"}, {"control", "pid"}, {"pid_kp", "22.1"}}},
                 {"heater_bed", {{"control", "pid_v"}, {"pid_ki", "1.2"}}},
                 {"pid_profile extruder hot", {{"pid_kd", "101.0"}}}}));
    CHECK(restart_required(hw, json{{"extruder", {{"control", "mpc"}}}}));
    CHECK(restart_required(hw, json{{"extruder", {{"block_heat_capacity", "18.4"}}}}));
    // A heater option PID calibration never stages.
    CHECK(restart_required(hw, json{{"extruder", {{"rotation_distance", "22"}}}}));
    // A section that only starts like a heater.
    CHECK(restart_required(hw, json{{"extruder_stepper belt", {{"pid_kp", "1"}}}}));
}

TEST_CASE("save config: on Kalico an input shaper result is live only with [input_shaper]",
          "[save_config_policy]") {
    const json shaper = {{"input_shaper", {{"shaper_type_x", "mzv"}, {"shaper_freq_x", "52.0"}}}};
    CHECK_FALSE(restart_required(kalico(json::array({"input_shaper"})), shaper));
    CHECK(restart_required(kalico(), shaper));
}
