// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_mock_m1d.cpp
 * @brief The Sovol M1D mock persona stands in for the printer
 */

#include "../lvgl_test_fixture.h"
#include "app_globals.h"
#include "moonraker_client_mock.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "test_helpers/mock_personas.h"
#include "tool_heaters.h"

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;

TEST_CASE_METHOD(LVGLTestFixture, "M1D mock is detected, and T<n> moves the active nozzle",
                 "[mock_m1d]") {
    helix::test::PersonaEnv env("m1d");
    MoonrakerClientMock client(helix::mock::PrinterType::SOVOL_M1D, 100.0);
    CHECK(PrinterDetector::auto_detect(client.hardware()).type_name == "Sovol M1D Essential");
    helix::test::PersonaEnv advanced_env("m1d_advanced");
    MoonrakerClientMock advanced(helix::mock::PrinterType::SOVOL_M1D_ADVANCED, 100.0);
    CHECK(PrinterDetector::auto_detect(advanced.hardware()).type_name == "Sovol M1D Advanced");

    helix::PrinterState& printer = get_printer_state();
    printer.init_subjects(false);
    helix::PrinterTemperatureState& temps = printer.temperature_state();
    temps.init_extruders(client.hardware().heaters(),
                         helix::tool_heaters::resolve(client.hardware()));
    client.register_notify_update(
        [&printer](const json& n) { printer.update_from_status(n["params"][0]); });

    for (const char* nozzle : {"3", "5"}) {
        client.gcode_script(std::string("T") + nozzle);
        process_lvgl(100);
        CHECK(temps.active_extruder_name() == std::string("heater_generic Nozzle_") + nozzle);
    }
}
