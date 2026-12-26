// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_lock_reason.h"

#include "../lvgl_ui_test_fixture.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "connection_state.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "klippy_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLUITestFixture, "A tap on a locked control says why, a scroll from it does not",
                 "[ui][lock_reason]") {
    REQUIRE(lv_xml_register_component_from_data(
                "lock_reason_probe",
                R"(<component><view extends="lv_obj" width="300" height="200" style_pad_all="0">
                   <lv_button name="locked" width="200" height="100" moves_machine="true">
                     <bind_state_if_eq subject="nav_buttons_enabled" state="disabled" ref_value="0"/>
                   </lv_button>
                   <lv_obj y="150" width="200" height="400"/></view></component>)") ==
            LV_RESULT_OK);
    auto* page = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "lock_reason_probe", nullptr));
    lv_obj_t* button = lv_obj_find_by_name(page, "locked");
    REQUIRE(button);
    int clicks = 0;
    lv_obj_add_event_cb(
        button, [](lv_event_t* e) { ++*static_cast<int*>(lv_event_get_user_data(e)); },
        LV_EVENT_CLICKED, &clicks);
    UITest::init(test_screen());
    ui::explain_locked_taps(UITest::pointer_indev());
    std::vector<std::string> toasts;
    ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& text, uint32_t) { toasts.push_back(text); });

    auto& printer = get_printer_state();
    printer.set_printer_connection_state(static_cast<int>(ConnectionState::DISCONNECTED), "");
    printer.print_state().set_spool_latch(true);
    process_lvgl(20);
    UITest::click(button);
    // Two conditions hold it: the connection comes first.
    REQUIRE(toasts.size() == 1);
    CHECK(toasts[0].rfind("Printer not connected", 0) == 0);

    printer.set_printer_connection_state(static_cast<int>(ConnectionState::CONNECTED), "");
    printer.set_klippy_state_sync(KlippyState::READY);
    process_lvgl(20);
    UITest::click(button);
    REQUIRE(toasts.size() == 2);
    CHECK(toasts[1].rfind("Spools are on the bed", 0) == 0);

    lv_area_t at;
    lv_obj_get_coords(button, &at);
    UITest::press_at(at.x1 + 100, at.y1 + 80);
    for (int dy = 8; dy <= 64; dy += 8) {
        UITest::move_to(at.x1 + 100, at.y1 + 80 - dy);
    }
    UITest::release();
    CHECK(lv_obj_get_scroll_y(page) > 0);
    CHECK(toasts.size() == 2);
    CHECK(clicks == 0);

    printer.print_state().set_spool_latch(false);
    ui::set_test_toast_hook(nullptr);
    UITest::cleanup();
}
