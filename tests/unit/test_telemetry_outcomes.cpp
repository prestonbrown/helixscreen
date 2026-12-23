// SPDX-License-Identifier: GPL-3.0-or-later

// The fixed classes the outcome events send in place of the printer's words.

#include "ams_types.h"
#include "system/telemetry_outcomes.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::telemetry::classify_failure;
using helix::telemetry::failure_class_name;
using helix::telemetry::FailureEvidence;

namespace {

std::string class_of(const char* text, bool failed, bool ams_fault, bool klippy_down) {
    FailureEvidence e;
    e.text = text;
    e.failed = failed;
    e.filament_system_fault = ams_fault;
    e.klippy_down = klippy_down;
    return failure_class_name(classify_failure(e));
}

} // namespace

TEST_CASE("Failure class: worded faults, then the filament system, keywords and Klipper's state",
          "[telemetry][outcomes]") {
    struct Row {
        const char* text;
        const char* want;
        bool ams_fault = false;
        bool klippy_down = false;
        bool failed = true;
    };
    const Row rows[] = {
        {"Heater extruder not heating at expected rate", "thermal_runaway"},
        {"ADC out of range", "heater"},
        {"MCU 'mcu' shutdown: Timer too close", "mcu_shutdown"},
        {"Lost communication with MCU 'ebb36'", "mcu_shutdown"},
        {"Shutdown due to M112 command", "emergency_stop"},
        {"TMC 'stepper_x' reports error: GSTAT:      00000001 reset=1", "driver"},
        {"No trigger on z after full movement", "homing_probe"},
        {"Move out of range: 251.000 100.000 0.300 [12.400]", "move"},
        {"Unknown command:\"FOO\"", "gcode_error"},
        {"Filament runout", "runout"},
        // The macro error a stuck lane raises is the filament system's; a heater
        // fault during an AMS error is still the heater.
        {"Unknown command:\"AFC_FOO\"", "filament_system", true},
        {"", "filament_system", true},
        {"Heater extruder not heating at expected rate", "thermal_runaway", true},
        // Unworded text falls back to keywords, then Klipper's state.
        {"Filament Sensor runout_sensor: Runout Detected", "runout"},
        {"Probe timed out waiting for response", "timeout"},
        {"Something odd", "klippy_shutdown", false, true},
        {"Something odd", "other"},
        {"", "klippy_shutdown", false, true},
        {"", "unknown"},
        {"", "none", false, false, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.text, row.ams_fault, row.klippy_down, row.failed);
        CHECK(class_of(row.text, row.failed, row.ams_fault, row.klippy_down) == row.want);
    }
}

// filament_op [telemetry][filament_op]

namespace {
using helix::telemetry::classify_filament_op_error;
using helix::telemetry::filament_op_error_name;
} // namespace

TEST_CASE("Filament op error class: the fault's text picks a fixed class",
          "[telemetry][filament_op]") {
    auto cls = [](const char* text) {
        return std::string(filament_op_error_name(classify_filament_op_error(text)));
    };
    CHECK(cls("Lane 2 jammed while loading") == "jam");
    CHECK(cls("Filament stuck at the hub") == "jam");
    CHECK(cls("Hub sensor did not trigger") == "hub");
    CHECK(cls("tool_start sensor not triggered after load") == "toolhead_sensor");
    CHECK(cls("Load timed out waiting for the gate sensor") == "sensor_timeout");
    CHECK(cls("Unit 1 is not responding") == "backend_error");
    CHECK(cls("") == "other");
}
