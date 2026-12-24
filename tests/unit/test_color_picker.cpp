// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_color_picker_page.h"
#include "ui_color_picker_view.h"
#include "ui_nav_manager.h"

#include "../../include/color_picker_model.h"
#include "../../include/color_recents.h"
#include "../helix_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/overlay_nav_scope.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "../test_helpers/scoped_geometry.h"
#include "../ui_test_utils.h"
#include "color_picker_model.h"
#include "color_recents.h"
#include "color_utils.h"
#include "config.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/src/misc/lv_area_private.h" // lv_area_is_in
#include "theme_manager.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ColorPalette;
using helix::ColorRecents;
using helix::HsvChannel;
using helix::ui::ColorPickerConfig;
using helix::ui::ColorPickerView;
using helix::ui::ColorStrip;

namespace {

void forget_recents() {
    auto& data = helix::ConfigTestAccess::data(*helix::Config::get_instance());
    if (data.is_object()) {
        data.erase("color_recents");
    }
}

int subject_int(const char* name) {
    return lv_subject_get_int(lv_xml_get_subject(nullptr, name));
}

std::string subject_string(const char* name) {
    return lv_subject_get_string(lv_xml_get_subject(nullptr, name));
}

lv_obj_t* named(lv_obj_t* root, const char* name) {
    return lv_obj_find_by_name(root, name);
}

struct PickerFixture : LVGLUITestFixture {
    PickerFixture() {
        forget_recents();
    }
    ColorPickerView view;
    std::vector<uint32_t> changes;

    void attach(uint32_t rgb, ColorPickerConfig cfg = {}) {
        view.attach(test_screen(), rgb, cfg);
        REQUIRE(view.root() != nullptr);
        view.on_change([this](uint32_t c) { changes.push_back(c); });
        lv_obj_update_layout(test_screen());
    }
};

} // namespace

TEST_CASE_METHOD(PickerFixture,
                 "ColorPickerView: its own widgets pick a cell, edit HSV and type a color",
                 "[color_picker]") {
    ColorPickerConfig cfg;
    cfg.tabs_in_body = true;
    attach(0x123456, cfg);
    auto click = [&](const char* name) {
        lv_obj_t* w = named(view.root(), name);
        INFO(name);
        REQUIRE(w != nullptr);
        lv_obj_send_event(w, LV_EVENT_CLICKED, nullptr);
    };
    CHECK(subject_int("color_picker_cell_selected") == -1);

    // A grid cell: the first row's second cell is palette entry 1.
    click("color_picker_cell_1");
    const uint32_t picked = helix::color_palette(ColorPalette::Filament)[1];
    CHECK(view.color() == picked);
    CHECK(changes == std::vector<uint32_t>{picked});
    CHECK(subject_int("color_picker_cell_selected") == 1);
    char hex[16];
    std::snprintf(hex, sizeof(hex), "#%06X", picked);
    CHECK(subject_string("color_picker_hex") == hex);

    // The Grid | Sliders switch, then a stepper.
    click("cp_tab_sliders");
    CHECK(subject_int("color_picker_tab") == 1);
    view.set_color(0xFF0000);
    lv_obj_send_event(named(view.root(), "cp_h_minus"), LV_EVENT_PRESSED, nullptr);
    CHECK(subject_int("color_picker_hue") == 358);
    CHECK(subject_string("color_picker_hue_text") == "358\xC2\xB0");

    // A drag writes the slider's bound subject; the view follows it.
    lv_subject_set_int(lv_xml_get_subject(nullptr, "color_picker_hue"), 240);
    view.slider_changed(HsvChannel::Hue);
    CHECK(view.color() == 0x0000FF);
    CHECK(changes.back() == 0x0000FF);

    // The hex keypad: open, six digits, OK.
    click("cp_hex_button");
    CHECK(subject_int("color_picker_keypad_open") == 1);
    for (int i = 0; i < 6; ++i) {
        click("cp_key_0");
    }
    click("cp_keypad_ok");
    CHECK(view.color() == 0x000000);
}

TEST_CASE_METHOD(PickerFixture, "ColorPickerView: a picker attached on top hands the subjects back",
                 "[color_picker]") {
    attach(0x123456);
    lv_obj_t* other_host = lv_obj_create(test_screen());
    {
        ColorPickerView top;
        ColorPickerConfig led;
        led.palette = ColorPalette::Led;
        top.attach(other_host, 0x00FF00, led);
        REQUIRE(ColorPickerView::active() == &top);
        CHECK(subject_string("color_picker_hex") == "#00FF00");
        top.detach();
    }
    // The first view shows its own state again and still publishes.
    CHECK(ColorPickerView::active() == &view);
    CHECK(subject_string("color_picker_hex") == "#123456");
    const lv_color_t cell0 =
        lv_subject_get_color(lv_xml_get_subject(nullptr, "color_picker_cell_0"));
    CHECK((lv_color_to_u32(cell0) & 0xFFFFFF) == helix::color_palette(ColorPalette::Filament)[0]);
    view.pick_cell(2);
    char hex[16];
    std::snprintf(hex, sizeof(hex), "#%06X", helix::color_palette(ColorPalette::Filament)[2]);
    CHECK(subject_string("color_picker_hex") == hex);
}

TEST_CASE_METHOD(PickerFixture, "ColorPickerView: the hex keypad applies six digits or nothing",
                 "[color_picker]") {
    attach(0x123456);
    view.open_keypad();
    CHECK(subject_int("color_picker_keypad_open") == 1);
    lv_obj_t* ok = named(view.root(), "cp_keypad_ok");
    REQUIRE(ok != nullptr);
    for (char c : std::string("1E244")) {
        view.keypad_key(c);
    }
    CHECK(lv_obj_has_state(ok, LV_STATE_DISABLED));
    view.keypad_ok(); // refused under six digits
    CHECK(view.keypad_open());
    CHECK(changes.empty());

    view.keypad_key('0');
    CHECK_FALSE(lv_obj_has_state(ok, LV_STATE_DISABLED));
    view.keypad_backspace();
    CHECK(lv_obj_has_state(ok, LV_STATE_DISABLED));
    view.keypad_key('1');
    view.keypad_ok();
    CHECK_FALSE(view.keypad_open());
    CHECK(subject_int("color_picker_keypad_open") == 0);
    CHECK(view.color() == 0x1E2441);
    CHECK(changes == std::vector<uint32_t>{0x1E2441});

    // Cancel leaves the color.
    view.open_keypad();
    for (char c : std::string("ABCDEF")) {
        view.keypad_key(c);
    }
    view.keypad_cancel();
    CHECK(view.color() == 0x1E2441);
    CHECK(changes == std::vector<uint32_t>{0x1E2441});
}

TEST_CASE_METHOD(PickerFixture, "ColorPickerView: the strip shows recents and picks from them",
                 "[color_picker]") {
    attach(0x123456);
    const auto seed = ColorRecents::seed(ColorRecents::Kind::Filament);
    CHECK(view.strip_colors() == seed);
    CHECK(subject_int("color_picker_chip_count") == static_cast<int>(seed.size()));
    CHECK_FALSE(subject_string("color_picker_strip_caption").empty());
    view.pick_chip(1);
    CHECK(view.color() == seed[1]);
    CHECK(subject_int("color_picker_chip_selected") == 1);
    // Browsing does not remember.
    CHECK(ColorRecents::list(ColorRecents::Kind::Filament) == seed);
}

TEST_CASE_METHOD(PickerFixture, "ColorPickerView: a narrow strip shows only whole recents",
                 "[color_picker]") {
    const auto seed = ColorRecents::seed(ColorRecents::Kind::Filament);
    lv_obj_t* host = lv_obj_create(test_screen());
    lv_obj_set_size(host, 320, 300);
    view.attach(host, 0x123456, {});
    REQUIRE(view.root() != nullptr);
    lv_obj_update_layout(test_screen());

    lv_obj_t* row = named(view.root(), "cp_strip_chips");
    REQUIRE(row != nullptr);
    const int shown = subject_int("color_picker_chip_count");
    REQUIRE(shown > 0);
    CHECK(shown < static_cast<int>(seed.size()));
    CHECK(view.strip_colors() == std::vector<uint32_t>(seed.begin(), seed.begin() + shown));
    lv_area_t row_box;
    lv_obj_get_content_coords(row, &row_box);
    for (uint32_t i = 0; i < lv_obj_get_child_count(row); ++i) {
        lv_area_t chip;
        lv_obj_get_coords(lv_obj_get_child(row, static_cast<int32_t>(i)), &chip);
        CHECK(chip.x2 <= row_box.x2);
    }
}

TEST_CASE_METHOD(PickerFixture, "ColorPickerView: a long press removes chips until Done",
                 "[color_picker]") {
    attach(0x123456);
    const auto seed = ColorRecents::seed(ColorRecents::Kind::Filament);
    view.hold_chip(0);
    CHECK(view.strip_editing());
    CHECK(subject_int("color_picker_strip_editing") == 1);
    view.pick_chip(0); // removes, does not pick
    CHECK(view.color() == 0x123456);
    CHECK(changes.empty());
    const auto now = ColorRecents::list(ColorRecents::Kind::Filament);
    CHECK(now == std::vector<uint32_t>(seed.begin() + 1, seed.end()));
    CHECK(view.strip_colors() == now);
    view.finish_strip_edit();
    CHECK_FALSE(view.strip_editing());
    view.pick_chip(0);
    CHECK(view.color() == seed[1]);
}

TEST_CASE_METHOD(PickerFixture,
                 "ColorPickerView: lane colors lead the strip, once each, and are not removable",
                 "[color_picker]") {
    const auto seed = ColorRecents::seed(ColorRecents::Kind::Filament);
    REQUIRE(seed.size() > 2);
    ColorPickerConfig cfg;
    // The second lane repeats the first, and the third is also a recent.
    cfg.lead_colors = [&] { return std::vector<uint32_t>{0xAA0001, 0xAA0001, seed[1]}; };
    attach(0x123456, cfg);
    const auto& strip = view.strip_colors();
    REQUIRE(strip.size() > 3);
    CHECK(strip[0] == 0xAA0001);
    CHECK(strip[1] == seed[1]);
    CHECK(strip[2] == seed[0]);
    CHECK(std::count(strip.begin(), strip.end(), seed[1]) == 1);

    view.hold_chip(0); // a lane color: no edit mode
    CHECK_FALSE(view.strip_editing());
    view.hold_chip(2); // a recent: edit mode, and removing it leaves the lanes
    CHECK(view.strip_editing());
    view.pick_chip(1);
    CHECK(ColorRecents::list(ColorRecents::Kind::Filament) == seed);
    view.pick_chip(2);
    const auto now = ColorRecents::list(ColorRecents::Kind::Filament);
    CHECK(std::count(now.begin(), now.end(), seed[0]) == 0);
    CHECK(std::count(now.begin(), now.end(), seed[1]) == 1);
}

// ColorPickerPanel (the LED control's picker)

namespace {

helix::ui::ColorPickerConfig led_config() {
    helix::ui::ColorPickerConfig cfg;
    cfg.palette = ColorPalette::Led;
    cfg.strip = ColorStrip::LedRecents;
    return cfg;
}

} // namespace

TEST_CASE_METHOD(PickerFixture, "LED picker: Confirm keeps the color and adds it to LED recents",
                 "[color_picker][led]") {
    helix::test::OverlayNavScope nav(test_screen());
    helix::ui::ColorPickerPanel modal;
    modal.set_config(led_config());
    modal.set_remember_on_confirm(true);
    uint32_t chosen = 0;
    modal.set_color_callback([&](uint32_t c, const std::string&) { chosen = c; });
    REQUIRE(modal.show_with_color(test_screen(), 0xFFA757));
    process_lvgl(500);
    const uint32_t picked = helix::color_palette(ColorPalette::Led)[24];
    const auto before = ColorRecents::list(ColorRecents::Kind::Led);
    REQUIRE(std::find(before.begin(), before.end(), picked) == before.end());
    modal.view().pick_cell(24);

    lv_obj_send_event(named(test_screen(), "btn_cpp_confirm"), LV_EVENT_CLICKED, nullptr);
    process_lvgl(500);
    CHECK_FALSE(modal.is_visible());
    CHECK(chosen == picked);
    CHECK(ColorRecents::list(ColorRecents::Kind::Led).front() == picked);
    // The filament list is another list.
    CHECK(ColorRecents::list(ColorRecents::Kind::Filament) ==
          ColorRecents::seed(ColorRecents::Kind::Filament));
}

TEST_CASE_METHOD(PickerFixture, "color picker panel: a double tap on Confirm leaves the host open",
                 "[color_picker][led]") {
    helix::test::OverlayNavScope nav(test_screen());
    lv_obj_t* host = lv_obj_create(test_screen());
    NavigationManager::instance().register_overlay_instance(host, nullptr);
    NavigationManager::instance().push_overlay(host);
    process_lvgl(500);
    helix::ui::ColorPickerPanel modal;
    modal.set_config(led_config());
    int confirmed = 0;
    modal.set_color_callback([&](uint32_t, const std::string&) { ++confirmed; });
    REQUIRE(modal.show_with_color(test_screen(), 0xFFA757));
    process_lvgl(500);

    lv_obj_t* confirm = named(test_screen(), "btn_cpp_confirm");
    lv_obj_send_event(confirm, LV_EVENT_CLICKED, nullptr);
    lv_obj_send_event(confirm, LV_EVENT_CLICKED, nullptr);
    process_lvgl(500);
    CHECK(confirmed == 1);
    CHECK(helix::nav::is_in_stack(host));
    CHECK(helix::nav::is_on_top(host));
}

TEST_CASE_METHOD(PickerFixture,
                 "color picker panel: Back puts a previewed color back and keeps nothing",
                 "[color_picker][led]") {
    helix::test::OverlayNavScope nav(test_screen());
    helix::ui::ColorPickerPanel modal;
    modal.set_config(led_config());
    modal.set_remember_on_confirm(true);
    std::vector<uint32_t> previews;
    int restored = 0;
    int dismissed = 0;
    bool chosen = false;
    modal.set_preview_callback([&](uint32_t c) { previews.push_back(c); });
    modal.set_restore_callback([&] { ++restored; });
    modal.set_dismiss_callback([&] { ++dismissed; });
    modal.set_color_callback([&](uint32_t, const std::string&) { chosen = true; });
    REQUIRE(modal.show_with_color(test_screen(), 0xFFA757));
    const uint32_t picked = helix::color_palette(ColorPalette::Led)[24];
    modal.view().pick_cell(24);
    REQUIRE(previews == std::vector<uint32_t>{picked});

    NavigationManager::instance().go_back();
    process_lvgl(500);
    CHECK_FALSE(modal.is_visible());
    CHECK(previews == std::vector<uint32_t>{picked, 0xFFA757});
    CHECK(restored == 1);
    CHECK(dismissed == 1);
    CHECK_FALSE(chosen);
    CHECK(ColorRecents::list(ColorRecents::Kind::Led) ==
          ColorRecents::seed(ColorRecents::Kind::Led));
}

TEST_CASE_METHOD(PickerFixture,
                 "ColorPickerView: translucency resets on attach and its name goes at teardown",
                 "[color_picker][translucent]") {
    attach(0xE8E8FF);
    view.set_translucent(true);
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "color_picker_translucent")) == 1);
    view.detach();

    attach(0x2266AA);
    CHECK_FALSE(view.translucent());
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "color_picker_translucent")) == 0);

    view.detach();
    REQUIRE(lv_xml_get_subject(nullptr, "color_picker_translucent") != nullptr);
    REQUIRE(StaticSubjectRegistry::instance().deinit_one("ColorPickerView"));
    CHECK(lv_xml_get_subject(nullptr, "color_picker_translucent") == nullptr);
    CHECK(lv_xml_get_subject(nullptr, "color_picker_hex") == nullptr);

    // The next picker registers it again.
    attach(0x2266AA);
    CHECK(lv_xml_get_subject(nullptr, "color_picker_translucent") != nullptr);
}

using helix::Hsv;

namespace {

using Kind = ColorRecents::Kind;

} // namespace

// HSV

TEST_CASE("HSV converts both ways for primaries and grays", "[color_picker]") {
    CHECK(helix::rgb_to_hsv(0xFF0000) == Hsv{0, 100, 100});
    CHECK(helix::rgb_to_hsv(0x00FF00) == Hsv{120, 100, 100});
    CHECK(helix::rgb_to_hsv(0x0000FF) == Hsv{240, 100, 100});
    CHECK(helix::rgb_to_hsv(0x808080) == Hsv{0, 0, 50});
    CHECK(helix::hsv_to_rgb({0, 100, 100}) == 0xFF0000);
    CHECK(helix::hsv_to_rgb({240, 100, 100}) == 0x0000FF);
    CHECK(helix::hsv_to_rgb({229, 0, 100}) == 0xFFFFFF);
    CHECK(helix::hsv_to_rgb({229, 53, 0}) == 0x000000);
}

// Recents

TEST_CASE_METHOD(HelixTestFixture, "Recents: a new color leads, and a repeat keeps its place",
                 "[color_picker]") {
    forget_recents();
    ColorRecents::remember(Kind::Filament, 0x112233);
    const auto l = ColorRecents::list(Kind::Filament);
    CHECK(l.front() == 0x112233);
    CHECK(l.size() == ColorRecents::seed(Kind::Filament).size() + 1);

    ColorRecents::remember(Kind::Filament, 0xFFFFFF); // in the seed, not at its front
    CHECK(ColorRecents::list(Kind::Filament) == l);

    // Several at once: only the ones the list lacks join it, in their order.
    ColorRecents::remember_all(Kind::Filament, {0x445566, 0x112233, 0x778899});
    std::vector<uint32_t> expected{0x445566, 0x778899};
    expected.insert(expected.end(), l.begin(), l.end());
    CHECK(ColorRecents::list(Kind::Filament) == expected);
}

TEST_CASE_METHOD(HelixTestFixture, "Recents: the cap drops the oldest", "[color_picker]") {
    forget_recents();
    for (uint32_t i = 1; i <= ColorRecents::kCap + 3; ++i) {
        ColorRecents::remember(Kind::Filament, i);
    }
    const auto l = ColorRecents::list(Kind::Filament);
    REQUIRE(l.size() == ColorRecents::kCap);
    CHECK(l.front() == ColorRecents::kCap + 3);
    CHECK(l.back() == 4);
}

extern "C" {}

TEST_CASE_METHOD(LVGLUITestFixture, "color picker page: the picker fits the screen at every size",
                 "[color_swatch][color_picker][layout][slow]") {
    auto& display = helix::DisplaySettingsManager::instance();
    const bool animations = display.get_animations_enabled();
    display.set_animations_enabled(false);
    struct Size {
        int32_t w, h;
    };
    for (const Size sz : {Size{480, 272}, Size{320, 480}, Size{800, 480}}) {
        for (const auto palette : {helix::ColorPalette::Filament, helix::ColorPalette::Led,
                                   helix::ColorPalette::Theme}) {
            CAPTURE(sz.w, sz.h, static_cast<int>(palette));
            helix::test::ScopedGeometry geometry(sz.w, sz.h);
            helix::test::OverlayNavScope nav(test_screen());
            helix::ui::ColorPickerPanel picker;
            helix::ui::ColorPickerConfig cfg;
            cfg.palette = palette;
            picker.set_config(cfg);
            REQUIRE(picker.show_with_color(test_screen(), 0x808080));
            process_lvgl(400);
            lv_obj_t* page = helix::ui::get_color_picker_page().get_root();
            REQUIRE(page != nullptr);
            lv_obj_update_layout(page);

            lv_area_t card;
            lv_obj_get_coords(page, &card);
            const lv_area_t screen{0, 0, sz.w - 1, sz.h - 1};
            CAPTURE(card.x1, card.y1, card.x2, card.y2);
            CHECK(lv_area_is_in(&card, &screen, 0));

            // Every grid cell and the strip lie inside the page, and a cell is
            // tall enough to hit.
            lv_obj_t* grid_tab = lv_obj_find_by_name(page, "cp_grid_tab");
            lv_obj_t* strip = lv_obj_find_by_name(page, "cp_strip");
            REQUIRE(grid_tab != nullptr);
            REQUIRE(strip != nullptr);
            lv_area_t g;
            lv_area_t st;
            lv_obj_get_coords(grid_tab, &g);
            lv_obj_get_coords(strip, &st);
            CAPTURE(g.x1, g.y1, g.x2, g.y2, st.y2);
            CHECK(lv_area_is_in(&g, &card, 0));
            CHECK(lv_area_is_in(&st, &card, 0));
            const int rows = static_cast<int>(helix::color_palette(palette).size()) /
                             helix::color_palette_columns(palette);
            CHECK(lv_area_get_height(&g) / rows >= 20);
            picker.hide();
            process_lvgl(400);
        }
    }
    display.set_animations_enabled(animations);
}

// Unit tests for color_utils parsing and naming functions

// describe_color Tests

TEST_CASE("describe_color names the neutral range", "[color][describe]") {
    const std::pair<uint32_t, const char*> rows[] = {
        {0x000000, "Deep Black"}, {0x0A0A0A, "Deep Black"}, {0x02061A, "Black"},
        {0x0B0D14, "Black"},      {0x111111, "Black"},      {0x1A1A1A, "Black"},
        {0x1E1E2E, "Black"},      {0x282828, "Black"},      {0x4A4A4A, "Deep Gray"},
        {0xE8E8E8, "Pale Gray"},  {0xF5F5F5, "White"},      {0xFFFFFF, "White"},
    };
    for (const auto& [rgb, name] : rows) {
        INFO(std::hex << rgb);
        CHECK(helix::describe_color(rgb) == name);
    }
    CHECK(helix::describe_color(0x808080).find("Gray") != std::string::npos);
    // A saturated dark color keeps its hue.
    CHECK(helix::describe_color(0x1A237E).find("Blue") != std::string::npos);
}

TEST_CASE("is_derived_color_name: describe_color's own names", "[color][describe]") {
    for (const char* name :
         {"Black", "Deep Black", "White", "Gray", "Dark Gray", "Pale Gray", "Red", "Vibrant Red",
          "Deep Muted Teal", "Light Soft Blue", "Medium Grayish Lime", "Pale Pink"}) {
        INFO(name);
        CHECK(helix::is_derived_color_name(name));
    }
    for (const char* name :
         {"Galaxy Black", "Navy", "Warm Grey", "", "Red Dark", "Gray Gray", "Dark", "Vibrant",
          "Dark  Gray", " Black", "black", "Vibrant Gray", "Dark Black"}) {
        INFO('"' << name << '"');
        CHECK_FALSE(helix::is_derived_color_name(name));
    }
}

TEST_CASE("is_derived_color_name accepts every name describe_color gives", "[color][describe]") {
    helix::test::SampleChecks samples;
    for (uint32_t r = 0; r <= 0xFF; r += 0x11)
        for (uint32_t g = 0; g <= 0xFF; g += 0x11)
            for (uint32_t b = 0; b <= 0xFF; b += 0x11) {
                const std::string name = helix::describe_color((r << 16) | (g << 8) | b);
                INFO(name);
                SAMPLE_REQUIRE(samples, helix::is_derived_color_name(name), name);
            }
    samples.done(16 * 16 * 16);
}
