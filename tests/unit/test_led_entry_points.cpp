// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav_manager.h"
#include "ui_print_light_timelapse.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_home_layout.h"
#include "config.h"
#include "core/update_queue.h"
#include "led/led_controller.h"
#include "led/ui_led_control_overlay.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/led_widget.h"

#include <array>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::led;

namespace {

void drain() {
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

/// Native `chamber_light` and `sb_leds` on a mock API, with the XML the overlay
/// is built from registered.
struct EntryFixture : public LVGLUITestFixture {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    PrinterState& ps = state();
    std::unique_ptr<MoonrakerAPIMock> api;

    EntryFixture() {
        api = std::make_unique<MoonrakerAPIMock>(client, ps);
        auto& ctrl = LedController::instance();
        ctrl.deinit();
        ctrl.init(api.get(), &client);
        for (const char* id : {"neopixel chamber_light", "neopixel sb_leds"}) {
            LedStripInfo s;
            s.id = id;
            s.name = id;
            s.backend = LedBackendType::NATIVE;
            s.supports_color = true;
            s.supports_white = true;
            ctrl.native().add_strip(s);
        }

        helix::ui::destroy_static_panels();
        drain();
        std::array<lv_obj_t*, kUiPanelCount> panels{};
        for (auto& p : panels) {
            p = lv_obj_create(test_screen());
        }
        NavigationManager::instance().set_panels(panels.data());
    }

    ~EntryFixture() override {
        drain();
        NavigationManager::instance().shutdown();
        helix::ui::destroy_static_panels();
        drain();
        LedController::instance().deinit();
    }
};

} // namespace

TEST_CASE_METHOD(EntryFixture, "the LED controls tile opens on the last focused device",
                 "[led][entry]") {
    REQUIRE(helix::open_led_control_overlay(test_screen(), "neopixel sb_leds") != nullptr);
    drain();
    NavigationManager::instance().go_back();
    drain();
    REQUIRE(helix::open_led_control_overlay(test_screen()) != nullptr); // what the tile calls
    drain();
    CHECK(get_led_control_overlay().focused_device() == "neopixel sb_leds");
    NavigationManager::instance().go_back();
    drain();
}

TEST_CASE_METHOD(EntryFixture, "a light button's › opens the overlay on that button's device",
                 "[led][entry][light_button]") {
    struct Case {
        const char* key;
        const char* expected;
        const char* focused_before; ///< differs from expected, so "last focused" cannot pass
    };
    const Case c = GENERATE(Case{"neopixel sb_leds", "neopixel sb_leds", "neopixel chamber_light"},
                            Case{"all", "neopixel chamber_light", "neopixel sb_leds"});
    INFO("light key: " << c.key);

    REQUIRE(helix::open_led_control_overlay(test_screen(), c.focused_before) != nullptr);
    drain();
    NavigationManager::instance().go_back();
    drain();
    REQUIRE_FALSE(NavigationManager::instance().has_open_overlays());

    LedWidget w("led", ps, api.get());
    w.set_config({{"led", c.key}});
    lv_obj_t* root = lv_obj_create(test_screen());
    lv_obj_t* more = lv_obj_create(root);
    lv_obj_add_event_cb(more, LedWidget::light_more_cb, LV_EVENT_CLICKED, nullptr);
    w.attach_tile(root, test_screen());

    lv_obj_send_event(more, LV_EVENT_CLICKED, nullptr);
    drain();

    CHECK(NavigationManager::instance().has_open_overlays());
    CHECK(get_led_control_overlay().focused_device() == c.expected);
    NavigationManager::instance().go_back();
    drain();
    w.detach_tile();
}

TEST_CASE_METHOD(EntryFixture,
                 "the print-status light and chip follow the home light button, else the chamber",
                 "[led][entry][light_button]") {
    constexpr const char* kBulbOff = "\xF3\xB0\x8C\xB6";
    constexpr const char* kBulbOn = "\xF3\xB0\x9B\xA8";
    struct Case {
        bool home_button; ///< a home light button set to sb_leds
        const char* driven;
        const char* other;
    };
    const Case c = GENERATE(Case{false, "neopixel chamber_light", "neopixel sb_leds"},
                            Case{true, "neopixel sb_leds", "neopixel chamber_light"});
    CAPTURE(c.home_button);
    helix::test::ScopedHomeLayout layout(
        c.home_button ? nlohmann::json::array({helix::test::placed_light("led", 0)})
                      : nlohmann::json::array());
    if (c.home_button) {
        auto* cfg = Config::get_instance();
        cfg->set(cfg->df() + kLightButtonPendingPath, std::string(c.driven));
    }
    auto& ctrl = LedController::instance();
    const auto report = [&](const char* id, double level) {
        ctrl.update_from_status({{id, {{"color_data", {{level, level, level, 0.0}}}}}});
        drain();
    };
    {
        PrintLightTimelapseControls press;
        press.handle_light_button();
        drain();
    }
    CHECK(ctrl.native().has_strip_color(c.driven));
    CHECK_FALSE(ctrl.native().has_strip_color(c.other));
    report(c.driven, 0.0);

    PrintLightTimelapseControls controls;
    controls.init_subjects();
    lv_subject_t* icon = lv_xml_get_subject(nullptr, "light_button_icon");
    REQUIRE(icon != nullptr);
    drain();
    const auto shows = [&] { return std::string(lv_subject_get_string(icon)); };
    REQUIRE(shows() == kBulbOff);

    // Another light coming on moves no icon; the chip is the chamber light's alone.
    report(c.other, 1.0);
    CHECK(shows() == kBulbOff);
    CHECK(helix::led::chamber_light_on() == c.home_button);
    report(c.driven, 1.0);
    CHECK(shows() == kBulbOn);
    CHECK(helix::led::chamber_light_on());
    report(c.driven, 0.0);
    CHECK(shows() == kBulbOff);
    CHECK(helix::led::chamber_light_on() == c.home_button);

    controls.deinit_subjects();
}
