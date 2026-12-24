// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_context_menu.h"
#include "ui_nav_manager.h"
#include "ui_overlay_temp_graph.h"
#include "ui_printer_manager_overlay.h"
#include "ui_temperature_utils.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/printer_image_regions_test_access.h"
#include "../test_helpers/process_async_timers.h"
#include "../test_helpers/scoped_home_layout.h"
#include "../test_helpers/scoped_language.h"
#include "../test_helpers/scoped_pointer_indev.h"
#include "../test_helpers/update_queue_test_access.h"
#include "app_globals.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "json_utils.h"
#include "led/led_controller.h"
#include "led/ui_led_control_overlay.h"
#include "light_button_config.h"
#include "lock_manager.h"
#include "lvgl_image_writer.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "prerender_size_class.h"
#include "prerendered_images.h"
#include "printer_capabilities_state.h"
#include "printer_fan_state.h"
#include "printer_image_manager.h"
#include "printer_image_regions.h"
#include "printer_images.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "remote_screen_settings_manager.h"
#include "src/ui/panel_widgets/callout_chip.h"
#include "src/ui/panel_widgets/printer_image_widget.h"
#include "src/ui/panel_widgets/text_measure.h"
#include "theme_manager.h"
#include "tool_state.h"
#include "wizard_config_paths.h"

#include <array>
#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Live data: PrinterState -> chip shown/text, layout, taps

namespace {

/// Registers the widget's subjects and tags the fallback image (the widget shows
/// generic-corexy with no printer type) with the K1C's points, so the widget
/// under test is "tagged" while the returned guard lives.
[[nodiscard]] ScopedImageRegions prepare_tagged_widget(int src_w = 1601, int src_h = 1204) {
    helix::init_widget_registrations();
    helix::PanelWidgetManager::instance().init_widget_subjects();
    ImageRegions r;
    r.src_w = src_w;
    r.src_h = src_h;
    r.nozzle = {0.513f, 0.279f};
    r.part_fan = NormPoint{0.488f, 0.206f};
    r.chamber = NormPoint{0.313f, 0.379f};
    r.light = NormPoint{0.321f, 0.164f};
    r.bed_left = {0.308f, 0.571f};
    r.bed_right = {0.611f, 0.573f};
    return ScopedImageRegions({{"generic-corexy", r}});
}

/// Observer handlers run from the UpdateQueue, and the layout from a one-shot
/// timer they schedule; drain both until nothing is left.
void settle() {
    for (int i = 0; i < 4; ++i) {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        process_async_timers();
    }
}

std::string text_of(PanelWidgetHarness<PrinterImageWidget>& h, const char* chip) {
    return lv_label_get_text(lv_obj_find_by_name(h.child(chip), "chip_text"));
}
bool shown(PanelWidgetHarness<PrinterImageWidget>& h, const char* chip) {
    return !lv_obj_is_hidden(h.child(chip));
}

/// Native `chamber_light` and `sb_leds` strips with no known state while the
/// guard lives. Declare it before the harness: the widget observes the
/// controller's state subject.
struct ScopedLedStrips {
    explicit ScopedLedStrips(MoonrakerAPI* api = nullptr, MoonrakerClientMock* client = nullptr) {
        auto& ctrl = helix::led::LedController::instance();
        ctrl.deinit();
        ctrl.init(api, client);
        for (const char* id : {"neopixel chamber_light", "neopixel sb_leds"}) {
            helix::led::LedStripInfo s;
            s.id = id;
            s.name = id;
            s.backend = helix::led::LedBackendType::NATIVE;
            s.supports_color = true;
            ctrl.native().add_strip(s);
        }
    }
    ~ScopedLedStrips() {
        helix::led::LedController::instance().deinit();
    }
    ScopedLedStrips(const ScopedLedStrips&) = delete;
    ScopedLedStrips& operator=(const ScopedLedStrips&) = delete;

    /// Feeds a Klipper status frame reporting @p id fully on or off.
    static void report(const char* id, bool on) {
        const double v = on ? 1.0 : 0.0;
        helix::led::LedController::instance().update_from_status(
            {{id, {{"color_data", {{v, v, v, 0.0}}}}}});
    }
};

int mode_now() {
    return lv_subject_get_int(lv_xml_get_subject(nullptr, "printer_image_callout_mode"));
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "callouts: a chip shows while its reading matters, the bed chip until 50C",
                 "[printer_image][callouts]") {
    const auto regions = prepare_tagged_widget();
    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.resize(4, 4, 160, 160);
    auto& temps = state().temperature_state();
    const auto bed = [&](int temp, int target) {
        lv_subject_set_int(temps.get_bed_temp_subject(), temp);
        lv_subject_set_int(temps.get_bed_target_subject(), target);
        settle();
    };

    // Idle and cold.
    lv_subject_set_int(temps.get_active_extruder_temp_subject(), 250);
    lv_subject_set_int(temps.get_active_extruder_target_subject(), 0);
    lv_subject_set_int(state().fan_state().get_fan_speed_subject(), 0);
    bed(250, 0);
    for (const char* chip :
         {"callout_chip_bed", "callout_chip_nozzle", "callout_chip_fan", "callout_chip_toolhead"}) {
        CAPTURE(chip);
        CHECK_FALSE(shown(h, chip));
    }

    bed(400, 600); // heating
    CHECK_FALSE(lv_obj_is_hidden(h.child("callout_layer")));
    CHECK(shown(h, "callout_chip_bed"));
    CHECK(text_of(h, "callout_chip_bed") == "40 / 60°");
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "printer_image_callout_bed_heating")) ==
          1);

    bed(640, 0); // heater off, still hot
    CHECK(shown(h, "callout_chip_bed"));
    CHECK(text_of(h, "callout_chip_bed") == "64°"); // pinned: no unit letter

    bed(500, 0);
    CHECK_FALSE(shown(h, "callout_chip_bed"));
}

TEST_CASE_METHOD(LVGLUITestFixture, "callouts: a warm chamber glows at its level",
                 "[printer_image][callouts]") {
    const auto regions = prepare_tagged_widget();
    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.resize(8, 4, 480, 160);
    lv_subject_set_int(state().capabilities_state().subject(Capability::HasChamber), 1);
    lv_subject_set_int(state().temperature_state().get_chamber_temp_subject(), 500);
    settle();
    CHECK(lv_subject_get_int(
              lv_xml_get_subject(nullptr, "printer_image_callout_chamber_glow_level")) == 2);
    lv_obj_t* glow = h.child("callout_chamber_glow");
    CHECK_FALSE(lv_obj_is_hidden(glow));
    CHECK(lv_image_get_src(glow) != nullptr);

    lv_subject_set_int(state().temperature_state().get_chamber_temp_subject(), 250);
    settle();
    CHECK(lv_subject_get_int(
              lv_xml_get_subject(nullptr, "printer_image_callout_chamber_glow_level")) == 0);
    CHECK(lv_obj_is_hidden(glow));
    lv_subject_set_int(state().capabilities_state().subject(Capability::HasChamber), 0);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "callouts: compact chips: no icon, no unit letter, a smaller font",
                 "[printer_image][callouts]") {
    const auto regions = prepare_tagged_widget();
    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.resize(4, 4, 160, 160);
    lv_subject_set_int(state().temperature_state().get_bed_temp_subject(), 400);
    lv_subject_set_int(state().temperature_state().get_bed_target_subject(), 600);
    settle();
    lv_obj_update_layout(h.root());
    REQUIRE(callout_mode_is_compact(static_cast<CalloutMode>(mode_now())));
    lv_obj_t* chip = h.child("callout_chip_bed");
    lv_obj_t* label = lv_obj_find_by_name(chip, "chip_text");
    CHECK(text_of(h, "callout_chip_bed") == "40 / 60°");
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(chip, "heater_icon")));
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    CHECK(font == theme_manager_get_font("font_callout_compact"));
    // The same chip in a line mode is the full chip.
    h.resize(8, 4, 480, 160);
    settle();
    lv_obj_update_layout(h.root());
    REQUIRE(mode_now() == static_cast<int>(CalloutMode::BothSides));
    CHECK(text_of(h, "callout_chip_bed") == helix::ui::temperature::heater_display(400, 600).temp);
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(chip, "heater_icon")));
    CHECK(lv_obj_get_style_text_font(label, LV_PART_MAIN) == theme_manager_get_font("font_small"));
}

TEST_CASE_METHOD(LVGLUITestFixture, "callouts: a detached widget stops publishing",
                 "[printer_image][callouts]") {
    const auto regions = prepare_tagged_widget();
    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.resize(4, 4, 160, 160);
    lv_subject_set_int(state().temperature_state().get_bed_target_subject(), 0);
    lv_subject_set_int(state().temperature_state().get_bed_temp_subject(), 250);
    settle();
    lv_subject_t* bed_shown = lv_xml_get_subject(nullptr, "printer_image_callout_bed_shown");
    REQUIRE(lv_subject_get_int(bed_shown) == 0);
    h.widget().detach();
    lv_subject_set_int(state().temperature_state().get_bed_target_subject(), 600);
    settle();
    CHECK(lv_subject_get_int(bed_shown) == 0);
}

// The populate_widgets reuse path: the old component is deleted under the widget,
// then the SAME instance is attached to a fresh one (#1109 shape).
TEST_CASE_METHOD(LVGLUITestFixture, "callouts: a recycled instance drives its new tree",
                 "[printer_image][callouts]") {
    const auto regions = prepare_tagged_widget();
    auto& display = DisplaySettingsManager::instance();
    const bool prev_animations = display.get_animations_enabled();
    display.set_animations_enabled(true);
    PrinterImageWidget widget("printer_image");
    auto* comp1 =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "panel_widget_printer_image", nullptr));
    REQUIRE(comp1);
    widget.attach(comp1, test_screen());
    lv_obj_update_layout(comp1);
    widget.on_size_changed(4, 4, 160, 160);
    lv_subject_set_int(get_printer_state().temperature_state().get_bed_target_subject(), 800);
    lv_subject_set_int(get_printer_state().temperature_state().get_bed_temp_subject(), 600);
    lv_subject_set_int(get_printer_state().fan_state().get_fan_speed_subject(), 60);
    settle();
    REQUIRE(lv_anim_get(lv_obj_find_by_name(comp1, "callout_bed_glow"), nullptr) != nullptr);

    lv_obj_delete(comp1);
    settle();
    auto* comp2 =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "panel_widget_printer_image", nullptr));
    REQUIRE(comp2);
    widget.attach(comp2, test_screen());
    // Until the timer positions its chips, the new tree shows none of them.
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(comp2, "callout_layer")));
    lv_obj_update_layout(comp2);
    widget.on_size_changed(4, 4, 160, 160);
    lv_subject_set_int(get_printer_state().temperature_state().get_bed_target_subject(), 850);
    settle();
    lv_obj_update_layout(comp2);
    lv_obj_t* bed = lv_obj_find_by_name(comp2, "callout_chip_bed");
    CHECK_FALSE(lv_obj_is_hidden(bed));
    CHECK(lv_obj_get_x(bed) > 0);
    CHECK(lv_anim_get(lv_obj_find_by_name(comp2, "callout_bed_glow"), nullptr) != nullptr);
    widget.detach();
    lv_obj_delete(comp2);
    display.set_animations_enabled(prev_animations);
}

namespace {

/// The temperature graph overlay is a process-lifetime singleton observing this
/// case's subjects. Destroy it before they die, or a later case's destroy_all()
/// tears down observers on freed subjects.
struct TempGraphOverlayScope {
    ~TempGraphOverlayScope() {
        StaticPanelRegistry::instance().destroy_all();
        helix::ui::UpdateQueue::instance().drain();
    }
};

bool printer_manager_open() {
    lv_obj_t* root = get_printer_manager_overlay().get_root();
    return root && NavigationManager::instance().is_panel_in_stack(root);
}

void count_event_cb(lv_event_t* e) {
    ++*static_cast<int*>(lv_event_get_user_data(e));
}

size_t scripts_naming(const MoonrakerClientMock& client, const std::string& what) {
    const auto& h = client.gcode_script_history();
    return static_cast<size_t>(std::count_if(h.begin(), h.end(), [&](const std::string& s) {
        return s.find(what) != std::string::npos;
    }));
}

/// A widget whose LED controller sends through a mock client, with the chamber
/// light reported on and the light chip showing.
struct LightChipRig {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    std::unique_ptr<MoonrakerAPIMock> api;
    std::unique_ptr<ScopedLedStrips> leds;

    explicit LightChipRig(PrinterState& ps) {
        api = std::make_unique<MoonrakerAPIMock>(client, ps);
        leds = std::make_unique<ScopedLedStrips>(api.get(), &client);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "callouts: tapping the light chip switches the chamber light, not another strip",
                 "[printer_image][callouts]") {
    const auto regions = prepare_tagged_widget();
    LightChipRig rig(state());
    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.resize(4, 4, 160, 160);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "printer_has_led"), 1);
    ScopedLedStrips::report("neopixel chamber_light", true);
    settle();
    REQUIRE(shown(h, "callout_chip_light"));
    helix::ui::set_event_bubble_recursive(h.root());

    rig.client.clear_gcode_script_history();
    helix::ui::send_tap(h.child("callout_chip_light"));
    settle();
    CHECK(scripts_naming(rig.client, R"(LED="chamber_light" RED=0 GREEN=0 BLUE=0)") == 1);
    CHECK(scripts_naming(rig.client, "sb_leds") == 0);
    CHECK_FALSE(printer_manager_open());

    // A dark chip still shows, and a tap on it switches the light back on.
    ScopedLedStrips::report("neopixel chamber_light", false);
    settle();
    REQUIRE(shown(h, "callout_chip_light"));
    rig.client.clear_gcode_script_history();
    helix::ui::send_tap(h.child("callout_chip_light"));
    settle();
    CHECK(scripts_naming(rig.client, "chamber_light") == 1);
    CHECK(scripts_naming(rig.client, "RED=0 GREEN=0 BLUE=0") == 0);
    destroy_printer_manager_overlay();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "callouts: holding the light chip opens the LEDs overlay on the light it drives",
                 "[printer_image][callouts][light_chip]") {
    const auto regions = prepare_tagged_widget();
    LightChipRig rig(state());
    // Unset opens on the chamber light; a chosen strip opens on that strip.
    const std::string key = GENERATE(std::string(), std::string("neopixel sb_leds"));
    const std::string expect = key.empty() ? "neopixel chamber_light" : key;
    const std::string other = key.empty() ? "neopixel sb_leds" : "neopixel chamber_light";
    INFO("led: '" << key << "'");
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(test_screen());
    }
    NavigationManager::instance().set_panels(panels.data());

    // The overlay otherwise reopens on the last focused device. Opened and
    // closed before the widget exists: closing hides every screen child that
    // is not a main panel, the widget's tree included.
    ScopedLedStrips::report(other.c_str(), true);
    REQUIRE(helix::open_led_control_overlay(test_screen(), other) != nullptr);
    settle();
    NavigationManager::instance().go_back();
    settle();
    REQUIRE(get_led_control_overlay().focused_device() == other);

    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), HarnessConfig{{{"led", key}}},
                                             "printer_image");
    h.resize(4, 4, 160, 160);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "printer_has_led"), 1);
    ScopedLedStrips::report("neopixel chamber_light", true);
    settle();
    REQUIRE(shown(h, "callout_chip_light"));

    int long_presses_reaching_grid = 0;
    lv_obj_add_event_cb(h.root(), count_event_cb, LV_EVENT_LONG_PRESSED,
                        &long_presses_reaching_grid);
    helix::ui::set_event_bubble_recursive(h.root());
    lv_obj_update_layout(test_screen());
    lv_area_t box;
    lv_obj_get_coords(h.child("callout_chip_light"), &box);
    const int x = (box.x1 + box.x2) / 2;
    const int y = (box.y1 + box.y2) / 2;
    lv_point_t centre{x, y};
    lv_obj_t* hit = lv_indev_search_obj(test_screen(), &centre);
    REQUIRE(hit == h.child("callout_chip_light"));

    // A real press, held for three times the long-press time, then lifted: it is one
    // hold, and the lift must not also toggle the light.
    int holds_on_chip = 0;
    lv_obj_add_event_cb(h.child("callout_chip_light"), count_event_cb, LV_EVENT_LONG_PRESSED,
                        &holds_on_chip);
    rig.client.clear_gcode_script_history();
    helix_test::ScopedPointerIndev finger;
    finger.press(x, y);
    finger.hold(3 * finger.long_press_hold_ms());
    finger.release(x, y);
    settle();
    CHECK(get_led_control_overlay().focused_device() == expect);
    CHECK(long_presses_reaching_grid == 0);
    CHECK(holds_on_chip == 1);
    CHECK(scripts_naming(rig.client, "chamber_light") == 0);
    CHECK(scripts_naming(rig.client, "sb_leds") == 0);
    NavigationManager::instance().go_back();
    settle();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "callouts: the light chip's configure picker chooses and saves its lights",
                 "[printer_image][callouts][light_chip]") {
    helix::ui::ContextMenu::register_shared_callbacks();
    const auto regions = prepare_tagged_widget();
    const ScopedLedStrips leds;
    helix::test::ScopedHomeLayout layout(nlohmann::json::array(
        {{{"id", "printer_image"}, {"enabled", true}, {"col", 0}, {"row", 0}}}));
    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.widget().set_panel_id("home");
    h.resize(4, 4, 160, 160);
    settle();
    REQUIRE(h.widget().has_edit_configure());

    CHECK_FALSE(h.widget().on_edit_configure()); // the tile updates in place
    process_lvgl(30);
    lv_subject_t* selected = lv_xml_get_subject(nullptr, "led_picker_selected");
    REQUIRE(selected);
    CHECK(lv_subject_get_int(selected) == 0); // the chamber light, the default
    lv_obj_t* title = lv_obj_find_by_name(test_screen(), "card_title");
    REQUIRE(title != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(title));
    CHECK(lv_label_get_text(title)[0] != '\0');
    lv_obj_t* row = lv_obj_find_by_name(test_screen(), "led_picker_row_1");
    REQUIRE(row != nullptr);
    lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);

    CHECK(h.widget().light_key() == "neopixel sb_leds");
    CHECK(h.widget().light_targets() == std::vector<std::string>{"neopixel sb_leds"});
    const nlohmann::json saved =
        PanelWidgetManager::instance().get_widget_config("home").get_widget_config("printer_image");
    CHECK(json_util::safe_string(saved, "led") == "neopixel sb_leds");

    // All lights is the row under the list.
    h.widget().on_edit_configure();
    process_lvgl(30);
    lv_obj_t* all = lv_obj_find_by_name(test_screen(), "led_picker_all");
    REQUIRE(all != nullptr);
    lv_obj_send_event(all, LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);
    CHECK(h.widget().light_key() == "all");

    // The title follows the interface language.
    helix::ScopedLanguage de("de");
    h.widget().on_edit_configure();
    process_lvgl(30);
    lv_obj_t* de_title = lv_obj_find_by_name(test_screen(), "card_title");
    REQUIRE(de_title != nullptr);
    CHECK(std::string(lv_label_get_text(de_title)) == "Dieser Lichtchip steuert");
    lv_obj_send_event(lv_obj_find_by_name(test_screen(), "led_picker_all"), LV_EVENT_CLICKED,
                      nullptr);
    process_lvgl(50);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "callouts: tapping a light with no readable state flashes the dark bulb",
                 "[printer_image][callouts]") {
    // With no API nothing ever reports the strips' state.
    const auto regions = prepare_tagged_widget();
    const ScopedLedStrips leds;
    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.resize(4, 4, 160, 160);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "printer_has_led"), 1);
    settle();
    REQUIRE(shown(h, "callout_chip_light"));
    lv_obj_t* dark = lv_obj_find_by_name(h.child("callout_chip_light"), "callout_light_dark");
    REQUIRE(dark);
    REQUIRE_FALSE(lv_obj_is_hidden(dark));
    const lv_color_t resting = lv_obj_get_style_text_color(dark, LV_PART_MAIN);
    const lv_color_t lamp = theme_manager_get_color("light_icon_on");
    REQUIRE_FALSE(lv_color_eq(resting, lamp));

    helix::ui::send_tap(h.child("callout_chip_light"));
    CHECK(lv_color_eq(lv_obj_get_style_text_color(dark, LV_PART_MAIN), lamp));

    // The flash ends back on the chip's own muted color.
    for (int i = 0; i < 20; ++i) {
        lv_tick_inc(50);
        lv_timer_handler_safe();
    }
    CHECK(lv_color_eq(lv_obj_get_style_text_color(dark, LV_PART_MAIN), resting));
    CHECK(lv_obj_get_style_opa(dark, LV_PART_MAIN) == LV_OPA_COVER);
    settle();
}

namespace {

/// A PIN set and the screen locked while the guard lives.
struct ScopedScreenLock {
    ScopedScreenLock() {
        auto& lock = helix::LockManager::instance();
        lock.remove_pin();
        REQUIRE(lock.set_pin("1234"));
        lock.lock();
        REQUIRE(lock.is_locked());
    }
    ~ScopedScreenLock() {
        helix::LockManager::instance().remove_pin();
    }
    ScopedScreenLock(const ScopedScreenLock&) = delete;
    ScopedScreenLock& operator=(const ScopedScreenLock&) = delete;
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "callouts: the light chip neither switches nor opens anything while locked",
                 "[printer_image][callouts][lock]") {
    const auto regions = prepare_tagged_widget();
    LightChipRig rig(state());
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(test_screen());
    }
    NavigationManager::instance().set_panels(panels.data());
    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.resize(4, 4, 160, 160);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "printer_has_led"), 1);
    ScopedLedStrips::report("neopixel chamber_light", true);
    settle();
    REQUIRE(shown(h, "callout_chip_light"));
    lv_obj_t* overlay_root = helix::open_led_control_overlay(test_screen(), "neopixel sb_leds");
    REQUIRE(overlay_root != nullptr);
    settle();
    NavigationManager::instance().go_back();
    settle();
    REQUIRE_FALSE(NavigationManager::instance().is_panel_in_stack(overlay_root));

    {
        const ScopedScreenLock locked;
        rig.client.clear_gcode_script_history();
        helix::ui::send_tap(h.child("callout_chip_light"));
        lv_obj_send_event(h.child("callout_chip_light"), LV_EVENT_LONG_PRESSED, nullptr);
        settle();
        CHECK(rig.client.gcode_script_history().empty());
        CHECK_FALSE(NavigationManager::instance().is_panel_in_stack(overlay_root));
        CHECK(get_led_control_overlay().focused_device() == "neopixel sb_leds");
    }

    // Unlocked, the same tap switches the light: the guard is the lock, not a latch.
    helix::ui::send_tap(h.child("callout_chip_light"));
    settle();
    CHECK(scripts_naming(rig.client, "chamber_light") == 1);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "callouts: a chip tap under the home panel's bubbling tree opens only its "
                 "control",
                 "[printer_image][callouts]") {
    const auto regions = prepare_tagged_widget();
    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.resize(4, 4, 160, 160);
    lv_subject_set_int(state().temperature_state().get_bed_target_subject(), 600);
    settle();
    helix::ui::set_event_bubble_recursive(h.root());

    TempGraphOverlayScope overlay_scope;
    get_global_temp_graph_overlay().ensure_subjects();
    lv_subject_t* mode = lv_xml_get_subject(nullptr, "temp_graph_mode");
    REQUIRE(mode);
    lv_subject_set_int(mode, static_cast<int>(TempGraphOverlay::Mode::GraphOnly));
    helix::ui::send_tap(h.child("callout_chip_bed"));
    process_lvgl(30);
    CHECK(lv_subject_get_int(mode) == static_cast<int>(TempGraphOverlay::Mode::Bed));
    CHECK_FALSE(printer_manager_open());
    destroy_printer_manager_overlay();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "callouts: a tap on the bare printer image still opens the printer manager",
                 "[printer_image][callouts]") {
    const auto regions = prepare_tagged_widget();
    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.resize(4, 4, 160, 160);
    settle();
    helix::ui::set_event_bubble_recursive(h.root());

    helix::ui::send_tap(h.child("printer_image"));
    process_lvgl(30);
    CHECK(printer_manager_open());
    destroy_printer_manager_overlay();
}

// Leader lines, bed glow, and the image moving aside

namespace {

/// Where the layout draws the image when it does not move it: contain-fit into
/// the container, from prepare_tagged_widget()'s default source size.
CalloutRect fitted_image(PanelWidgetHarness<PrinterImageWidget>& h) {
    lv_obj_t* c = h.child("printer_container");
    return fit_image(lv_obj_get_content_width(c), lv_obj_get_content_height(c), 1601, 1204);
}

/// Deletes one scaled-image cache entry, refusing anything outside the cache.
void forget_cache_entry(const std::string& path) {
    REQUIRE(path.rfind(helix::get_printer_image_cache_dir() + "/", 0) == 0);
    REQUIRE(path.size() > 4);
    REQUIRE(path.compare(path.size() - 4, 4, ".bin") == 0);
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "callouts: pinned mode draws no lines",
                 "[printer_image][callouts]") {
    // A tile narrower than the bed chip has no edge to stagger it against: it pins.
    const auto regions = prepare_tagged_widget(400, 1600);
    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.resize(4, 4, 48, 320);
    lv_subject_set_int(state().temperature_state().get_bed_target_subject(), 600);
    settle();
    REQUIRE(mode_now() == static_cast<int>(CalloutMode::Pinned));
    CHECK(lv_obj_is_hidden(h.child("callout_line_bed")));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "callouts: a one-side layout moves the image aside; a wider tile restores it",
                 "[printer_image][callouts]") {
    const auto regions = prepare_tagged_widget();
    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.resize(8, 4, 400, 160);
    lv_subject_set_int(state().temperature_state().get_bed_target_subject(), 600);
    lv_subject_set_int(state().temperature_state().get_bed_temp_subject(), 400);
    settle();
    lv_obj_update_layout(h.root());
    REQUIRE(mode_now() == static_cast<int>(CalloutMode::OneSide));
    lv_obj_t* img = h.child("printer_image");
    lv_obj_t* container = h.child("printer_container");
    const CalloutRect fit = fitted_image(h);
    CHECK(lv_obj_get_x(img) == 0);
    CHECK(lv_obj_get_y(img) == fit.y);
    CHECK(lv_obj_get_width(img) == fit.w);
    CHECK(lv_obj_get_height(img) == fit.h);
    CHECK(lv_obj_get_x(h.child("callout_chip_bed")) >= fit.w);

    h.resize(8, 4, 480, 160);
    settle();
    lv_obj_update_layout(h.root());
    REQUIRE(mode_now() == static_cast<int>(CalloutMode::BothSides));
    CHECK(lv_obj_get_x(img) == 0);
    CHECK(lv_obj_get_y(img) == 0);
    CHECK(lv_obj_get_width(img) == lv_obj_get_content_width(container));
    CHECK(lv_obj_get_height(img) == lv_obj_get_content_height(container));

    // A tile with no area puts a moved image back too.
    h.resize(8, 4, 400, 160);
    settle();
    REQUIRE(mode_now() == static_cast<int>(CalloutMode::OneSide));
    REQUIRE(lv_obj_get_style_width(img, LV_PART_MAIN) != LV_PCT(100));
    h.resize(8, 4, 0, 0);
    settle();
    REQUIRE(mode_now() == static_cast<int>(CalloutMode::ImageOnly));
    CHECK(lv_obj_get_style_width(img, LV_PART_MAIN) == LV_PCT(100));
    CHECK(lv_obj_get_style_height(img, LV_PART_MAIN) == LV_PCT(100));
}

// The copy cut for the tile's full size must not be drawn at its scale once a
// one-side layout moves the image.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "callouts: a moved image swaps its exact-size copy for one cut for its new rect",
                 "[printer_image][callouts]") {
    const auto regions = prepare_tagged_widget();
    const std::string source = printer_images::default_printer_image_path();
    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.resize(8, 4, 480, 160);
    lv_obj_t* img = h.child("printer_image");
    lv_obj_t* container = h.child("printer_container");
    const std::string full = helix::get_cached_printer_image_path(
        source, lv_obj_get_content_width(container), lv_obj_get_content_height(container));
    const auto src_now = [&] {
        const auto* p = static_cast<const char*>(lv_image_get_src(img));
        return std::string(p ? p : "");
    };
    settle();
    REQUIRE(wait_until([&] { return src_now() == "A:" + full; }));

    h.resize(8, 4, 400, 160);
    const CalloutRect side = fit_image(lv_obj_get_content_width(container),
                                       lv_obj_get_content_height(container), 1601, 1204);
    const std::string moved = helix::get_cached_printer_image_path(source, side.w, side.h);
    forget_cache_entry(moved);
    settle();
    lv_obj_update_layout(h.root());
    REQUIRE(mode_now() == static_cast<int>(CalloutMode::OneSide));
    CHECK(lv_obj_get_width(img) == side.w);
    CHECK(lv_obj_get_height(img) == side.h);
    // Never the full-size copy; until the rect's own copy exists, the source
    // contain-scaled to the rect.
    CHECK(src_now() != "A:" + full);
    if (src_now() == source)
        CHECK(lv_image_get_inner_align(img) == LV_IMAGE_ALIGN_CONTAIN);

    // The rect's own copy, drawn 1:1.
    CHECK(wait_until([&] { return src_now() == "A:" + moved; }, 3000));
    CHECK(lv_image_get_inner_align(img) == LV_IMAGE_ALIGN_CENTER);
    CHECK(lv_image_get_scale(img) == LV_SCALE_NONE);
    h.widget().detach();
    forget_cache_entry(full);
    forget_cache_entry(moved);
}

// First display on a cold cache: the image moves while the full-size copy is
// still generating. That copy must not land on the moved image.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "callouts: a copy generated for the old rect does not land on a moved image",
                 "[printer_image][callouts]") {
    const auto regions = prepare_tagged_widget();
    const std::string source = printer_images::default_printer_image_path();

    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.resize(8, 4, 480, 160);
    lv_obj_t* img = h.child("printer_image");
    lv_obj_t* container = h.child("printer_container");
    const int area_h = lv_obj_get_content_height(container);
    const std::string full =
        helix::get_cached_printer_image_path(source, lv_obj_get_content_width(container), area_h);
    const CalloutRect side = fit_image(400, area_h, 1601, 1204);
    const std::string moved = helix::get_cached_printer_image_path(source, side.w, side.h);
    forget_cache_entry(full);
    forget_cache_entry(moved);
    const auto src_now = [&] {
        const auto* p = static_cast<const char*>(lv_image_get_src(img));
        return std::string(p ? p : "");
    };

    // Timers only: the refresh shows the source and the cache check hands the
    // full-size generation to a worker. Its result waits in the UpdateQueue.
    helix::ui::UpdateQueue::instance().drain_until_empty();
    process_async_timers();
    REQUIRE(src_now() == source);
    auto& q = helix::ui::UpdateQueue::instance();
    for (int i = 0; i < 2000 && !(std::filesystem::exists(full) &&
                                  !helix::ui::UpdateQueueTestAccess::queue_empty(q));
         ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    REQUIRE(std::filesystem::exists(full));

    // The image moves before that result is applied.
    h.resize(8, 4, 400, 160);
    process_async_timers();
    lv_obj_update_layout(h.root());
    REQUIRE(mode_now() == static_cast<int>(CalloutMode::OneSide));
    REQUIRE(lv_obj_get_width(img) == side.w);

    const bool landed = wait_until([&] { return src_now() == "A:" + moved; }, 3000);
    CHECK(src_now() != "A:" + full);
    CHECK(landed);
    h.widget().detach();
    forget_cache_entry(full);
    forget_cache_entry(moved);
}

TEST_CASE_METHOD(LVGLUITestFixture, "callouts: the bed glow pulses while animations are on",
                 "[printer_image][callouts]") {
    const auto regions = prepare_tagged_widget();
    auto& display = DisplaySettingsManager::instance();
    const bool prev = display.get_animations_enabled();
    display.set_animations_enabled(true);
    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.resize(8, 4, 480, 160);
    lv_subject_set_int(state().temperature_state().get_bed_target_subject(), 1000);
    lv_subject_set_int(state().temperature_state().get_bed_temp_subject(), 600);
    settle();
    lv_obj_t* glow = h.child("callout_bed_glow");
    REQUIRE_FALSE(lv_obj_is_hidden(glow));
    CHECK(lv_image_get_src(glow) != nullptr);
    CHECK(lv_anim_get(glow, nullptr) != nullptr);

    display.set_animations_enabled(false);
    settle();
    CHECK(lv_anim_get(glow, nullptr) == nullptr);

    display.set_animations_enabled(true);
    settle();
    REQUIRE(lv_anim_get(glow, nullptr) != nullptr);
    h.widget().detach();
    CHECK(lv_anim_get(glow, nullptr) == nullptr);
    display.set_animations_enabled(prev);
}

// A custom image can be re-imported in place: same id, same path, new pixels.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "callouts: a custom image re-imported under the same path lays out with its "
                 "new aspect",
                 "[printer_image][callouts]") {
    helix::init_widget_registrations();
    helix::PanelWidgetManager::instance().init_widget_subjects();
    const ScopedImageRegions untagged({});
    const std::filesystem::path root = std::filesystem::temp_directory_path() /
                                       ("helix-callout-reimport-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    auto& pim = helix::PrinterImageManager::instance();
    pim.init(root.string());
    Config* cfg = Config::get_instance();
    const std::string key = cfg->df() + helix::PRINTER_IMAGE;
    struct Restore {
        Config* cfg;
        std::string key;
        std::filesystem::path root;
        ~Restore() {
            cfg->set<std::string>(key, "");
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }
    } restore{cfg, key, root};
    const int size = helix::get_printer_image_size(
        lv_display_get_horizontal_resolution(lv_display_get_default()));
    const std::string bin = pim.get_custom_dir() + "reimport-" + std::to_string(size) + ".bin";
    const auto write_image = [&](int w, int h) {
        const std::vector<uint8_t> px(size_t(w) * size_t(h) * 4, 0x80);
        REQUIRE(helix::write_lvgl_bin(bin, w, h, LV_COLOR_FORMAT_ARGB8888, px.data(), px.size()));
    };
    write_image(40, 160); // tall: a side band holds the docked chips
    cfg->set<std::string>(key, "custom:reimport");

    PanelWidgetHarness<PrinterImageWidget> h(test_screen(), "printer_image");
    h.resize(8, 4, 480, 160);
    lv_subject_set_int(state().temperature_state().get_bed_target_subject(), 600);
    lv_subject_set_int(state().temperature_state().get_bed_temp_subject(), 400);
    settle();
    lv_obj_update_layout(h.root());
    REQUIRE(mode_now() == static_cast<int>(CalloutMode::Docked));
    lv_obj_t* container = h.child("printer_container");
    lv_obj_t* chip = h.child("callout_chip_bed");
    const int area_w = lv_obj_get_content_width(container);
    const int area_h = lv_obj_get_content_height(container);
    const CalloutRect tall = fit_image(area_w, area_h, 40, 160);
    REQUIRE(lv_obj_get_x(chip) >= tall.x + tall.w); // in the band beside the image

    // Re-imported wide: no band left, so the chip docks along the bottom edge.
    // Nothing else changes, so the refresh alone has to relayout.
    write_image(160, 40);
    h.widget().refresh_printer_image();
    settle();
    lv_obj_update_layout(h.root());
    REQUIRE(mode_now() == static_cast<int>(CalloutMode::Docked));
    CHECK(lv_obj_get_y(chip) + lv_obj_get_height(chip) ==
          area_h - theme_manager_get_spacing("space_xs"));
    h.widget().detach();
}
