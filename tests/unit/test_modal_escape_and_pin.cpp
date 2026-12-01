// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_effects.h"
#include "ui_modal.h"
#include "ui_pin_entry_modal.h"
#include "ui_runout_guidance_modal.h"
#include "ui_spaghetti_detection_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "remote_screen_settings_manager.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

void press_escape(lv_obj_t* dialog) {
    lv_obj_t* backdrop = ModalStack::instance().backdrop_for(dialog);
    REQUIRE(backdrop != nullptr);
    uint32_t key = LV_KEY_ESC;
    lv_obj_send_event(backdrop, LV_EVENT_KEY, &key);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "ESC closes the spaghetti modal without aborting the print",
                 "[modal][escape]") {
    int aborted = 0, resumed = 0;
    auto owned = std::make_unique<SpaghettiDetectionModal>();
    auto* modal = owned.get();
    modal->set_on_abort([&] { ++aborted; });
    modal->set_on_resume([&] { ++resumed; });
    modal->set_detection("detected noodle", nullptr);
    REQUIRE(Modal::show_owned(std::move(owned), test_screen()));
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);

    press_escape(dialog);
    process_lvgl(50);

    CHECK(aborted == 0);
    CHECK(resumed == 0);
    CHECK(ModalStack::instance().top_dialog() != dialog);
}

TEST_CASE_METHOD(LVGLUITestFixture, "ESC closes the runout modal without resuming the print",
                 "[modal][escape]") {
    int resumed = 0, cancelled = 0;
    auto owned = std::make_unique<RunoutGuidanceModal>();
    owned->set_on_resume([&] { ++resumed; });
    owned->set_on_cancel_print([&] { ++cancelled; });
    REQUIRE(Modal::show_owned(std::move(owned), test_screen()));
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);

    press_escape(dialog);
    process_lvgl(50);

    CHECK(resumed == 0);
    CHECK(cancelled == 0);
    CHECK(ModalStack::instance().top_dialog() != dialog);
}

TEST_CASE_METHOD(LVGLUITestFixture, "the PIN pad covers the navbar while it is open",
                 "[modal][pin_entry][modal_covers_navbar]") {
    REQUIRE_FALSE(ui::chrome_covered());

    ui::PinEntryModal::show_pin_entry("Enter PIN",
                                      [](const std::string&) { return std::string(); });
    CHECK(ui::chrome_covered());

    ui::PinEntryModal::dismiss();
    process_lvgl(50);
    CHECK_FALSE(ui::chrome_covered());
}

TEST_CASE_METHOD(LVGLUITestFixture, "a PIN pad opened from a PIN callback keeps the navbar covered",
                 "[modal][pin_entry][modal_covers_navbar]") {
    ui::PinEntryModal::show_pin_entry("Enter PIN", [](const std::string&) {
        ui::PinEntryModal::show_pin_entry("Confirm PIN",
                                          [](const std::string&) { return std::string(); });
        return std::string();
    });
    REQUIRE(ui::chrome_covered());

    ui::PinEntryModal::dismiss(); // fires the callback, which opens the second pad
    process_lvgl(50);
    CHECK(ui::chrome_covered());

    ui::PinEntryModal::dismiss();
    process_lvgl(50);
    CHECK_FALSE(ui::chrome_covered());
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a stack modal closing over the PIN pad leaves the navbar covered",
                 "[modal][pin_entry][modal_covers_navbar]") {
    ui::PinEntryModal::show_pin_entry("Enter PIN",
                                      [](const std::string&) { return std::string(); });
    REQUIRE(ui::chrome_covered());

    auto owned = std::make_unique<RunoutGuidanceModal>();
    REQUIRE(Modal::show_owned(std::move(owned), test_screen()));
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    Modal::hide(dialog);
    process_lvgl(50);
    CHECK(ui::chrome_covered());

    ui::PinEntryModal::dismiss();
    process_lvgl(50);
    CHECK_FALSE(ui::chrome_covered());
}

TEST_CASE_METHOD(LVGLUITestFixture, "the PIN pad tells its callback a browser typed the PIN",
                 "[modal][pin_entry][lock]") {
    bool remote = false;
    helix::RemoteScreenSettingsManager::instance().set_remote_input_check(
        [&remote] { return remote; });
    std::vector<helix::PinSource> sources;
    ui::PinEntryModal::show_pin_entry("Enter PIN",
                                      [&sources](const std::string&, helix::PinSource source) {
                                          sources.push_back(source);
                                          return std::string("Wrong PIN");
                                      });
    lv_obj_t* screen = lv_screen_active();
    auto press = [screen](const char* name) {
        lv_obj_send_event(lv_obj_find_by_name(screen, name), LV_EVENT_CLICKED, nullptr);
    };
    const auto type = [&press] {
        for (const char* key : {"pin_digit_1", "pin_digit_2", "pin_digit_3", "pin_digit_4"}) {
            press(key);
        }
    };
    type();
    press("pin_confirm");
    remote = true;
    press("pin_digit_1"); // one key from a browser makes the whole PIN remote
    remote = false;
    for (const char* key : {"pin_digit_2", "pin_digit_3", "pin_digit_4"}) {
        press(key);
    }
    press("pin_confirm");
    type();
    press("pin_confirm"); // a rejected PIN's source does not carry into the next one
    CHECK(sources == std::vector<helix::PinSource>{helix::PinSource::Local,
                                                   helix::PinSource::Remote,
                                                   helix::PinSource::Local});

    helix::RemoteScreenSettingsManager::instance().set_remote_input_check(nullptr);
    ui::PinEntryModal::dismiss();
    process_lvgl(50);
}
