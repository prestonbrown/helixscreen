// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_screws_tilt_panel_suspend.cpp
 * @brief ScrewsTiltPanel keeps its results across a screensaver suspend
 *
 * Run with: ./build/bin/helix-tests "[screws_tilt][suspend]"
 */

#include "ui_panel_screws_tilt.h"

#include "../lvgl_test_fixture.h"
#include "calibration_history_store.h"
#include "calibration_types.h"
#include "core/update_queue.h"
#include "display_awake_hold.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

std::vector<ScrewTiltResult> two_screws() {
    ScrewTiltResult ref;
    ref.screw_name = "front_left";
    ref.adjustment = "CW 00:00";
    ref.is_reference = true;
    ScrewTiltResult other;
    other.screw_name = "front_right";
    other.adjustment = "CW 00:45";
    return {ref, other};
}

int screw_row_visible(size_t index) {
    const std::string name = "screw_" + std::to_string(index) + "_visible";
    return lv_subject_get_int(lv_xml_get_subject(nullptr, name.c_str()));
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "screws tilt results survive the screensaver",
                 "[screws_tilt][suspend]") {
    ScrewsTiltPanel panel;
    panel.init_subjects();
    panel.on_activate();

    SECTION("results on screen before the suspend") {
        panel.on_screws_tilt_results(two_screws());
        REQUIRE(panel.get_state() == ScrewsTiltPanel::State::RESULTS);
        REQUIRE(screw_row_visible(1) == 1);
        panel.on_deactivate(DeactivateReason::Suspended);
    }
    SECTION("results landing behind the screensaver") {
        panel.on_deactivate(DeactivateReason::Suspended);
        panel.on_screws_tilt_results(two_screws());
    }

    panel.on_activate();
    helix::ui::UpdateQueue::instance().drain();

    CHECK(panel.get_state() == ScrewsTiltPanel::State::RESULTS);
    CHECK(screw_row_visible(0) == 1);
    CHECK(screw_row_visible(1) == 1);

    panel.on_deactivate(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(LVGLTestFixture, "leaving the screws results lets the screen sleep again",
                 "[screws_tilt][calibration_holds]") {
    ScrewsTiltPanel panel;
    panel.init_subjects();
    panel.on_activate();
    panel.on_screws_tilt_results(two_screws());
    REQUIRE(panel.get_state() == ScrewsTiltPanel::State::RESULTS);
    REQUIRE(helix::display_awake_hold().is_held());

    // A suspend is not leaving: the user is still turning screws.
    panel.on_deactivate(DeactivateReason::Suspended);
    CHECK(helix::display_awake_hold().is_held());
    panel.on_activate();

    panel.on_deactivate(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(helix::display_awake_hold().is_held());
}

TEST_CASE_METHOD(LVGLTestFixture, "screws tilt results shown are recorded as a bed screws run",
                 "[screws_tilt][history]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    MoonrakerAPI api(client, state);
    auto& history = helix::calibration::CalibrationHistory::instance();
    history.clear();

    ScrewsTiltPanel panel;
    panel.set_client(&client, &api);
    panel.init_subjects();
    panel.on_activate();
    REQUIRE(history.entry("bed_screws") == nullptr);

    panel.on_screws_tilt_results(two_screws());

    REQUIRE(panel.get_state() == ScrewsTiltPanel::State::RESULTS);
    CHECK(history.entry("bed_screws") != nullptr);

    panel.on_deactivate(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain();
    history.clear();
}
