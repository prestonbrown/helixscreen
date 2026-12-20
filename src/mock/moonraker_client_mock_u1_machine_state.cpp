// SPDX-License-Identifier: GPL-3.0-or-later

// The U1's machine state and motor phase stepping in the mock (firmware 2.2.0).
// SET_MAIN_STATE MAIN_STATE=<name> and EXIT_TO_IDLE drive
// machine_state_manager.main_state, as another client starting a calibration
// would. Phase stepping: the stepper_resonance_calibrate status, the calibration
// command and the switches. HELIX_MOCK_PHASE_STEPPING=calibrated starts with
// tables installed and the saved switch on; otherwise the printer starts
// uncalibrated, as one fresh from the update does.

#include "core/gcode_params.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "snapmaker_nozzle_offset.h"

#include <spdlog/spdlog.h>

#include <array>
#include <cstdlib>
#include <string>
#include <string_view>

namespace {

bool is_command(const std::string& gcode, const std::string& command) {
    return gcode == command || gcode.find(command + " ") == 0;
}

// klippy/extras/machine_state_manager.py MachineMainState, by value.
constexpr std::array<const char*, 15> kMainStates = {"IDLE",
                                                     "PRINTING",
                                                     "XYZ_OFFSET_CALIBRATE",
                                                     "BED_LEVELING",
                                                     "FLOW_CALIBRATION",
                                                     "SHAPER_CALIBRATE",
                                                     "UPGRADING",
                                                     "ABNORMAL",
                                                     "SCREWS_TILT_ADJUST",
                                                     "AUTO_LOAD",
                                                     "AUTO_UNLOAD",
                                                     "MANUAL_LOAD",
                                                     "PARK_POINT_MANUAL_CALIBRATION",
                                                     "HOMING_ORIGIN_CALIBRATION",
                                                     "STEPPER_RESONANCE_CALIBRATE"};

} // namespace

void MoonrakerClientMock::Impl::init_phase_stepping() {
    const char* env = std::getenv("HELIX_MOCK_PHASE_STEPPING");
    const bool calibrated = env && std::string_view(env) == "calibrated";
    std::lock_guard<std::mutex> lock(phase_stepping_mutex_);
    phase_stepping_.calibrated = calibrated;
    phase_stepping_.auto_enable = true;
}

nlohmann::json MoonrakerClientMock::Impl::phase_stepping_status() const {
    if (printer_type_ != PrinterType::SNAPMAKER_U1) {
        return nlohmann::json::object();
    }
    std::lock_guard<std::mutex> lock(phase_stepping_mutex_);
    return nlohmann::json{{"state", phase_stepping_.state},
                          {"error", ""},
                          {"auto_enable", phase_stepping_.auto_enable},
                          {"calibration_valid", phase_stepping_.calibrated}};
}

int MoonrakerClientMock::Impl::u1_main_state() const {
    const int set = mock_main_state_.load();
    if (set > 0) {
        return set;
    }
    return nozzle_calibration_active()
               ? helix::snapmaker::nozzle_offset::kMainStateXyzOffsetCalibrate
               : 0;
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::gcode_u1_machine_state(const std::string& gcode) {
    if (printer_type_ != PrinterType::SNAPMAKER_U1) {
        return std::nullopt;
    }
    int next = -1;
    if (is_command(gcode, "SET_MAIN_STATE")) {
        const auto name = helix::gcode::gcode_param_value(gcode, "MAIN_STATE");
        for (size_t i = 0; name && i < kMainStates.size(); ++i) {
            if (*name == kMainStates[i]) {
                next = static_cast<int>(i);
            }
        }
        if (next < 0) {
            dispatch_gcode_response("!! Invalid main state");
            return 0;
        }
    } else if (is_command(gcode, "EXIT_TO_IDLE")) {
        next = 0;
    } else {
        return std::nullopt;
    }
    mock_main_state_.store(next);
    spdlog::info("[MoonrakerClientMock] U1 main_state {}", kMainStates[static_cast<size_t>(next)]);
    dispatch_status_update({{"machine_state_manager", {{"main_state", u1_main_state()}}}});
    return 0;
}

// klippy/extras/phase_stepping.py and phase_stepping_calibrate.py (2.2.0). The
// calibration completes at once here; on the printer it takes about 8 minutes
// and the gcode call blocks until it ends.
MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::gcode_u1_phase_stepping(const std::string& gcode) {
    if (printer_type_ != PrinterType::SNAPMAKER_U1) {
        return std::nullopt;
    }
    if (is_command(gcode, "STEPPER_RESONANCE_FACTORY_CALIBRATE")) {
        {
            std::lock_guard<std::mutex> lock(phase_stepping_mutex_);
            phase_stepping_.calibrated = true;
            phase_stepping_.auto_enable = true;
            phase_stepping_.state = "completed";
        }
        spdlog::info("[MoonrakerClientMock] U1 phase stepping calibrated");
        dispatch_gcode_response("Phase stepping auto-enable is on");
        dispatch_status_update({{"stepper_resonance_calibrate", phase_stepping_status()}});
        return 0;
    }
    if (is_command(gcode, "PHASE_STEPPING_AUTO_ENABLE")) {
        const auto value = helix::gcode::gcode_param_value(gcode, "ENABLE");
        if (!value) {
            return 0;
        }
        {
            std::lock_guard<std::mutex> lock(phase_stepping_mutex_);
            phase_stepping_.auto_enable = *value != "0";
        }
        dispatch_status_update({{"stepper_resonance_calibrate", phase_stepping_status()}});
        return 0;
    }
    if (is_command(gcode, "PHASE_STEPPING_ENABLE") || is_command(gcode, "PHASE_STEPPING_DISABLE")) {
        return 0;
    }
    return std::nullopt;
}
