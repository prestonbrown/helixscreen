// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_led_control_overlay.cpp
 * @brief The LEDs overlay model: which device is focused, the subjects its page
 * publishes, and that every control acts on the focused device alone.
 *
 * @see ui_led_control_overlay.h
 */

#include "ui_color_picker_view.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_swatch.h"
#include "ui_utils.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "led/led_auto_state.h"
#include "led/led_backend.h"
#include "led/led_controller.h"
#include "led/led_device_page.h"
#include "led/ui_led_control_overlay.h"
#include "lvgl/src/widgets/label/lv_label_private.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "subject_initializer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::led;

// Must live in namespace helix::led to match the friend declaration.
namespace helix::led {
class LedControlOverlayTestAccess {
  public:
    LedControlOverlayTestAccess() {
        overlay_.init_subjects();
    }

    /// Opens the overlay on @p requested the way open_led_control_overlay() does,
    /// without building or pushing a widget tree.
    void activate(const std::string& requested) {
        overlay_.request_focus(requested);
        overlay_.on_activate();
    }

    void tap_tab(int i) {
        overlay_.handle_tab_clicked(i);
    }
    [[nodiscard]] std::string focused() const {
        return overlay_.focused_device();
    }
    [[nodiscard]] static int int_subject(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }
    [[nodiscard]] static std::string str_subject(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_string(s);
    }
    void tap_swatch(int i) {
        overlay_.handle_swatch(i);
    }
    void tap_power() {
        overlay_.handle_power();
    }
    void drag_brightness(int pct) {
        overlay_.handle_brightness(pct);
    }
    void tap_white(int tone) {
        overlay_.handle_white(tone);
    }
    void tap_list_chip(int i) {
        overlay_.handle_list_chip(i);
    }
    void tap_level(int pct) {
        overlay_.handle_brightness(pct);
    }
    void tap_macro_on() {
        overlay_.handle_macro_on();
    }
    void tap_macro_off() {
        overlay_.handle_macro_off();
    }
    void tap_macro_toggle() {
        overlay_.handle_macro_toggle();
    }
    void tap_effects_none() {
        overlay_.handle_effects_none();
    }
    /// Custom color needs a root whose parent hosts the picker.
    void open_custom_color(lv_obj_t* root) {
        overlay_.overlay_root_ = root;
        overlay_.handle_custom_color();
    }
    void drop_root() {
        overlay_.overlay_root_ = nullptr;
    }
    /// Opens the session's own overlay, the lazy global a teardown destroys,
    /// on @p device with the Custom color picker showing.
    static void open_session_picker(const std::string& device, lv_obj_t* root) {
        auto& overlay = get_led_control_overlay();
        overlay.init_subjects();
        overlay.request_focus(device);
        overlay.on_activate();
        overlay.overlay_root_ = root;
        overlay.handle_custom_color();
    }
    /// What every close does before anything destroys the overlay, a
    /// session's end included.
    static void deactivate_overlay() {
        get_led_control_overlay().on_deactivating(DeactivateReason::Shutdown);
    }

  private:
    helix::led::LedControlOverlay overlay_;
};
} // namespace helix::led

using helix::led::LedControlOverlayTestAccess;

namespace {

LedStripInfo make_native_strip(const std::string& id, bool supports_color, bool supports_white) {
    LedStripInfo strip;
    strip.name = id;
    strip.id = id;
    strip.backend = LedBackendType::NATIVE;
    strip.supports_color = supports_color;
    strip.supports_white = supports_white;
    return strip;
}

/// Channel-wise equality within the rounding a status round-trip introduces.
bool within_rounding(uint32_t a, uint32_t b) {
    for (int shift : {16, 8, 0}) {
        const int d = static_cast<int>((a >> shift) & 0xFF) - static_cast<int>((b >> shift) & 0xFF);
        if (d < -2 || d > 2) {
            return false;
        }
    }
    return true;
}

void drain() {
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

// A controller wired to a mock API with a live connection, so commands reach
// the mock wire and the native color cache.
// LVGLUITestFixture registers the XML components the Custom color picker's
// modal is built from.
struct LedApplyColorFixture : public LVGLUITestFixture {
    MoonrakerClientMock mock_client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> mock_api;

    LedApplyColorFixture() {
        state.init_subjects(false);
        // execute_gcode()'s halted gate rejects every command while klippy reads
        // SHUTDOWN, and the global connection state gates dispatch too.
        state.set_klippy_state_sync(helix::KlippyState::READY);
        auto& ps = get_printer_state();
        lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                           static_cast<int>(helix::ConnectionState::CONNECTED));
        ps.set_klippy_state_sync(helix::KlippyState::READY);
        mock_api = std::make_unique<MoonrakerAPIMock>(mock_client, state);

        auto& ctrl = LedController::instance();
        ctrl.deinit();
        ctrl.init(mock_api.get(), &mock_client);
        drain();
        mock_client.clear_gcode_script_history();
    }

    ~LedApplyColorFixture() override {
        drain();
        LedAutoState::instance().set_strips({});
        LedController::instance().deinit();
    }

    /// Adds a native strip and selects nothing.
    void add_native(const std::string& id, bool color, bool white) {
        LedController::instance().native().add_strip(make_native_strip(id, color, white));
    }

    void add_effect(const std::string& name, const std::string& target, bool enabled) {
        LedEffectInfo e;
        e.name = name;
        e.display_name = LedEffectBackend::display_name_for_effect(name);
        e.target_leds = {target};
        e.enabled = enabled;
        LedController::instance().effects().add_effect(e);
    }

    void set_macros(const std::vector<LedMacroInfo>& macros) {
        auto& ctrl = LedController::instance();
        ctrl.set_configured_macros(macros);
        ctrl.rebuild_macro_backend();
    }

    static LedMacroInfo lamp_macro() {
        LedMacroInfo m;
        m.display_name = "Lamp";
        m.type = MacroLedType::ON_OFF;
        m.on_macro = "LIGHTS_ON";
        m.off_macro = "LIGHTS_OFF";
        return m;
    }

    static LedMacroInfo party_macro() {
        LedMacroInfo m;
        m.display_name = "Party";
        m.type = MacroLedType::PRESET;
        m.presets = {"LED_PARTY", "LED_RAINBOW"};
        return m;
    }

    [[nodiscard]] helix::led::NativeBackend::StripColor sent(const std::string& id) const {
        return LedController::instance().native().get_strip_color(id);
    }

    [[nodiscard]] bool wire_mentions(const std::string& needle) const {
        const auto h = mock_client.gcode_script_history();
        return std::any_of(h.begin(), h.end(), [&needle](const std::string& s) {
            return s.find(needle) != std::string::npos;
        });
    }

    static nlohmann::json leds_config() {
        auto* cfg = Config::get_instance();
        const auto* node = cfg->try_get_json(cfg->df() + "leds");
        return node != nullptr ? *node : nlohmann::json();
    }
};

} // namespace

TEST_CASE_METHOD(LedApplyColorFixture, "overlay: which device the page opens on and moves to",
                 "[led][overlay]") {
    add_native("neopixel sb_leds", true, false);
    add_native("neopixel chamber_light", true, true);
    set_macros({lamp_macro()});
    // Auto-state names another device than the tab tapped below, so a tap that wrote it shows.
    LedAutoState::instance().set_strips({"neopixel chamber_light"});
    const nlohmann::json before = leds_config();

    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    access.activate("neopixel nonexistent");
    CHECK(access.focused() == "neopixel chamber_light");
    CHECK(access.int_subject("led_focused_tab") == 1);

    // A tab tap changes focus and nothing else.
    access.tap_tab(0);
    CHECK(access.focused() == "neopixel sb_leds");
    CHECK(access.int_subject("led_focused_tab") == 0);
    CHECK(LedAutoState::instance().strips() == std::vector<std::string>{"neopixel chamber_light"});
    CHECK(leds_config() == before);

    access.activate("");
    CHECK(access.focused() == "neopixel sb_leds"); // the last focused one

    access.activate("macro:Lamp");
    REQUIRE(access.focused() == "macro:Lamp");
    set_macros({});
    access.activate("");
    CHECK(access.focused() == "neopixel chamber_light");
    CHECK(access.int_subject("led_tab_count") == 2);
}

TEST_CASE_METHOD(LedApplyColorFixture, "overlay: overlay with no devices", "[led][overlay]") {
    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    access.activate("");

    CHECK(access.int_subject("led_tab_count") == 0);
    CHECK(access.focused().empty());
    access.tap_power();
    access.drag_brightness(50);
    access.tap_swatch(0);
    access.tap_white(1);
    access.tap_list_chip(0);
    access.tap_effects_none();
    CHECK(mock_client.gcode_script_history().empty());
}

TEST_CASE_METHOD(LedApplyColorFixture, "overlay: page subjects follow the classifier",
                 "[led][overlay]") {
    add_native("neopixel chamber_light", true, true);
    add_effect("led_effect rainbow", "neopixel chamber_light", false);
    set_macros({party_macro()});

    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    access.activate("neopixel chamber_light");

    CHECK(access.int_subject("led_page_lamp") == static_cast<int>(LampControl::PowerAndBrightness));
    CHECK(access.int_subject("led_page_white") == static_cast<int>(WhiteMode::WChannel));
    CHECK(access.int_subject("led_page_color_vis") == 1);
    CHECK(access.int_subject("led_page_list") == static_cast<int>(ListKind::Effects));
    CHECK(access.int_subject("led_chip_count") == 1);
    CHECK(access.str_subject("led_chip_label_0") == "Rainbow");
    CHECK(access.int_subject("led_swatch_count") == 7);

    access.activate("macro:Party");

    CHECK(access.int_subject("led_page_lamp") == static_cast<int>(LampControl::None));
    CHECK(access.int_subject("led_page_white") == static_cast<int>(WhiteMode::None));
    CHECK(access.int_subject("led_page_color_vis") == 0);
    CHECK(access.int_subject("led_page_list") == static_cast<int>(ListKind::Presets));
    CHECK(access.int_subject("led_chip_count") == 2);
    CHECK(access.str_subject("led_chip_label_0") == "Party");
    CHECK(access.str_subject("led_chip_label_1") == "Rainbow");
}

TEST_CASE_METHOD(LedApplyColorFixture, "overlay: a state bump updates dots but not the slider",
                 "[led][overlay]") {
    add_native("neopixel chamber_light", true, true);
    add_native("neopixel sb_leds", true, false);
    auto& ctrl = LedController::instance();
    ctrl.update_from_status({{"neopixel chamber_light", {{"color_data", {{0.4, 0.4, 0.4, 0.0}}}}}});

    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    access.activate("neopixel chamber_light");
    REQUIRE(access.int_subject("led_page_brightness") == 40);

    ctrl.update_from_status({{"neopixel chamber_light", {{"color_data", {{0.9, 0.9, 0.9, 0.0}}}}},
                             {"neopixel sb_leds", {{"color_data", {{1.0, 1.0, 1.0}}}}}});
    drain();

    CHECK(access.int_subject("led_page_brightness") == 40);
    CHECK(access.str_subject("led_page_brightness_text") == "40%");
    CHECK(access.int_subject("led_tab_dot_1") == static_cast<int>(PowerState::On));

    // The next control acts at the brightness the slider shows.
    access.tap_swatch(0);
    uint32_t base = 0;
    int pct = 0;
    double white = 0.0;
    sent("neopixel chamber_light").decompose(base, pct, white);
    CHECK(pct == 40);
}

TEST_CASE_METHOD(LedApplyColorFixture, "overlay: controls act on the focused device only",
                 "[led][overlay]") {
    add_native("neopixel strip_a", true, false);
    add_native("neopixel strip_b", true, false);

    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    access.activate("neopixel strip_a");
    access.tap_swatch(0);

    uint32_t base = 0;
    int pct = 0;
    double white = 0.0;
    sent("neopixel strip_a").decompose(base, pct, white);
    CHECK(within_rounding(base, LedController::instance().color_presets()[0]));
    CHECK(white == Catch::Approx(0.0).margin(0.001));
    CHECK_FALSE(LedController::instance().native().has_strip_color("neopixel strip_b"));
    CHECK(access.int_subject("led_selected_swatch") == 0);

    drain();
    mock_client.clear_gcode_script_history();
    access.tap_power();
    drain();

    CHECK(wire_mentions("strip_a"));
    CHECK_FALSE(wire_mentions("strip_b"));
}

TEST_CASE_METHOD(LedApplyColorFixture, "overlay: a swatch keeps the brightness and clears W",
                 "[led][overlay]") {
    add_native("neopixel chamber_light", true, true);
    LedController::instance().update_from_status(
        {{"neopixel chamber_light", {{"color_data", {{0.0, 0.0, 0.0, 0.6}}}}}});

    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    access.activate("neopixel chamber_light");
    REQUIRE(access.int_subject("led_page_white_sel") == static_cast<int>(WhiteTone::Neutral));
    access.tap_swatch(4);

    uint32_t base = 0;
    int pct = 0;
    double white = 0.0;
    sent("neopixel chamber_light").decompose(base, pct, white);
    CHECK(within_rounding(base, LedController::instance().color_presets()[4]));
    CHECK(pct == 60);
    CHECK(white == Catch::Approx(0.0).margin(0.001));
    CHECK(access.int_subject("led_page_white_sel") == -1);
    CHECK(access.int_subject("led_selected_swatch") == 4);
}

TEST_CASE_METHOD(LedApplyColorFixture, "overlay: each control sends the strip's channels",
                 "[led][overlay]") {
    using Act = void (*)(LedControlOverlayTestAccess&);
    struct Row {
        const char* name;
        const char* id;
        bool color;
        bool white;
        uint32_t last_color;
        double last_white;
        int last_brightness;
        bool reports_full_w; // the strip has already reported W at full
        Act act;
        double rgb; // each of r, g and b
        double w;   // < 0: lit at any level
    };
    const Row rows[] = {
        {"white section on RGBW", "neopixel chamber_light", true, true, 0xFF4444, 0.0, 100, false,
         [](LedControlOverlayTestAccess& a) {
             a.tap_white(static_cast<int>(WhiteTone::Neutral));
             CHECK(a.int_subject("led_page_white_sel") == static_cast<int>(WhiteTone::Neutral));
             CHECK(a.int_subject("led_selected_swatch") == -1);
         },
         0.0, -1},
        {"a single channel dims through W", "led case_light", false, false, 0xFFFFFF, 0.0, 100,
         true,
         [](LedControlOverlayTestAccess& a) {
             a.drag_brightness(15);
             CHECK(a.str_subject("led_page_brightness_text") == "15%");
         },
         0.0, 0.15},
        {"a level chip on a white-only strip", "led case_light", false, false, 0xFFFFFF, 0.0, 100,
         true,
         [](LedControlOverlayTestAccess& a) {
             REQUIRE(a.int_subject("led_page_list") == static_cast<int>(ListKind::LevelChips));
             a.tap_level(25);
             CHECK(a.int_subject("led_page_level") == 25);
         },
         0.0, 0.25},
        {"white-only after a red look", "led case_light", false, true, 0xFF4444, 0.0, 60, false,
         [](LedControlOverlayTestAccess& a) {
             REQUIRE_FALSE(LedController::instance().native().has_strip_color("led case_light"));
             a.tap_level(100);
         },
         0.0, 1.0},
        {"RGB-only after a W-only look", "neopixel rgb", true, false, 0, 1.0, 80, false,
         [](LedControlOverlayTestAccess& a) {
             REQUIRE(a.int_subject("led_page_brightness") == 80);
             a.drag_brightness(50);
         },
         0.5, 0.0},
    };
    auto& ctrl = LedController::instance();
    helix::PrinterState ps;
    for (const Row& row : rows) {
        INFO(row.name);
        ctrl.deinit();
        ctrl.init(mock_api.get(), &mock_client);
        add_native(row.id, row.color, row.white);
        ctrl.set_last_color(row.last_color);
        ctrl.set_last_white(row.last_white);
        ctrl.set_last_brightness(row.last_brightness);
        if (row.reports_full_w) {
            ctrl.update_from_status({{row.id, {{"color_data", {{0.0, 0.0, 0.0, 1.0}}}}}});
        }
        LedControlOverlayTestAccess access;
        access.activate(row.id);
        row.act(access);

        const auto c = sent(row.id);
        CHECK(c.r == Catch::Approx(row.rgb).margin(0.005));
        CHECK(c.g == Catch::Approx(row.rgb).margin(0.005));
        CHECK(c.b == Catch::Approx(row.rgb).margin(0.005));
        if (row.w < 0) {
            CHECK(c.w > 0.0);
        } else {
            CHECK(c.w == Catch::Approx(row.w).margin(0.001));
        }
    }
}

TEST_CASE_METHOD(LedApplyColorFixture, "overlay: the effect chips tap, follow status and stop",
                 "[led][overlay]") {
    add_native("neopixel strip_a", true, false);
    add_native("neopixel strip_b", true, false);
    add_effect("led_effect breathe", "neopixel strip_a", false);
    add_effect("led_effect fire", "neopixel strip_a", false);
    add_effect("led_effect sparkle", "neopixel strip_b", true);

    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    access.activate("neopixel strip_a");
    auto& ctrl = LedController::instance();
    const auto chip = [&] { return access.int_subject("led_active_chip"); };
    const auto running = [&](const char* effect, bool on) {
        ctrl.update_from_status({{effect, {{"enabled", on}}}});
        drain();
    };
    REQUIRE(chip() == -1);
    running("led_effect fire", true);
    CHECK(chip() == 1);
    running("led_effect fire", false);
    CHECK(chip() == -1);

    // A tapped chip holds through an unrelated frame until a frame names another.
    access.tap_list_chip(1);
    CHECK(chip() == 1);
    drain();
    CHECK(wire_mentions("EFFECT=fire"));
    CHECK_FALSE(wire_mentions("EFFECT=breathe"));
    ctrl.update_from_status({{"neopixel strip_b", {{"color_data", {{1.0, 0.0, 0.0}}}}}});
    drain();
    CHECK(chip() == 1);
    running("led_effect breathe", true);
    CHECK(chip() == 0);
    running("led_effect breathe", false);

    // A confirming frame ends the pending chip.
    access.tap_list_chip(1);
    running("led_effect fire", true);
    REQUIRE(chip() == 1);
    running("led_effect fire", false);
    CHECK(chip() == -1);

    // A tapped chip no frame answers times out.
    access.tap_list_chip(1);
    process_lvgl(1000);
    REQUIRE(chip() == 1);
    process_lvgl(4000);
    drain();
    CHECK(chip() == -1);

    // None stops the focused strip's running effect only.
    running("led_effect fire", true);
    mock_client.clear_gcode_script_history();
    access.tap_effects_none();
    CHECK(chip() == -1);
    drain();
    CHECK(wire_mentions("EFFECT=fire STOP=1"));
    CHECK_FALSE(wire_mentions("EFFECT=sparkle"));
    CHECK_FALSE(wire_mentions("EFFECT=breathe"));
}

TEST_CASE_METHOD(LedApplyColorFixture,
                 "overlay: Cancel in Custom color restarts the effect a preview stopped",
                 "[led][overlay][color_picker]") {
    add_native("neopixel strip_a", true, false);
    add_effect("led_effect fire", "neopixel strip_a", true);
    add_effect("led_effect breathe", "neopixel strip_a", false);

    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    access.activate("neopixel strip_a");
    lv_obj_t* host = lv_obj_create(test_screen());
    access.open_custom_color(lv_obj_create(host));
    helix::ui::ColorPickerView* picker = helix::ui::ColorPickerView::active();
    REQUIRE(picker != nullptr);
    picker->pick_cell(3);
    drain();
    REQUIRE(wire_mentions("EFFECT=fire STOP=1"));
    mock_client.clear_gcode_script_history();

    lv_obj_send_event(lv_obj_find_by_name(test_screen(), "cpm_cancel"), LV_EVENT_CLICKED, nullptr);
    drain();
    const auto h = mock_client.gcode_script_history();
    INFO(h.size());
    CHECK(std::any_of(h.begin(), h.end(),
                      [](const std::string& s) { return s == "SET_LED_EFFECT EFFECT=fire"; }));
    CHECK_FALSE(wire_mentions("EFFECT=breathe"));
    access.drop_root();
}

TEST_CASE_METHOD(LedApplyColorFixture,
                 "overlay: a preview back on the original color does not restart the effect",
                 "[led][overlay][color_picker]") {
    add_native("neopixel strip_a", true, false);
    add_effect("led_effect fire", "neopixel strip_a", true);

    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    access.activate("neopixel strip_a");
    lv_obj_t* host = lv_obj_create(test_screen());
    access.open_custom_color(lv_obj_create(host));
    helix::ui::ColorPickerView* picker = helix::ui::ColorPickerView::active();
    REQUIRE(picker != nullptr);
    const uint32_t original = picker->color();
    picker->pick_cell(3);
    drain();
    mock_client.clear_gcode_script_history();

    // Typing the original color back previews it; the picker stays open.
    char hex[8];
    std::snprintf(hex, sizeof(hex), "%06X", original);
    picker->open_keypad();
    for (const char* c = hex; *c; ++c) {
        picker->keypad_key(*c);
    }
    picker->keypad_ok();
    drain();
    const auto h = mock_client.gcode_script_history();
    CHECK_FALSE(std::any_of(h.begin(), h.end(), [](const std::string& s) {
        return s == "SET_LED_EFFECT EFFECT=fire";
    }));
    lv_obj_send_event(lv_obj_find_by_name(test_screen(), "cpm_cancel"), LV_EVENT_CLICKED, nullptr);
    drain();
    access.drop_root();
}

TEST_CASE_METHOD(LedApplyColorFixture, "overlay: a macro preset chip runs that macro",
                 "[led][overlay]") {
    set_macros({party_macro()});

    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    access.activate("macro:Party");
    access.tap_list_chip(1);
    drain();

    CHECK(wire_mentions("LED_RAINBOW"));
    CHECK_FALSE(wire_mentions("LED_PARTY"));
}

TEST_CASE_METHOD(LedApplyColorFixture,
                 "overlay: an off white-only strip after a red look puts it all on W",
                 "[led][overlay]") {
    add_native("led case_light", /*color=*/false, /*white=*/true);
    auto& ctrl = LedController::instance();
    ctrl.set_last_color(0xFF4444);
    ctrl.set_last_white(0.0);
    ctrl.set_last_brightness(60);

    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    access.activate("led case_light");
    REQUIRE_FALSE(ctrl.native().has_strip_color("led case_light"));
    access.tap_level(100);

    auto c = sent("led case_light");
    CHECK(c.w == Catch::Approx(1.0).margin(0.001));
    CHECK(c.r == Catch::Approx(0.0).margin(0.001));
    CHECK(c.g == Catch::Approx(0.0).margin(0.001));
    CHECK(c.b == Catch::Approx(0.0).margin(0.001));
}

TEST_CASE_METHOD(LedApplyColorFixture,
                 "overlay: an off RGB-only strip after a W-only look lights RGB white",
                 "[led][overlay]") {
    add_native("neopixel rgb", true, false);
    auto& ctrl = LedController::instance();
    ctrl.set_last_color(0);
    ctrl.set_last_white(1.0);
    ctrl.set_last_brightness(80);

    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    access.activate("neopixel rgb");
    REQUIRE(access.int_subject("led_page_brightness") == 80);
    access.drag_brightness(50);

    auto c = sent("neopixel rgb");
    CHECK(c.r == Catch::Approx(0.5).margin(0.005));
    CHECK(c.g == Catch::Approx(0.5).margin(0.005));
    CHECK(c.b == Catch::Approx(0.5).margin(0.005));
    CHECK(c.w == Catch::Approx(0.0).margin(0.001));
}

TEST_CASE_METHOD(LedApplyColorFixture, "overlay: an output pin's slider sets that pin",
                 "[led][overlay]") {
    add_native("neopixel chamber_light", true, true);
    LedStripInfo pin;
    pin.name = "Enclosure";
    pin.id = "output_pin enclosure";
    pin.backend = LedBackendType::OUTPUT_PIN;
    pin.supports_color = false;
    pin.supports_white = false;
    pin.is_pwm = true;
    LedController::instance().output_pin().add_pin(pin);

    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    access.activate("output_pin enclosure");
    access.drag_brightness(40);
    drain();

    CHECK(wire_mentions("SET_PIN PIN=enclosure VALUE=0.4000"));
    CHECK_FALSE(wire_mentions("SET_LED"));
}

TEST_CASE_METHOD(LedApplyColorFixture, "overlay: macro buttons run the focused device's macros",
                 "[led][overlay]") {
    LedMacroInfo toggle;
    toggle.display_name = "Toggle";
    toggle.type = MacroLedType::TOGGLE;
    toggle.toggle_macro = "LIGHT_TOGGLE";
    set_macros({lamp_macro(), toggle});

    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    access.activate("macro:Lamp");
    CHECK(access.str_subject("led_page_note") == "ON: LIGHTS_ON | OFF: LIGHTS_OFF");

    access.tap_macro_on();
    drain();
    CHECK(wire_mentions("LIGHTS_ON"));
    CHECK_FALSE(wire_mentions("LIGHTS_OFF"));

    mock_client.clear_gcode_script_history();
    access.tap_macro_off();
    drain();
    CHECK(wire_mentions("LIGHTS_OFF"));
    CHECK_FALSE(wire_mentions("LIGHTS_ON"));

    access.activate("macro:Toggle");
    CHECK(access.str_subject("led_page_note") == "TOGGLE: LIGHT_TOGGLE");
    mock_client.clear_gcode_script_history();
    access.tap_macro_toggle();
    drain();
    CHECK(wire_mentions("LIGHT_TOGGLE"));

    // A light button toggles from what was pressed here: a TOGGLE lamp last sent
    // off stays off when everything is switched off.
    auto& ctrl = LedController::instance();
    CHECK_FALSE(ctrl.toggle_power({"macro:Toggle"}));
    drain();
    mock_client.clear_gcode_script_history();
    ctrl.set_power({"macro:Toggle"}, false);
    drain();
    CHECK_FALSE(wire_mentions("LIGHT_TOGGLE"));

    access.activate("macro:Lamp");
    access.tap_macro_on();
    drain();
    mock_client.clear_gcode_script_history();
    CHECK_FALSE(ctrl.toggle_power({"macro:Lamp"}));
    drain();
    CHECK(wire_mentions("LIGHTS_OFF"));
}

// The XML view over the model

namespace {

/// The overlay built from its real XML, opened on an RGBW strip with one effect.
struct OverlayXmlFixture : public LVGLUITestFixture {
    lv_obj_t* root = nullptr;

    OverlayXmlFixture() {
        auto& ctrl = LedController::instance();
        ctrl.deinit();
        ctrl.init(nullptr, nullptr);
        ctrl.native().add_strip(make_native_strip("neopixel chamber_light", true, true));
        ctrl.native().add_strip(make_native_strip("neopixel sb_leds", true, false));
        LedEffectInfo glow;
        glow.name = "led_effect glow";
        glow.display_name = "Glow";
        glow.target_leds = {"neopixel chamber_light"};
        ctrl.effects().add_effect(glow);

        helix::ui::destroy_static_panels();
        drain();
        std::array<lv_obj_t*, kUiPanelCount> panels{};
        for (auto& p : panels) {
            p = lv_obj_create(test_screen());
        }
        NavigationManager::instance().set_panels(panels.data());
        root = helix::open_led_control_overlay(test_screen(), "neopixel chamber_light");
        drain();
        REQUIRE(root != nullptr);
    }

    ~OverlayXmlFixture() override {
        drain();
        NavigationManager::instance().shutdown();
        helix::ui::destroy_static_panels();
        drain();
        LedController::instance().deinit();
    }

    lv_obj_t* find(const char* name) const {
        return lv_obj_find_by_name(root, name);
    }

    /// find() for a control the test needs: a missing one fails here, naming it,
    /// instead of reaching LVGL as nullptr.
    lv_obj_t* need(const char* name) const {
        lv_obj_t* obj = find(name);
        INFO("ui_xml has no widget named " << name);
        REQUIRE(obj != nullptr);
        return obj;
    }
};

} // namespace

TEST_CASE_METHOD(OverlayXmlFixture, "overlay XML: a tab click focuses that tab's device",
                 "[led][overlay][xml]") {
    lv_obj_t* tab = need("led_tab_1");
    REQUIRE(tab != nullptr);
    lv_obj_send_event(tab, LV_EVENT_CLICKED, nullptr);
    CHECK(get_led_control_overlay().focused_device() == "neopixel sb_leds");
    CHECK(LedControlOverlayTestAccess::int_subject("led_focused_tab") == 1);
}

namespace {

/// Sends the tone, then feeds back what the strip reports: each channel as the
/// 8-bit level the LED holds, the way a status frame returns it. Reopens the page.
int white_sel_after_readback(LedControlOverlayTestAccess& access, const std::string& id, int tone) {
    access.tap_white(tone);
    const auto c = LedController::instance().native().get_strip_color(id);
    const bool rgbw = find_strip(LedController::instance().native().strips(), id)->supports_white;
    auto held = [](double v) { return std::round(v * 255.0) / 255.0; };
    nlohmann::json data = rgbw ? nlohmann::json::array({held(c.r), held(c.g), held(c.b), held(c.w)})
                               : nlohmann::json::array({held(c.r), held(c.g), held(c.b)});
    LedController::instance().update_from_status({{id, {{"color_data", {data}}}}});
    drain();
    access.activate(id);
    return LedControlOverlayTestAccess::int_subject("led_page_white_sel");
}

} // namespace

TEST_CASE_METHOD(LedApplyColorFixture, "overlay: the ring follows the color read from the strip",
                 "[led][overlay]") {
    struct Row {
        const char* name;
        const char* id;
        bool white;
        nlohmann::json color_data;
        int white_sel;
        int swatch;
    };
    const Row rows[] = {
        {"plain RGB white on RGBW",
         "neopixel chamber_light",
         true,
         {0.5, 0.5, 0.5, 0.0},
         static_cast<int>(WhiteTone::Neutral),
         -1},
        {"a red tint under a lit W is Custom",
         "neopixel tinted",
         true,
         {0.6, 0.0, 0.0, 0.3},
         -1,
         -2},
        {"plain white on RGB only",
         "neopixel rgb",
         false,
         {1.0, 1.0, 1.0},
         static_cast<int>(WhiteTone::Neutral),
         -1},
    };
    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    for (const Row& row : rows) {
        INFO(row.name);
        add_native(row.id, true, row.white);
        LedController::instance().update_from_status(
            {{row.id, {{"color_data", {row.color_data}}}}});
        access.activate(row.id);
        CHECK(access.int_subject("led_page_white_sel") == row.white_sel);
        CHECK(access.int_subject("led_selected_swatch") == row.swatch);
    }

    // Dim enough that 8-bit levels scaled back to full brightness drift by a few
    // steps: the ring still finds the tone.
    add_native("neopixel rgbw", true, true);
    for (int tone = 0; tone < 3; ++tone) {
        for (const char* id : {"neopixel rgbw", "neopixel rgb"}) {
            CAPTURE(id, tone);
            access.activate(id);
            access.drag_brightness(10);
            CHECK(white_sel_after_readback(access, id, tone) == tone);
        }
    }

    // Every preset rings itself, tapped and read back.
    const auto presets = LedController::instance().color_presets();
    for (int pct : {100, 50, 10}) {
        for (size_t i = 0; i < presets.size(); ++i) {
            INFO("brightness " << pct << " preset " << i);
            access.activate("neopixel rgbw");
            access.drag_brightness(pct);
            access.tap_swatch(static_cast<int>(i));
            CHECK(access.int_subject("led_selected_swatch") == static_cast<int>(i));

            const auto c = LedController::instance().native().get_strip_color("neopixel rgbw");
            auto held = [](double v) { return std::round(v * 255.0) / 255.0; };
            LedController::instance().update_from_status(
                {{"neopixel rgbw",
                  {{"color_data", {{held(c.r), held(c.g), held(c.b), held(c.w)}}}}}});
            drain();
            access.activate("neopixel rgbw");
            CHECK(access.int_subject("led_selected_swatch") == static_cast<int>(i));
        }
    }
}

TEST_CASE_METHOD(LedApplyColorFixture,
                 "overlay: a WLED page is neutral white, not the last strip's color",
                 "[led][overlay]") {
    add_native("neopixel chamber_light", true, true);
    LedStripInfo strip;
    strip.id = "printer_led";
    strip.name = "printer_led";
    strip.backend = LedBackendType::WLED;
    strip.supports_color = true;
    strip.supports_white = true;
    LedController::instance().wled().add_strip(strip);

    helix::PrinterState ps;
    LedControlOverlayTestAccess access;
    access.activate("neopixel chamber_light");
    access.tap_swatch(0);
    REQUIRE(lv_color_to_u32(lv_subject_get_color(lv_xml_get_subject(nullptr, "led_page_color"))) !=
            lv_color_to_u32(lv_color_hex(0xFFFFFF)));

    access.tap_tab(1);
    REQUIRE(access.focused() == "printer_led");
    CHECK((lv_color_to_u32(lv_subject_get_color(lv_xml_get_subject(nullptr, "led_page_color"))) &
           0xFFFFFF) == 0xFFFFFFu);
    CHECK(LedController::instance().device_state("printer_led").rgb == 0xFFFFFFu);
}

TEST_CASE_METHOD(OverlayXmlFixture, "overlay XML: a tab dot shows exactly its device's state",
                 "[led][overlay][xml]") {
    auto visible_dots = [this](const char* tab) {
        lv_obj_t* dot = lv_obj_find_by_name(need(tab), "light_dot");
        REQUIRE(dot != nullptr);
        std::vector<int> shown;
        for (uint32_t i = 0; i < lv_obj_get_child_count(dot); ++i) {
            if (!lv_obj_is_hidden(lv_obj_get_child(dot, static_cast<int32_t>(i)))) {
                shown.push_back(static_cast<int>(i));
            }
        }
        return shown;
    };
    // Children: 0 lit, 1 off ring, 2 unknown ring. No state read yet: unknown.
    CHECK(visible_dots("led_tab_1") == std::vector<int>{2});

    LedController::instance().update_from_status(
        {{"neopixel sb_leds", {{"color_data", {{1.0, 0.0, 0.0}}}}}});
    drain();
    CHECK(visible_dots("led_tab_1") == std::vector<int>{0});
    // The lit dot is a colour swatch: the painter draws the LED's colour and
    // owns its edge, so the dot itself carries no border.
    lv_obj_t* lit = lv_obj_find_by_name(need("led_tab_1"), "light_dot_lit");
    REQUIRE(lit != nullptr);
    lv_obj_t* disc = lv_obj_find_by_name(lit, "color_swatch_disc");
    REQUIRE(disc != nullptr);
    CHECK(helix::ui::has_swatch_paint(disc));
    CHECK((lv_color_to_u32(helix::ui::swatch_color_of(lit)) & 0xFFFFFF) == 0xFF0000u);
    CHECK(lv_obj_get_style_border_width(disc, LV_PART_MAIN) == 0);

    LedController::instance().update_from_status(
        {{"neopixel sb_leds", {{"color_data", {{0.0, 0.0, 0.0}}}}}});
    drain();
    CHECK(visible_dots("led_tab_1") == std::vector<int>{1});
}

TEST_CASE_METHOD(LedApplyColorFixture, "overlay: the Custom color picker goes with its overlay",
                 "[led][overlay][color_picker]") {
    add_native("neopixel strip_a", true, false);
    helix::PrinterState ps;
    {
        LedControlOverlayTestAccess access;
        access.activate("neopixel strip_a");
        lv_obj_t* host = lv_obj_create(test_screen());
        access.open_custom_color(lv_obj_create(host));
        REQUIRE(helix::ui::ColorPickerView::active() != nullptr);
        access.drop_root();
    }
    drain();
    // No picker outlives the overlay its callbacks act on.
    CHECK(helix::ui::ColorPickerView::active() == nullptr);
}

namespace {

/// The session's own overlay with a Custom color preview under way: the strip
/// shows the pick, and the effect the preview stopped is off. Returns the
/// original color at full brightness.
uint32_t start_session_preview(LedApplyColorFixture& fx) {
    fx.add_native("neopixel strip_a", true, false);
    fx.add_effect("led_effect fire", "neopixel strip_a", true);
    LedControlOverlayTestAccess::open_session_picker(
        "neopixel strip_a", lv_obj_create(lv_obj_create(fx.test_screen())));
    auto* picker = helix::ui::ColorPickerView::active();
    REQUIRE(picker != nullptr);
    const uint32_t original = picker->color();
    picker->pick_cell(3);
    drain();
    REQUIRE(fx.wire_mentions("EFFECT=fire STOP=1"));
    uint32_t base = 0;
    int pct = 0;
    double white = 0.0;
    fx.sent("neopixel strip_a").decompose(base, pct, white);
    REQUIRE_FALSE(within_rounding(base, original));
    fx.mock_client.clear_gcode_script_history();
    return original;
}

/// The light is its old self again: the strip holds the original color, and
/// the effect the preview stopped runs.
void check_preview_undone(const LedApplyColorFixture& fx, uint32_t original) {
    CHECK(fx.wire_mentions("SET_LED_EFFECT EFFECT=fire"));
    uint32_t base = 0;
    int pct = 0;
    double white = 0.0;
    fx.sent("neopixel strip_a").decompose(base, pct, white);
    CHECK(within_rounding(base, original));
}

} // namespace

// The session destroys its overlays with a shutdown and a printer switch
// (prestonbrown/helixscreen#2209). Neither is Cancel, a backdrop tap or ESC,
// so the picker's own paths never run.
TEST_CASE_METHOD(LedApplyColorFixture,
                 "overlay: a teardown with the Custom color picker open puts the original back",
                 "[led][overlay][color_picker][2209]") {
    helix::PrinterState ps;
    const uint32_t original = start_session_preview(*this);
    REQUIRE(helix::lazy_global_if_exists<helix::led::LedControlOverlay>() != nullptr);

    // How a printer switch ends its panels: every one destroyed, the overlay
    // roots freed.
    helix::ui::destroy_static_panels();
    drain();
    process_lvgl(1000);

    check_preview_undone(*this, original);
    CHECK(helix::ui::ColorPickerView::active() == nullptr);
    CHECK(helix::lazy_global_if_exists<helix::led::LedControlOverlay>() == nullptr);
}

TEST_CASE_METHOD(LedApplyColorFixture,
                 "overlay: the session undoes an open Custom color preview before the printer "
                 "disconnects",
                 "[led][overlay][color_picker][2209]") {
    helix::PrinterState ps;
    const uint32_t original = start_session_preview(*this);
    {
        // What the session asks of what it owns while the client can still send.
        SubjectInitializer subjects;
        subjects.before_disconnect();
    }
    drain();

    // Nothing of the overlay has run yet: the session's word alone undid it.
    check_preview_undone(*this, original);
    CHECK(helix::ui::ColorPickerView::active() == nullptr);

    helix::ui::destroy_static_panels();
    drain();
}

TEST_CASE_METHOD(LedApplyColorFixture,
                 "overlay: a close under the Custom color picker saves the light's own "
                 "look",
                 "[led][overlay][color_picker][2209]") {
    helix::PrinterState ps;
    const uint32_t original = start_session_preview(*this);

    // A close deactivates the overlay before anything destroys it, and that
    // is where it saves the look it shows.
    LedControlOverlayTestAccess::deactivate_overlay();
    drain();

    check_preview_undone(*this, original);
    CHECK(helix::ui::ColorPickerView::active() == nullptr);
    CHECK(within_rounding(LedController::instance().last_color(), original));
    CHECK(LedController::instance().last_brightness() == 100);

    helix::ui::destroy_static_panels();
    drain();
}

TEST_CASE_METHOD(LedApplyColorFixture,
                 "overlay: a printer switch's own order sends nothing under an open "
                 "preview",
                 "[led][overlay][color_picker][2209]") {
    helix::PrinterState ps;
    start_session_preview(*this);

    // A switch's teardown once the client is gone: every dialog swept without
    // a hook, then every panel destroyed. Nothing there can reach the printer.
    ModalStack::instance().clear();
    helix::ui::destroy_static_panels();
    drain();
    process_lvgl(1000);

    CHECK(mock_client.gcode_script_history().empty());
    CHECK(helix::lazy_global_if_exists<helix::led::LedControlOverlay>() == nullptr);
}
