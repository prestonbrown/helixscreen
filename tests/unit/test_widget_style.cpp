// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_utils.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/scoped_shared_resource.h"
#include "../test_helpers/unique_temp_dir.h"
#include "../ui_test_utils.h"
#include "../wait_finish_spy.h"
#include "backdrop_blur.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "settings_manager.h"
#include "theme_loader.h"
#include "theme_manager.h"
#include "ui/animated_value.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

// A theme's button_style: how accent buttons are filled and lettered, the
// readable-accent rule behind their labels, and the dialog confirm that stays solid.

namespace {

uint32_t rgb(lv_color_t c) {
    return lv_color_to_u32(c) & 0xFFFFFF;
}

/// Shows the active palette under @p style for the life of the guard.
class ScopedButtonStyle {
  public:
    explicit ScopedButtonStyle(helix::ButtonStyle style) {
        ThemePalette p = ThemeManager::instance().current_palette();
        p.button_style = style;
        ThemeManager::instance().preview_palette(p);
    }
    ~ScopedButtonStyle() {
        ThemeManager::instance().cancel_preview();
    }
    ScopedButtonStyle(const ScopedButtonStyle&) = delete;
    ScopedButtonStyle& operator=(const ScopedButtonStyle&) = delete;
};

ThemePalette palette_of(const helix::ModePalette& mp, bool dark, helix::ButtonStyle style) {
    auto c = [](const std::string& hex) { return theme_manager_parse_hex_color(hex.c_str()); };
    ThemePalette p;
    p.screen_bg = c(mp.screen_bg);
    p.overlay_bg = c(mp.overlay_bg);
    p.card_bg = c(mp.card_bg);
    p.elevated_bg = c(mp.elevated_bg);
    p.border = c(mp.border);
    p.text = c(mp.text);
    p.text_muted = c(mp.text_muted);
    p.text_subtle = c(mp.text_subtle);
    p.primary = c(mp.primary);
    p.secondary = c(mp.secondary);
    p.tertiary = c(mp.tertiary);
    p.info = c(mp.info);
    p.success = c(mp.success);
    p.warning = c(mp.warning);
    p.danger = c(mp.danger);
    p.focus = c(mp.focus);
    p.dark = dark;
    p.button_style = style;
    return p;
}

} // namespace

// button_look across the shipped themes

// Every shipped theme, every mode it has, every non-solid style: an accent
// button's label reads at 4.5:1 on its fill (the card behind an outline).
TEST_CASE("every shipped theme letters its accent buttons at 4.5:1 in every button style",
          "[theme][button_style]") {
    const auto dir = std::filesystem::path(helix::get_default_themes_directory());
    REQUIRE(std::filesystem::is_directory(dir));
    int checked = 0;
    for (const auto& file : std::filesystem::directory_iterator(dir)) {
        if (file.path().extension() != ".json") {
            continue;
        }
        const helix::ThemeData theme = helix::load_theme_from_file(file.path().string());
        for (const bool dark : {true, false}) {
            const helix::ModePalette& mp = dark ? theme.dark : theme.light;
            if (!mp.is_valid()) {
                continue;
            }
            for (const auto style : {helix::ButtonStyle::Tonal, helix::ButtonStyle::Tinted,
                                     helix::ButtonStyle::Outline}) {
                const ThemePalette p = palette_of(mp, dark, style);
                for (const lv_color_t accent :
                     {p.primary, p.tertiary, p.danger, p.success, p.warning}) {
                    const helix::ButtonLook look = helix::button_look(p, accent, false);
                    REQUIRE(look.text.has_value());
                    const lv_color_t behind =
                        look.fill_opa == LV_OPA_TRANSP ? p.card_bg : look.fill;
                    CAPTURE(file.path().filename().string(), dark, static_cast<int>(style),
                            rgb(accent), rgb(*look.text), rgb(behind));
                    CHECK(wcag::contrast(*look.text, behind) >= 4.5);
                    ++checked;
                }
            }
        }
    }
    CHECK(checked > 0);
}

// ui_button and the dialog confirm

TEST_CASE_METHOD(LVGLUITestFixture, "the navbar e-stop stays solid danger in every button style",
                 "[ui_button][button_style][estop]") {
    for (const auto style :
         {helix::ButtonStyle::Tonal, helix::ButtonStyle::Tinted, helix::ButtonStyle::Outline}) {
        ScopedButtonStyle scoped(style);
        auto* estop = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "navbar_estop", nullptr));
        REQUIRE(estop != nullptr);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        INFO(helix::button_style_keyword(style));
        CHECK(rgb(lv_obj_get_style_bg_color(estop, LV_PART_MAIN)) ==
              rgb(theme_manager_get_color("danger")));
        CHECK(lv_obj_get_style_bg_opa(estop, LV_PART_MAIN) == LV_OPA_COVER);
        lv_obj_delete(estop);
    }
}

// Appearance pin for the single-icon action tiles.
//
// These seven tiles are near-identical copies of one layout, and collapsing
// them onto a shared component must not move what any of them draws. This
// records the glyph face and the label's presence per tile so a migration that
// changes one shows up as a diff rather than as a screenshot nobody took.

using namespace helix;

namespace {

/// The glyph inside a tile, whatever the wrapper is called. Named lookup only:
/// child indices move when a layout changes, which is exactly what this test
/// is watching for.
lv_obj_t* find_icon(lv_obj_t* root) {
    if (!root) {
        return nullptr;
    }
    uint32_t n = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < n; ++i) {
        lv_obj_t* child = lv_obj_get_child(root, i);
        // An icon is a label whose face is one of the MDI icon faces.
        if (lv_obj_check_type(child, &lv_label_class) &&
            helix::ui::is_icon_font(lv_obj_get_style_text_font(child, LV_PART_MAIN))) {
            return child;
        }
        if (lv_obj_t* found = find_icon(child)) {
            return found;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("a tap on a home tile reaches the widget that owns it", "[action_tile][1142]") {
    // The tap is the XML event_cb on the tile's button; the callback finds its
    // widget through the tile root, not a C++-attached user_data. A callback that
    // cannot find its widget is a silent no-op, so each tap must open something.
    // The network tile reaches get_wifi_manager(), whose backend is chosen once for the
    // process. Off test mode that is the host's real backend, whose init worker is never
    // joined because the singleton is never destroyed: pin the mock before the fixture.
    ScopedRuntimeConfig scoped_config;
    get_runtime_config()->test_mode = true;
    get_runtime_config()->use_real_wifi = false;
    LVGLUITestFixture fixture;
    PanelWidgetManager::instance().init_widget_subjects();
    helix::ui::destroy_static_panels();
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(fixture.test_screen());
    }
    NavigationManager::instance().set_panels(panels.data());
    REQUIRE(fixture.api() != nullptr); // the shutdown tile asks it what to offer
    helix_test::ScopedSharedResource<IMoonrakerAPI> api(
        std::shared_ptr<IMoonrakerAPI>(fixture.api(), [](IMoonrakerAPI*) {}));

    const std::vector<std::pair<std::string, std::string>> kButtons = {
        {"motion", "motion_button"},
        {"macros", "macros_button"},
        {"led_controls", "led_controls_button"},
        {"shutdown", "shutdown_button"},
        {"temperature", "temp_btn"},
        {"network", "network_btn"},
        {"active_spool", "spoolman_btn"},
    };

    for (const auto& [id, button] : kButtons) {
        INFO("tile " << id);
        const auto* def = find_widget_def(id);
        REQUIRE(def != nullptr);
        RegistryWidgetHarness harness(fixture.test_screen(), *def);
        REQUIRE(harness.created());
        lv_obj_t* btn = harness.child(button.c_str());
        REQUIRE(btn != nullptr);
        REQUIRE_FALSE(NavigationManager::instance().has_open_overlays());
        REQUIRE(ModalStack::instance().empty());

        LogCapture log(64);
        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(
            (NavigationManager::instance().has_open_overlays() || !ModalStack::instance().empty()));
        CHECK(log.count_containing("duplicate push") == 0); // one tap, one handler

        if (lv_obj_t* top = Modal::get_top()) {
            Modal::hide(top);
        }
        while (NavigationManager::instance().has_open_overlays()) {
            NavigationManager::instance().go_back();
            helix::ui::UpdateQueue::instance().drain_until_empty();
        }
    }
    NavigationManager::instance().shutdown();
    helix::ui::destroy_static_panels();
}

TEST_CASE("Theme JSON reads border_radius_size, migrating an old border_radius to the nearest",
          "[theme]") {
    struct Row {
        const char* field;
        int size_index;
    };
    const Row row = GENERATE(Row{R"("border_radius": 0)", 0}, Row{R"("border_radius": 12)", 3},
                             Row{R"("border_radius": 40)", 7}, // the old maximum reads as "Full"
                             Row{R"("border_radius": 9)", 2}, Row{R"("border_radius": 3)", 1},
                             Row{R"("border_radius": 14)", 3}, // a tie takes the first, "Soft"
                             Row{R"("border_radius": 1)", 0}, Row{R"("border_radius": 2)", 0},
                             Row{R"("border_radius_size": 5)", 5});
    INFO(row.field);
    const std::string json = std::string(R"({
        "name": "Test Theme",
        "dark": {
            "screen_bg": "#2e3440", "overlay_bg": "#3b4252", "card_bg": "#434c5e",
            "elevated_bg": "#4c566a", "border": "#4c566a", "text": "#eceff4",
            "text_muted": "#d8dee9", "text_subtle": "#a5b1c2", "primary": "#88c0d0",
            "secondary": "#81a1c1", "tertiary": "#5e81ac", "info": "#88c0d0",
            "success": "#a3be8c", "warning": "#ebcb8b", "danger": "#bf616a",
            "focus": "#8fbcbb"
        },
        )") + row.field + "}";
    CHECK(helix::parse_theme_json(json, "test.json").properties.border_radius_size ==
          row.size_index);
}

TEST_CASE("Theme JSON save: every key of a shipped theme survives a load and a save", "[theme]") {
    helix::test::ScopedTempDir dir("test_theme_save");
    const std::string themes = helix::get_default_themes_directory();
    for (const char* name : {"/blueprint.json", "/hazard.json"}) {
        const auto file = nlohmann::json::parse(std::ifstream(themes + name));
        const std::string tmp = dir.file("theme.json");
        REQUIRE(helix::save_theme_to_file(helix::load_theme_from_file(themes + name), tmp));
        auto saved = nlohmann::json::parse(std::ifstream(tmp));
        saved.merge_patch(file); // changes nothing where every key was kept
        CHECK(saved == nlohmann::json::parse(std::ifstream(tmp)));
    }
}

using namespace helix::ui;

class AnimatedValueTestFixture : public LVGLTestFixture {
  public:
    AnimatedValueTestFixture() : LVGLTestFixture() {
        SettingsManager::instance().init_subjects();
        DisplaySettingsManager::instance().set_animations_enabled(true);
    }
};

TEST_CASE_METHOD(AnimatedValueTestFixture,
                 "AnimatedValue: binds, animates past the threshold, rebinds and unbinds",
                 "[animated_value]") {
    helix::Subject first, second;
    first.init_int(100);
    second.init_int(20);
    int value = -1;
    int calls = 0;
    AnimatedValue<int> animated;
    animated.bind(&first, [&](int v) { value = v, ++calls; },
                  {.duration_ms = 100, .threshold = 10});
    CHECK(value == 100);
    CHECK(animated.display_value() == 100);
    CHECK(animated.target_value() == 100);
    CHECK(animated.is_bound());

    calls = 0;
    lv_subject_set_int(&first, 105); // under the threshold: silent
    CHECK_FALSE(animated.is_animating());
    CHECK(calls == 0);
    CHECK(animated.target_value() == 105);

    lv_subject_set_int(&first, 115); // at the threshold
    CHECK(animated.is_animating());
    CHECK(animated.target_value() == 115);
    CHECK(animated.display_value() >= 100);
    CHECK(animated.display_value() <= 115);

    lv_subject_set_int(&first, 200); // retarget mid-animation
    CHECK(animated.is_animating());
    CHECK(animated.target_value() == 200);

    animated.bind(&second, [&](int v) { value = v * 2, ++calls; });
    CHECK(value == 40);
    lv_subject_set_int(&second, 50);
    CHECK(animated.target_value() == 50);
    CHECK(animated.is_animating());

    animated.unbind();
    CHECK_FALSE(animated.is_bound());
    calls = 0;
    lv_subject_set_int(&second, 90);
    CHECK(calls == 0);
}

// Animations Disabled Tests

TEST_CASE_METHOD(AnimatedValueTestFixture, "AnimatedValue: instant update when animations disabled",
                 "[animated_value]") {
    helix::Subject subject;
    subject.init_int(0);

    // Disable animations
    DisplaySettingsManager::instance().set_animations_enabled(false);

    int received_value = -1;
    AnimatedValue<int> animated;

    animated.bind(&subject, [&](int v) { received_value = v; }, {.duration_ms = 500});

    // Set new value - should be instant (no animation)
    lv_subject_set_int(&subject, 100);

    // No animation should be running - value should be set instantly
    REQUIRE(!animated.is_animating());
    REQUIRE(animated.display_value() == 100);
    REQUIRE(received_value == 100);

    // Re-enable animations for other tests
    DisplaySettingsManager::instance().set_animations_enabled(true);

    animated.unbind();
}

// RAII Cleanup Tests

// An animation with start == end stays in LVGL's global list past its AnimatedValue's
// lifetime (a moved-from var cannot delete it) and crashes a later timer run.
TEST_CASE_METHOD(AnimatedValueTestFixture,
                 "AnimatedValue: registers no animation when the value does not change",
                 "[animated_value]") {
    helix::Subject subject;
    subject.init_int(50);
    const uint16_t anims_before = lv_anim_count_running();

    // bind() is notified at once with the value it just took.
    for (int threshold : {0, 1}) {
        CAPTURE(threshold);
        AnimatedValue<int> animated;
        animated.bind(&subject, [](int) {}, {.threshold = threshold});
        CHECK_FALSE(animated.is_animating());
        lv_subject_set_int(&subject, 50);
        CHECK_FALSE(animated.is_animating());
        CHECK(lv_anim_count_running() == anims_before);
        animated.unbind();
    }

    AnimatedValue<int> animated;
    animated.bind(&subject, [](int) {}, {.threshold = 0});
    lv_subject_set_int(&subject, 200); // a real change still animates
    CHECK(animated.is_animating());
    animated.unbind();
}

using namespace helix::ui::detail;

// Teardown drain (#1673)

TEST_CASE_METHOD(LVGLTestFixture, "backdrop image delete drains the draw units before freeing",
                 "[backdrop_blur][drawbuf][1673]") {
    // The blurred backdrop is a live image source until the modal
    // teardown deletes its widget. The free must go through
    // helix::safe_draw_buf_destroy() so no in-flight blend on the render
    // thread reads the buffer after it is gone - the same failure shape as
    // the K1 crash, where a blend source was munmap'd mid-draw.
    reset_circuit_breaker();

    lv_obj_t* parent = lv_obj_create(lv_screen_active());
    lv_obj_t* img = helix::ui::create_blurred_backdrop(parent, 180);
    REQUIRE(img != nullptr);

    WaitForFinishSpy spy;
    lv_obj_delete(img);

    CHECK(spy.waits() >= 1);
}
