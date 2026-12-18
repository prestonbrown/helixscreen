// SPDX-License-Identifier: GPL-3.0-or-later

// The Flashforge VDS dryer as the ff-vds Klipper module exposes it: the `ff_vds`
// status object, the VDS_DRY / VDS_STOP / VDS_AUTO_DEHUMIDIFY commands with the
// module's argument errors, and the two chambers warming, drying and
// dehumidifying with the simulation clock.

#include "core/gcode_params.h"
#include "core/text_io.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr int kMinTempC = 45;
constexpr int kMinMinutes = 60;
constexpr int kMaxTempC = 85;
constexpr int kMaxMinutes = 2880;
constexpr double kRoomTempC = 24.0;
constexpr double kTempStepCPerS = 0.1;      // 1 C per simulated 10 s
constexpr double kHumidityStepPerMin = 1.0; // 1 % RH per simulated minute
constexpr double kMinHumidity = 5.0;        // a drying chamber does not reach 0 % RH
constexpr const char* kPort = "/dev/ttyUSB0";
constexpr const char* kOfflineError = "no answer on /dev/ttyUSB0";

// The VDS's humidity limits (config A and B) decide when humidity mode runs.
constexpr double kHumidityLimit[2] = {50.0, 30.0};

bool is_command(const std::string& gcode, const std::string& command) {
    return gcode == command || gcode.find(command + " ") == 0;
}

/// Klipper's gcmd.get_int: the integer after @p key, or the error line it raises.
struct IntArg {
    std::optional<int> value;
    std::string error;
};

IntArg get_int(const std::string& gcode, const char* key, int minval, int maxval) {
    const std::string where = "Error on '" + gcode + "': ";
    auto raw = helix::gcode::gcode_param_value(gcode, key);
    if (!raw) {
        return {std::nullopt, where + "missing " + key};
    }
    const bool digits = !raw->empty() && std::all_of(raw->begin(), raw->end(), [](char c) {
        return (c >= '0' && c <= '9') || c == '-';
    });
    auto value = digits ? helix::text_io::parse_leading<int>(*raw) : std::nullopt;
    if (!value) {
        return {std::nullopt, where + "unable to parse " + *raw};
    }
    if (*value < minval) {
        return {std::nullopt, where + key + " must have minimum of " + std::to_string(minval)};
    }
    if (*value > maxval) {
        return {std::nullopt, where + key + " must have maximum of " + std::to_string(maxval)};
    }
    return {value, ""};
}

} // namespace

void MoonrakerClientMock::Impl::init_ff_vds_from_env() {
    const char* env = std::getenv("HELIX_MOCK_FF_VDS");
    const std::string value = env ? env : "";
    if (value == "offline") {
        ff_vds_mode_ = FfVdsMode::Offline;
    } else if (value == "fault") {
        ff_vds_mode_ = FfVdsMode::Fault;
    } else if (!value.empty() && value != "0") {
        ff_vds_mode_ = FfVdsMode::Normal;
    }
    ff_vds_published_ = ff_vds_status();
}

nlohmann::json MoonrakerClientMock::Impl::ff_vds_status() const {
    using json = nlohmann::json;
    if (ff_vds_mode_ == FfVdsMode::Off) {
        return json::object();
    }
    std::lock_guard<std::mutex> lock(ff_vds_mutex_);
    const bool online = ff_vds_mode_ != FfVdsMode::Offline;

    auto chamber_json = [&](size_t idx) -> json {
        if (!online) {
            return nullptr;
        }
        const auto& c = ff_vds_chambers_[idx];
        const bool faulted = ff_vds_mode_ == FfVdsMode::Fault && idx == 1;
        static const char* const kStateNames[] = {"idle", "dehumidifying", "drying"};
        const long remaining = c.state == 2 ? std::lround(c.remaining_min) : 0;
        const long temperature = std::lround(c.temperature);
        const long humidity = std::lround(c.humidity);
        return {{"state", kStateNames[c.state]},
                {"drying", c.state == 2},
                {"paused", false},
                {"dehumidifying", c.state == 1},
                {"humidity", humidity},
                {"temperature", temperature},
                {"remaining_minutes", remaining},
                {"humidity_mode", c.humidity_mode},
                {"total_drying_minutes", std::lround(c.total_min)},
                {"faults", faulted ? json::array({"thermistor"}) : json::array()},
                {"fault_codes", faulted ? json::array({"E007"}) : json::array()},
                {"control_state", c.state == 2 ? 1 : 0},
                {"raw", json::array({c.state == 2 ? 1 : 0, c.state, humidity, temperature,
                                     remaining, c.humidity_mode ? 1 : 0, std::lround(c.total_min),
                                     0, faulted ? 1 : 0, 0, 0})}};
    };

    json config = nullptr;
    if (online) {
        config = {{"A", 50},  {"B", 30}, {"C", true}, {"D", true}, {"E", 50},
                  {"F", 480}, {"G", 60}, {"H", 480},  {"I", 80},   {"J", 480}};
    }
    return {{"connected", online},
            {"bootloader", false},
            {"comm_fault", false},
            {"version", online ? json("V1.0.3") : json(nullptr)},
            {"last_update", 0.0},
            {"error", online ? "" : kOfflineError},
            {"chamber_a", chamber_json(0)},
            {"chamber_b", chamber_json(1)},
            {"config", config},
            {"port", kPort},
            {"model", "mock"},
            {"raw_status", nullptr},
            {"platform", "klipper"},
            {"max_temp", kMaxTempC},
            {"max_minutes", kMaxMinutes},
            {"port_saved", false},
            {"probe",
             {{"state", "idle"}, {"id", 0}, {"found", json::array()}, {"lines", json::array()}}},
            {"restart_needed", false}};
}

void MoonrakerClientMock::Impl::publish_ff_vds() {
    nlohmann::json now = ff_vds_status();
    nlohmann::json delta = nlohmann::json::object();
    {
        std::lock_guard<std::mutex> lock(ff_vds_mutex_);
        for (auto it = now.begin(); it != now.end(); ++it) {
            if (!ff_vds_published_.contains(it.key()) ||
                ff_vds_published_[it.key()] != it.value()) {
                delta[it.key()] = it.value();
            }
        }
        ff_vds_published_ = now;
    }
    if (!delta.empty()) {
        dispatch_status_update({{"ff_vds", delta}});
    }
}

void MoonrakerClientMock::Impl::service_ff_vds(double dt) {
    if (ff_vds_mode_ == FfVdsMode::Off || ff_vds_mode_ == FfVdsMode::Offline || dt <= 0.0) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(ff_vds_mutex_);
        for (size_t i = 0; i < ff_vds_chambers_.size(); ++i) {
            auto& c = ff_vds_chambers_[i];
            const double goal = c.state == 2 ? c.target_c : kRoomTempC;
            const double step = kTempStepCPerS * dt;
            c.temperature = c.temperature < goal ? std::min(goal, c.temperature + step)
                                                 : std::max(goal, c.temperature - step);
            const double minutes = dt / 60.0;
            if (c.state == 2) {
                c.humidity = std::max(kMinHumidity, c.humidity - kHumidityStepPerMin * minutes);
                c.remaining_min -= minutes;
                c.total_min += minutes;
                if (c.remaining_min <= 0.0) {
                    c.remaining_min = 0.0;
                    c.state = 0;
                }
            } else if (c.state == 1) {
                c.humidity = std::max(kMinHumidity, c.humidity - kHumidityStepPerMin * minutes);
                c.total_min += minutes;
                if (c.humidity <= kHumidityLimit[i]) {
                    c.state = 0;
                }
            }
            if (c.state == 0 && c.humidity_mode && c.humidity > kHumidityLimit[i]) {
                c.state = 1;
            }
        }
    }
    publish_ff_vds();
}

// python/ffvds/vds.py cmd_VDS_*: CHAMBER defaults to A, TEMP and MINUTES are
// required ints within the module's limits, ENABLE is 0 or 1.
MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::gcode_ff_vds(const std::string& gcode) {
    if (ff_vds_mode_ == FfVdsMode::Off) {
        return std::nullopt;
    }
    const bool dry = is_command(gcode, "VDS_DRY");
    const bool stop = is_command(gcode, "VDS_STOP");
    const bool dehumidify = is_command(gcode, "VDS_AUTO_DEHUMIDIFY");
    if (!dry && !stop && !dehumidify) {
        return std::nullopt;
    }

    std::string name = helix::gcode::gcode_param_value(gcode, "CHAMBER").value_or("A");
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    if (name != "A" && name != "B" && name != "BOTH") {
        dispatch_gcode_response("!! CHAMBER must be A, B or BOTH");
        return 0;
    }
    const std::vector<size_t> ids = name == "A"   ? std::vector<size_t>{0}
                                    : name == "B" ? std::vector<size_t>{1}
                                                  : std::vector<size_t>{0, 1};

    int temp = 0;
    int minutes = 0;
    int enable = 0;
    if (dry) {
        auto t = get_int(gcode, "TEMP", kMinTempC, kMaxTempC);
        if (!t.value) {
            dispatch_gcode_response("!! " + t.error);
            return 0;
        }
        auto m = get_int(gcode, "MINUTES", kMinMinutes, kMaxMinutes);
        if (!m.value) {
            dispatch_gcode_response("!! " + m.error);
            return 0;
        }
        temp = *t.value;
        minutes = *m.value;
    } else if (dehumidify) {
        auto e = get_int(gcode, "ENABLE", 0, 1);
        if (!e.value) {
            dispatch_gcode_response("!! " + e.error);
            return 0;
        }
        enable = *e.value;
    }

    // An unanswering VDS takes the command into its queue and does nothing.
    if (ff_vds_mode_ != FfVdsMode::Offline) {
        std::lock_guard<std::mutex> lock(ff_vds_mutex_);
        for (size_t i : ids) {
            auto& c = ff_vds_chambers_[i];
            if (dry) {
                c.state = 2;
                c.target_c = temp;
                c.remaining_min = minutes;
            } else if (stop) {
                c.state = 0;
                c.remaining_min = 0.0;
            } else {
                c.humidity_mode = enable != 0;
                if (!c.humidity_mode) {
                    c.state = 0;
                    c.remaining_min = 0.0;
                } else if (c.state == 0 && c.humidity > kHumidityLimit[i]) {
                    c.state = 1;
                }
            }
        }
    }
    if (dry) {
        dispatch_gcode_response("// VDS: drying chamber " + name + " at " + std::to_string(temp) +
                                "C for " + std::to_string(minutes) + " min");
    }
    spdlog::info("[MoonrakerClientMock] ff_vds {}", gcode);
    publish_ff_vds();
    return 0;
}
