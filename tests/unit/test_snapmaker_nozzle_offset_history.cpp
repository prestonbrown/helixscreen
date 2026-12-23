// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_snapmaker_nozzle_offset_history.cpp
 * @brief A finished U1 toolhead offset calibration shows up as run on the Calibration screen
 */

#include "ui_snapmaker_nozzle_offset_overlay.h"

#include "../lvgl_test_fixture.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;
using Phase = helix::snapmaker::nozzle_offset::Runner::Phase;

namespace {

/// Every gcode succeeds at once; database writes go nowhere.
class AcceptingAPI : public MoonrakerAPI {
  public:
    using MoonrakerAPI::MoonrakerAPI;
    void execute_gcode(const std::string&, SuccessCallback on_success, ErrorCallback, uint32_t,
                       bool, SuccessCallback, bool, bool) override {
        if (on_success) {
            on_success();
        }
    }
    void database_post_item(const std::string&, const std::string&, const nlohmann::json&,
                            helix::SharedCallback<void()>, ErrorCallback) override {}
};

struct NozzleRunFixture : public LVGLTestFixture {
    NozzleRunFixture() {
        state.init_subjects(false);
        set_moonraker_api(&api);
        calibration::CalibrationHistory::instance().clear();
        overlay.init_subjects();
        overlay.runner().reset();
    }
    ~NozzleRunFixture() override {
        overlay.runner().reset();
        calibration::CalibrationHistory::instance().clear();
        set_moonraker_api(saved_api);
    }
    static bool recorded() {
        return calibration::CalibrationHistory::instance().entry("tool_offsets") != nullptr;
    }

    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    PrinterState state;
    AcceptingAPI api{client, state};
    helix::IMoonrakerAPI* saved_api = get_moonraker_api();
    ui::SnapmakerNozzleOffsetOverlay& overlay = ui::get_snapmaker_nozzle_offset_overlay();
};

} // namespace

TEST_CASE_METHOD(NozzleRunFixture, "a finished nozzle offset run is recorded as a tool offsets run",
                 "[snapmaker][nozzle_offset][history]") {
    REQUIRE_FALSE(recorded());
    overlay.runner().start();
    for (int i = 0; i < 100 && overlay.runner().phase() != Phase::Done; ++i) {
        ui::UpdateQueue::instance().drain();
        if (overlay.runner().phase() == Phase::AwaitingUser) {
            overlay.runner().confirm();
        }
    }
    REQUIRE(overlay.runner().phase() == Phase::Done);
    CHECK(recorded());
}

TEST_CASE_METHOD(NozzleRunFixture, "a failed nozzle offset run is not recorded",
                 "[snapmaker][nozzle_offset][history]") {
    overlay.runner().start();
    ui::UpdateQueue::instance().drain();
    overlay.runner().cancel();
    ui::UpdateQueue::instance().drain();
    CHECK_FALSE(recorded());
}
