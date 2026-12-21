// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The mock's helix_lane_pa companion (HELIX_MOCK_MATERIAL_ZOFFSET=helix_macro): the table
// HELIX_PA_TABLE loads and what a print start applies from it.

#include "../test_helpers/scoped_env.h"
#include "core/gcode_filename.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;

namespace {

constexpr const char* kJob = "3DBenchy.gcode";

struct CompanionMock {
    helix::ScopedEnv mode{"HELIX_MOCK_MATERIAL_ZOFFSET", "helix_macro"};
    MoonrakerClientMock mock{MoonrakerClientMock::PrinterType::VORON_24};

    CompanionMock() {
        REQUIRE(mock.gcode_script("SAVE_VARIABLE VARIABLE=helix_material_pa_enabled VALUE=1") == 0);
    }

    json status() const {
        return mock.impl().material_zoffset_status_json();
    }
    std::string material_pa_applied() const {
        return status()["gcode_macro _HELIX_MATERIAL_PA"]["applied"].get<std::string>();
    }
};

} // namespace

TEST_CASE("a print start applies the lane's row once the table is loaded",
          "[lane_pa][mock][material_zoffset]") {
    CompanionMock rig;
    // CLEAR and the rows arrive as one script, as the app sends them.
    REQUIRE(rig.mock.gcode_script(std::string("HELIX_PA_TABLE CLEAR=1\nHELIX_PA_TABLE FILE=") +
                                  kJob + " LANE=0 EXTRUDER=extruder PA=0.04500") == 0);

    REQUIRE(rig.mock.impl().start_print_internal(kJob));

    CHECK(rig.material_pa_applied() == "LANE");
    const json rows = rig.status()["helix_lane_pa"]["job_rows"];
    REQUIRE(rows.contains("0"));
    CHECK(rows["0"]["k"].get<double>() == Catch::Approx(0.045));
}

TEST_CASE("a table that lands after the print start leaves the start on the material entry",
          "[lane_pa][mock][material_zoffset]") {
    CompanionMock rig;
    REQUIRE(rig.mock.impl().start_print_internal(kJob));
    CHECK(rig.material_pa_applied() == "CONFIG");

    REQUIRE(rig.mock.gcode_script(std::string("HELIX_PA_TABLE FILE=") + kJob +
                                  " LANE=0 EXTRUDER=extruder PA=0.04500") == 0);
    CHECK(rig.status()["helix_lane_pa"]["job_rows"].contains("0"));
}

TEST_CASE("a table for another file is not the job's", "[lane_pa][mock][material_zoffset]") {
    CompanionMock rig;
    REQUIRE(rig.mock.gcode_script("HELIX_PA_TABLE FILE=other.gcode LANE=0 EXTRUDER=extruder "
                                  "PA=0.04500") == 0);
    REQUIRE(rig.mock.impl().start_print_internal(kJob));
    CHECK(rig.material_pa_applied() == "CONFIG");
    CHECK(rig.status()["helix_lane_pa"]["job_rows"].empty());
}

TEST_CASE("a print of an edited copy of the file gets its table",
          "[lane_pa][mock][material_zoffset]") {
    CompanionMock rig;
    REQUIRE(rig.mock.gcode_script(std::string("HELIX_PA_TABLE FILE=") + kJob +
                                  " LANE=0 EXTRUDER=extruder PA=0.04500") == 0);
    // What a start with an unchecked pre-print operation prints instead of the file.
    const std::string staged = helix::gcode::make_rewritten_gcode_path(kJob);
    REQUIRE(staged != kJob);
    REQUIRE(rig.mock.impl().start_print_internal(staged));

    CHECK(rig.material_pa_applied() == "LANE");
    CHECK(rig.status()["helix_lane_pa"]["job_rows"].contains("0"));
}

TEST_CASE("a lane row applies at print start with the material switch off",
          "[lane_pa][mock][material_zoffset]") {
    CompanionMock rig;
    REQUIRE(rig.mock.gcode_script("SAVE_VARIABLE VARIABLE=helix_material_pa_enabled VALUE=0") == 0);
    REQUIRE(rig.mock.gcode_script(std::string("HELIX_PA_TABLE FILE=") + kJob +
                                  " LANE=0 EXTRUDER=extruder PA=0.04500") == 0);
    REQUIRE(rig.mock.impl().start_print_internal(kJob));
    CHECK(rig.material_pa_applied() == "LANE");
}
