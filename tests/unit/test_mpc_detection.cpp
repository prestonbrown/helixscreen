// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_mpc_detection.cpp
 * @brief The heater control type query
 *
 * MoonrakerAdvancedAPI::get_heater_control_type() queries
 */

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"

#include <cstdlib>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Scoped HELIX_MOCK_KALICO override. is_mock_kalico() re-reads the environment on
/// every printer.objects.query, so setting it around a call is enough — no restart,
/// no cached copy. Mirrors ScopedProbeType in test_mock_probe_discovery.cpp.
class ScopedKalico {
  public:
    explicit ScopedKalico(const char* value) {
        if (const char* prev = std::getenv("HELIX_MOCK_KALICO")) {
            had_prev_ = true;
            prev_ = prev;
        }
        setenv("HELIX_MOCK_KALICO", value, 1);
    }
    ~ScopedKalico() {
        if (had_prev_) {
            setenv("HELIX_MOCK_KALICO", prev_.c_str(), 1);
        } else {
            unsetenv("HELIX_MOCK_KALICO");
        }
    }

    ScopedKalico(const ScopedKalico&) = delete;
    ScopedKalico& operator=(const ScopedKalico&) = delete;

  private:
    bool had_prev_ = false;
    std::string prev_;
};
} // namespace

class MPCDetectionTestFixture : public LVGLTestFixture {
  public:
    MPCDetectionTestFixture() : mock_client_(MoonrakerClientMock::PrinterType::VORON_24) {
        state_.init_subjects(false);
        api_ = std::make_unique<MoonrakerAPI>(mock_client_, state_);
    }
    ~MPCDetectionTestFixture() {
        api_.reset();
    }

    MoonrakerClientMock mock_client_;
    PrinterState state_;
    std::unique_ptr<MoonrakerAPI> api_;
};

TEST_CASE_METHOD(MPCDetectionTestFixture,
                 "get_heater_control_type reads the heater's section of the config",
                 "[mpc_detection]") {
    const struct {
        const char* name;
        const char* heater;
        bool kalico;
        const char* cooling_fan; // nullptr: the section names none
        const char* type;        // "": an error naming a heater not in the config
        int names_fan;
    } rows[] = {
        {"default extruder", "extruder", false, nullptr, "pid", 0},
        {"undeclared heater", "nonexistent_heater", false, nullptr, "", -1},
        {"Kalico MPC", "extruder", true, nullptr, "mpc", 0},
        {"Kalico MPC with a part fan", "extruder", true, "fan", "mpc", 1},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        ScopedKalico kalico(r.kalico ? "1" : "0");
        if (r.cooling_fan) {
            mock_client_.set_extruder_cooling_fan(r.cooling_fan);
        }
        std::string type, error;
        int names_fan = -1;
        api_->advanced().get_heater_control_type(
            r.heater,
            [&](const std::string& t, bool names) {
                type = t;
                names_fan = names ? 1 : 0;
            },
            [&](const MoonrakerError& err) { error = err.message; });

        CHECK(type == r.type);
        CHECK(names_fan == r.names_fan);
        if (type.empty()) {
            CHECK(error.find("not in config") != std::string::npos);
        } else {
            CHECK(error.empty());
        }
    }
}
