// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_mock_phase_stepping.cpp
 * @brief The U1 mock's phase stepping, as firmware 2.2.0 reports it: the
 *        stepper_resonance_calibrate object in queries and subscriptions, the
 *        calibration and saved-switch commands, and the machine state a web UI
 *        sets while a routine runs.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/scoped_env.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

namespace {

json status_from(MoonrakerClientMock& mock, const char* method,
                 const std::vector<std::string>& names) {
    json objects = json::object();
    for (const auto& n : names) {
        objects[n] = nullptr;
    }
    json response;
    mock.send_jsonrpc(
        method, json{{"objects", objects}}, [&response](const json& r) { response = r; },
        [](const MoonrakerError&) {});
    return response["result"]["status"];
}

json phase(MoonrakerClientMock& mock) {
    return status_from(mock, "printer.objects.query",
                       {"stepper_resonance_calibrate"})["stepper_resonance_calibrate"];
}

struct U1MockFixture : LVGLTestFixture {
    ScopedEnv printer_env{"HELIX_MOCK_PRINTER", nullptr};
};

} // namespace

TEST_CASE_METHOD(U1MockFixture, "U1 mock: phase stepping is reported to queries and subscriptions",
                 "[mock][snapmaker][stepper_resonance_cal]") {
    ScopedEnv uncalibrated{"HELIX_MOCK_PHASE_STEPPING", nullptr};
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::SNAPMAKER_U1);

    for (const char* method : {"printer.objects.query", "printer.objects.subscribe"}) {
        INFO(method);
        const json s = status_from(mock, method, {"stepper_resonance_calibrate"});
        REQUIRE(s.contains("stepper_resonance_calibrate"));
        CHECK(s["stepper_resonance_calibrate"]["calibration_valid"] == false);
        CHECK(s["stepper_resonance_calibrate"]["auto_enable"] == true);
    }
}

TEST_CASE_METHOD(U1MockFixture, "U1 mock: HELIX_MOCK_PHASE_STEPPING=calibrated starts calibrated",
                 "[mock][snapmaker][stepper_resonance_cal]") {
    ScopedEnv calibrated{"HELIX_MOCK_PHASE_STEPPING", "calibrated"};
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::SNAPMAKER_U1);
    CHECK(phase(mock)["calibration_valid"] == true);
}

TEST_CASE_METHOD(U1MockFixture, "U1 mock: the calibration and saved switch change the report",
                 "[mock][snapmaker][stepper_resonance_cal]") {
    ScopedEnv uncalibrated{"HELIX_MOCK_PHASE_STEPPING", nullptr};
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::SNAPMAKER_U1);
    REQUIRE(phase(mock)["calibration_valid"] == false);

    REQUIRE(mock.gcode_script("STEPPER_RESONANCE_FACTORY_CALIBRATE") == 0);
    CHECK(phase(mock)["calibration_valid"] == true);
    CHECK(phase(mock)["state"] == "completed");

    REQUIRE(mock.gcode_script("PHASE_STEPPING_AUTO_ENABLE ENABLE=0") == 0);
    CHECK(phase(mock)["auto_enable"] == false);

    // A web UI marks the routine in the machine state, and clears it after.
    REQUIRE(mock.gcode_script("SET_MAIN_STATE MAIN_STATE=STEPPER_RESONANCE_CALIBRATE") == 0);
    const auto main_state = [&] {
        return status_from(mock, "printer.objects.query",
                           {"machine_state_manager"})["machine_state_manager"]["main_state"];
    };
    CHECK(main_state() == 14);
    REQUIRE(mock.gcode_script("EXIT_TO_IDLE") == 0);
    CHECK(main_state() == 0);
}
