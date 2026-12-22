// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_input_shaper_panel_entry.cpp
 * @brief The Input Shaper panel works from any entry point and says why a run cannot start
 */

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../../include/ui_panel_input_shaper.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "printer_motion_state.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

class InputShaperEntryFixture : public LVGLTestFixture {
  public:
    InputShaperEntryFixture() : mock_client_(MoonrakerClientMock::PrinterType::VORON_24) {
        printer_state_.init_subjects(false);
        printer_state_.set_klippy_state_sync(KlippyState::READY);
        api_ = std::make_unique<MoonrakerAPI>(mock_client_, printer_state_);

        PrinterStateTestAccess::reset(get_printer_state());
        get_printer_state().init_subjects(false);
        lv_subject_set_string(get_printer_state().motion_state().get_homed_axes_subject(), "xyz");

        saved_client_ = get_moonraker_client();
        saved_api_ = get_moonraker_api();
        panel_ = &get_global_input_shaper_panel();
        panel_->init_subjects();
        // A panel nobody wired, as when a Printer Manager chip is the first opener.
        panel_->set_api(nullptr, nullptr);
    }

    ~InputShaperEntryFixture() override {
        panel_->on_deactivate(DeactivateReason::NavigateAway);
        helix::ui::UpdateQueue::instance().drain();
        set_moonraker_client(saved_client_);
        set_moonraker_api(saved_api_);
        panel_->set_api(nullptr, nullptr);
        api_.reset();
    }

    static int panel_state() {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "input_shaper_state"));
    }

    static std::string error_message() {
        return lv_subject_get_string(lv_xml_get_subject(nullptr, "is_error_message"));
    }

  protected:
    MoonrakerClientMock mock_client_;
    PrinterState printer_state_;
    std::unique_ptr<MoonrakerAPI> api_;
    InputShaperPanel* panel_ = nullptr;
    IMoonrakerClient* saved_client_ = nullptr;
    IMoonrakerAPI* saved_api_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(InputShaperEntryFixture,
                 "opening the panel builds the calibrator from the app's API",
                 "[input_shaper][panel]") {
    set_moonraker_client(&mock_client_);
    set_moonraker_api(api_.get());
    REQUIRE(panel_->get_calibrator() == nullptr);

    panel_->on_activate();

    CHECK(panel_->get_calibrator() != nullptr);
}

TEST_CASE_METHOD(InputShaperEntryFixture, "a run that cannot start shows an error, not silence",
                 "[input_shaper][panel]") {
    set_moonraker_client(nullptr);
    set_moonraker_api(nullptr);
    panel_->on_activate();
    REQUIRE(panel_state() == 0);

    panel_->handle_calibrate_x_clicked();
    helix::ui::UpdateQueue::instance().drain();

    CHECK(panel_state() == 3);
    CHECK_FALSE(error_message().empty());
}
