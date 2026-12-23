// SPDX-License-Identifier: GPL-3.0-or-later
#include "error_classify.h"
#include "error_wording.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::error_wording;

namespace {

// Klipper's trailer on a host shutdown's state_message (extras/error_mcu.py).
const std::string kFirmwareRestartTrailer =
    "\nOnce the underlying issue is corrected, use the\n\"FIRMWARE_RESTART\" command to reset "
    "the firmware, reload the\nconfig, and restart the host software.\nPrinter is shutdown\n";

struct Case {
    const char* line;
    const char* id;
    std::vector<std::string> captures; ///< from capture 1 on; empty checks none
};

} // namespace

TEST_CASE("each Klipper message classifies by its own row", "[error-wording]") {
    // Each line is the exact text a Klipper or Kalico raise site produces.
    const std::vector<Case> cases = {
        {"MCU 'mcu' shutdown: Timer too close", "MCU-1", {}},
        {"MCU 'EBBCan' shutdown: Missed scheduling of next digital out event", "MCU-2", {}},
        {"MCU 'mcu' shutdown: Rescheduled timer in the past", "MCU-3", {}},
        {"MCU 'mcu' shutdown: Stepper too far in past", "MCU-3", {}},
        {"Lost communication with MCU 'EBBCan'", "MCU-4", {"EBBCan"}},
        {"MCU 'EBBCan' spontaneous restart", "MCU-5", {"EBBCan"}},
        {"Shutdown due to M112 command", "MCU-10", {}},
        {"Shutdown due to webhooks request", "MCU-11", {}},
        {"mcu 'mcu': Unable to connect", "MCU-13", {"mcu"}},
        {"MCU Protocol error", "MCU-14", {}},
        {"Heater extruder not heating at expected rate", "HT-1", {"extruder"}},
        {"Heater heater_generic chamber not heating at expected rate",
         "HT-1",
         {"heater_generic chamber"}},
        {"MCU 'mcu' shutdown: ADC out of range", "HT-2", {}},
        {"Requested temperature (320.0) out of range (0.0:300.0)",
         "HT-4",
         {"320.0", "0.0", "300.0"}},
        {"TMC 'stepper_x' reports error: DRV_STATUS: 00000000 cs_actual=0(Reset?)",
         "TMC-1-power",
         {"stepper_x"}},
        {"Unable to read tmc uart 'stepper_y' register IFCNT", "TMC-2", {"stepper_y", "IFCNT"}},
        {"Unable to write tmc spi 'stepper_z' register GCONF", "TMC-2", {"stepper_z", "GCONF"}},
        {"Extrude below minimum temp", "EX-1", {}},
        {"Extrude only move too long (120.000mm vs 50.000mm)", "EX-2", {"120.000", "50.000"}},
        {"Move exceeds maximum extrusion (2.531mm^2 vs 0.640mm^2)", "EX-3", {"2.531", "0.640"}},
        {"Move out of range: 251.000 100.000 0.300 [12.400]",
         "MV-2",
         {"251.000", "100.000", "0.300"}},
        {"Must home axis first: 120.000 120.000 10.000 [0.000]", "MV-1", {}},
        {"Must home first: 0.000 0.000 200.000 [0.000]", "MV-1", {}},
        {"No trigger on probe after full movement", "MV-3", {"probe"}},
        {"No trigger on z1 after full movement", "MV-3", {"z1"}},
        {"Endstop x still triggered after retract", "MV-4", {"x"}},
        {"Probe triggered prior to movement", "PR-1", {}},
        {"Probe samples exceed samples_tolerance", "PR-2", {}},
        {"BLTouch failed to verify sensor state", "PR-4", {}},
        {"BLTouch failed to raise probe", "PR-4", {}},
        {"Aborting quad_gantry_level required adjustment 8.412000 is greater than max_adjust "
         "7.000000",
         "PR-10",
         {"8.412000", "7.000000"}},
        {"Retries aborting: Probed points range is increasing. Possibly Z motor numbering is "
         "wrong",
         "PR-11",
         {}},
        {"Invalid adxl345 id (got 0 vs e5). This is generally indicative of connection problems "
         "(e.g. faulty wiring) or a faulty adxl345 chip.",
         "IS-1",
         {"adxl345"}},
        {"Invalid lis2dw id (got 0 vs 44). This is generally indicative of connection problems "
         "(e.g. faulty wiring) or a faulty lis2dw chip.",
         "IS-1",
         {"lis2dw"}},
        {"Option 'max_temp' in section 'extruder' must be specified",
         "CF-1",
         {"max_temp", "extruder"}},
        {"Option 'sensor_typ' is not valid in section 'extruder'",
         "CF-2",
         {"sensor_typ", "extruder"}},
        {"Section 'fan_generic foo' is not a valid config section", "CF-3", {"fan_generic foo"}},
        {"Error evaluating 'gcode_macro PRINT_START:gcode': jinja2.exceptions.UndefinedError: "
         "'dict object' has no attribute 'BED_TEMP'",
         "GC-5",
         {"gcode_macro PRINT_START:gcode", "jinja2.exceptions.UndefinedError",
          "'dict object' has no attribute 'BED_TEMP'"}},
        {"Error evaluating 'gcode_macro PRINT_START:gcode': klippy.gcode.CommandError: "
         "PRINT_START: no filament at the toolhead.",
         "GC-6",
         {"PRINT_START", "PRINT_START: no filament at the toolhead."}},
        {"Error evaluating 'gcode_macro START_PRINT:gcode': gcode.CommandError: Bed too cold",
         "GC-6",
         {"START_PRINT", "Bed too cold"}},
        {"SAVE_CONFIG section 'probe' option 'z_offset' conflicts with included value",
         "SC-1",
         {"probe", "z_offset"}},
        {"bed_mesh: Unknown profile [default]", "BM-1", {"default"}},
        {"Must home X and Y axes first", "MV-8", {}},
        {"Must home before probe", "PR-3", {}},
        {"Timeout on wait for 'spi_transfer_response' response", "IS-5", {}},
        {"Pin 'PA99' is not a valid pin name on mcu 'mcu'", "CF-5", {"PA99", "mcu"}},
        {"Option 'preload_length' in section 'filament_feed left' must have maximum of 1500.0",
         "CF-4",
         {}},
        {"Include file '/home/pi/printer_data/config/KAMP/*.cfg' does not exist", "CF-7", {}},
        {"Unknown config object 'tmc2209_autotune'", "CF-8", {}},
        {"Error loading template 'gcode_macro PRINT_START:gcode': TemplateSyntaxError: unexpected "
         "'}'",
         "CF-9",
         {"gcode_macro PRINT_START:gcode"}},
        {"Unknown command:\"M600\"", "GC-1", {}},
        {"Error during homing move: No trigger on z after full movement", "MV-3", {"z"}},
        {"Communication timeout during homing", "MV-5", {}},
        {"Probing failed due to printer shutdown", "MV-7", {}},
        {"MCU 'mcu' shutdown: Invalid oid type", "MCU-shutdown", {}},
        {"Error evaluating 'gcode_macro PRINT_START:gcode': UndefinedError",
         "GC-5",
         {"gcode_macro PRINT_START:gcode"}},
    };
    for (const auto& c : cases) {
        CAPTURE(c.line);
        const auto got = classify(c.line);
        REQUIRE(got.has_value());
        CHECK(got->id == c.id);
        for (size_t i = 0; i < c.captures.size(); ++i) {
            REQUIRE(got->captures.size() > i + 1);
            CHECK(got->captures[i + 1] == c.captures[i]);
        }
    }
}

TEST_CASE("a shutdown's state_message classifies by its reason", "[error-wording]") {
    const std::string msg =
        "MCU 'mcu' shutdown: Timer too close\nThis often indicates the host computer is "
        "overloaded. Check for other processes consuming excessive CPU time, high swap usage, "
        "disk errors, overheating, unstable voltage, or similar system problems on the host "
        "computer." +
        kFirmwareRestartTrailer;
    const auto got = classify(msg);
    REQUIRE(got.has_value());
    CHECK(got->id == "MCU-1");
    CHECK(got->captures.at(0) == "mcu");
    CHECK(got->reason == "Timer too close");
}
