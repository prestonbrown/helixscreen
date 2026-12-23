// SPDX-License-Identifier: GPL-3.0-or-later

// What a finished calibration offers, and what each choice says it does.

#include "ui_calibration_result.h"
#include "ui_calibration_time.h"

#include "calibration_result_choices.h"
#include "printer_discovery.h"

#include <lvgl.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::calibration;
using helix::PrinterDiscovery;
using nlohmann::json;

namespace {

PrinterDiscovery kalico() {
    PrinterDiscovery hw;
    hw.parse_objects(json::array());
    hw.apply_printer_info(json{{"app", "Kalico"}, {"software_version", "v2025.1"}});
    return hw;
}

} // namespace

TEST_CASE("Other staged results are named, and only this result decides in use",
          "[calibration_result]") {
    const json both = {{"extruder", {{"control", "pid"}, {"pid_kp", "22.1"}}},
                       {"probe", {{"z_offset", "1.234"}}}};
    const auto is_extruder = [](const std::string& s) { return s == "extruder"; };
    const ResultFacts facts = staged_result_facts(kalico(), both, is_extruder);
    REQUIRE(facts.also_staged == std::vector<std::string>{"probe"});
    // The probe's offset needs a restart, the extruder's PID is live on Kalico.
    CHECK(facts.live);
    CHECK(facts.save_restarts);
    CHECK(result_choices(facts).also_staged == std::vector<std::string>{"probe"});
    CHECK(helix::calibration::result_save_line(result_choices(facts)).find("probe") !=
          std::string::npos);
}
