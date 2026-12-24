// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"
#include "gcode_homing.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

/**
 * SECURITY CRITICAL: a bad name or number must never reach a G-code line, where it
 * could run arbitrary commands, damage the printer or harm the user.
 */
namespace {

/// A connected mock client, which records every G-code line sent through it.
class MoonrakerAPITestFixture : public LVGLTestFixture {
  public:
    MoonrakerAPITestFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        // Subjects start at SHUTDOWN, and G-code is refused while halted.
        state.set_klippy_state_sync(KlippyState::READY);
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(mock_client, state);
    }

    ~MoonrakerAPITestFixture() {
        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        api.reset();
    }

    void reset() {
        error_called = false;
        captured_error = MoonrakerError();
        mock_client.clear_gcode_script_history();
    }

    auto on_error() {
        return [this](const MoonrakerError& err) {
            error_called = true;
            captured_error = err;
        };
    }

    void temp(const std::string& heater, double celsius) {
        api->set_temperature(heater, celsius, nullptr, on_error());
    }
    void fan(const std::string& name, double percent) {
        api->set_fan_speed(name, percent, nullptr, on_error());
    }
    void home(const std::string& axes) {
        api->motion().home_axes(axes, nullptr, on_error());
    }
    void move(char axis, double distance, double feedrate) {
        api->motion().move_axis(axis, distance, feedrate, nullptr, on_error());
    }
    void move_to(char axis, double position) {
        api->motion().move_to_position(axis, position, 3000.0, nullptr, on_error());
    }

    MoonrakerClientMock mock_client;
    PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;

    bool error_called = false;
    MoonrakerError captured_error;
};

} // namespace

TEST_CASE_METHOD(MoonrakerAPITestFixture, "A bad argument is refused and nothing is sent",
                 "[api][security][injection][range]") {
    using std::string_literals::operator""s;
    struct Row {
        const char* method;
        std::function<void()> call;
        const char* says; ///< What the message must contain
    };
    const char* unsafe = "unsafe characters";
    const char* axis = "Invalid axis";
    const Row rows[] = {
        {"set_temperature", [&] { temp("extruder\nM104 S999\n", 200); }, unsafe},
        {"set_temperature", [&] { temp("heat\ner_bed", 60); }, unsafe},
        {"set_temperature", [&] { temp("extruder\rM104 S999", 200); }, unsafe},
        {"set_temperature", [&] { temp("extruder ; M104 S999 ;", 200); }, unsafe},
        {"set_temperature", [&] { temp("extruder\0M104 S999"s, 200); }, unsafe},
        {"set_temperature", [&] { temp("extruder\x01\x02", 200); }, unsafe},
        {"set_temperature", [&] { temp("extruder&", 200); }, unsafe},
        {"set_temperature", [&] { temp("", 200); }, unsafe},
        {"set_temperature", [&] { temp("extruder", -10); }, "0°C to 400°C"},
        {"set_temperature", [&] { temp("extruder", 400.00001); }, "400"},
        {"set_temperature", [&] { temp("extruder", 999); }, "400"},
        {"set_fan_speed", [&] { fan("fan\nM106 S255\n", 50); }, unsafe},
        {"set_fan_speed", [&] { fan("fan ; M106 S255 ;", 50); }, unsafe},
        {"set_fan_speed", [&] { fan("", 50); }, unsafe},
        {"set_fan_speed", [&] { fan("fan", -10); }, "0% to 100%"},
        {"set_fan_speed", [&] { fan("fan", 150); }, "0% to 100%"},
        {"home_axes", [&] { home("X\nG28 Z\n"); }, axis},
        {"home_axes", [&] { home("XYA"); }, axis},
        {"home_axes", [&] { home("X;G28 Z"); }, axis},
        {"home_axes", [&] { home("X Y"); }, axis},
        {"move_axis", [&] { move('A', 10, 3000); }, "A"},
        {"move_axis", [&] { move('\n', 10, 3000); }, axis},
        {"move_axis", [&] { move('X', 10, -1000); }, "0 to 50000mm/min"},
        {"move_axis", [&] { move('X', 10, 100000); }, "0 to 50000mm/min"},
        {"move_axis", [&] { move('X', -2000, 3000); }, "-1000.0mm to 1000.0mm"},
        {"move_axis", [&] { move('X', 1000.00001, 3000); }, "1000"},
        {"move_to_position", [&] { move_to('X', -10); }, "0.0mm to 1000.0mm"},
        {"move_to_position", [&] { move_to('X', 2000); }, "0.0mm to 1000.0mm"},
    };
    for (size_t i = 0; i < std::size(rows); ++i) {
        CAPTURE(i, rows[i].method);
        reset();
        rows[i].call();
        REQUIRE(error_called);
        CHECK(captured_error.type == MoonrakerErrorType::VALIDATION_ERROR);
        CHECK(captured_error.method == rows[i].method);
        CHECK(captured_error.message.find(rows[i].says) != std::string::npos);
        CHECK(mock_client.gcode_script_history().empty());
    }
}

TEST_CASE_METHOD(MoonrakerAPITestFixture, "A good argument, up to each limit, sends its G-code",
                 "[api][security][valid][gcode]") {
    struct Row {
        std::function<void()> call;
        std::vector<std::string> sent;
    };
    const Row rows[] = {
        {[&] { temp("extruder", 0); }, {"SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0"}},
        {[&] { temp("extruder_1", 400); }, {"SET_HEATER_TEMPERATURE HEATER=extruder_1 TARGET=400"}},
        {[&] { temp("heater_bed", 60); }, {"SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=60"}},
        {[&] { temp("heater_generic chamber", 50); },
         {"SET_HEATER_TEMPERATURE HEATER=chamber TARGET=50"}},
        {[&] { fan("fan", 0); }, {"M107"}},
        {[&] { fan("fan", 50); }, {"M106 S128"}},
        {[&] { fan("fan", 100); }, {"M106 S255"}},
        {[&] { fan("fan_generic cooling_fan", 75); }, {"SET_FAN_SPEED FAN=cooling_fan SPEED=0.75"}},
        {[&] { fan("fan_1", 100); }, {"SET_FAN_SPEED FAN=fan_1 SPEED=1.00"}},
        {[&] { home(""); }, {"G28"}},
        {[&] { home("X"); }, {"G28 X"}},
        {[&] { home("y"); }, {"G28 Y"}},
        {[&] { home("xY"); }, {"G28 X Y"}},
        {[&] { home("XYZ"); }, {"G28 X Y Z"}},
        {[&] { move('X', -1000, 3000); }, {"G91", "G0 X-1000 F3000", "G90"}},
        {[&] { move('X', 1000, 50000); }, {"G91", "G0 X1000 F50000", "G90"}},
        {[&] { move('X', 10, 0); }, {"G91", "G0 X10", "G90"}},
        {[&] { move('y', -5, 3000); }, {"G91", "G0 Y-5 F3000", "G90"}},
        {[&] { move('Z', 0.2, 1000); }, {"G91", "G0 Z0.2 F1000", "G90"}},
        // Klipper reads no exponent.
        {[&] { move('Z', 0.00005, 1000); }, {"G91", "G0 Z0.00005 F1000", "G90"}},
        {[&] { move('E', 5, 300); }, {"G91", "G0 E5 F300", "G90"}},
        {[&] { move_to('X', 0); }, {"G90", "G0 X0 F3000"}},
        {[&] { move_to('X', 1000); }, {"G90", "G0 X1000 F3000"}},
    };
    for (size_t i = 0; i < std::size(rows); ++i) {
        CAPTURE(i);
        reset();
        rows[i].call();
        // The mock may still reject a move as out of its range; validation must not.
        CHECK(captured_error.type != MoonrakerErrorType::VALIDATION_ERROR);
        CHECK(mock_client.gcode_script_history() == rows[i].sent);
    }
}

// Tests for the "no app-initiated homing during an active print" guard.
//
// Layer 1 of the homing guard blocks a literal G28 at the gcode-send boundary in
// BOTH MoonrakerAPI::execute_gcode (AMS auto-home, general controls) and
// MoonrakerMotionAPI::execute_gcode (Home buttons, calibration auto-homes).
//
// Rationale: on loadcell-Z printers (AD5X) a G28 probes DOWN into the bed; issued
// while a print is PRINTING or PAUSED it drives the nozzle into the part.

namespace {

class HomingGuardApiFixture : public LVGLTestFixture {
  public:
    HomingGuardApiFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        // execute_gcode()'s klippy-halted gate would otherwise reject everything:
        // subjects initialize to SHUTDOWN until a real state update arrives.
        state.set_klippy_state_sync(KlippyState::READY);
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(mock_client, state);
    }

    ~HomingGuardApiFixture() override {
        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        api.reset();
    }

    void set_print_state(PrintJobState s) {
        lv_subject_set_int(state.print_state().get_print_state_enum_subject(), static_cast<int>(s));
    }

    void error_cb(const MoonrakerError& err) {
        error_called = true;
        captured_error = err;
    }

    MoonrakerClientMock mock_client;
    PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;

    bool error_called = false;
    MoonrakerError captured_error;
};

} // namespace

// Both senders refuse G28 while a print is active

TEST_CASE_METHOD(HomingGuardApiFixture, "homing is refused only while a print is active",
                 "[homing_guard][mock][motion]") {
    struct Row {
        const char* name;
        bool home_button; ///< motion().home_axes(), else execute_gcode()
        const char* input;
        PrintJobState print_state;
        bool refused;
    };
    const Row rows[] = {
        {"G28 printing", false, "G28", PrintJobState::PRINTING, true},
        {"G28 paused: head parked over the print", false, "G28 X Y", PrintJobState::PAUSED, true},
        {"G28 standby", false, "G28", PrintJobState::STANDBY, false},
        {"G28 complete", false, "G28", PrintJobState::COMPLETE, false},
        {"a move while printing", false, "G1 X10 F3000", PrintJobState::PRINTING, false},
        {"Home button printing", true, "", PrintJobState::PRINTING, true},
        {"Home button standby", true, "XY", PrintJobState::STANDBY, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.name);
        error_called = false;
        mock_client.clear_gcode_script_history();
        set_print_state(row.print_state);
        const auto on_error = [this](const MoonrakerError& err) { error_cb(err); };
        if (row.home_button) {
            api->motion().home_axes(row.input, nullptr, on_error);
        } else {
            api->execute_gcode(row.input, nullptr, on_error);
        }

        CHECK(error_called == row.refused);
        CHECK(mock_client.gcode_script_history().empty() == row.refused);
        if (row.refused) {
            CHECK(captured_error.type == MoonrakerErrorType::NOT_READY);
            CHECK(captured_error.message == "Homing is disabled while a print is in progress");
        }
    }
}
