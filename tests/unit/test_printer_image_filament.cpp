// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 356C LLC

#include "ui_button.h"
#include "ui_nav_manager.h"
#include "ui_overlay_printer_image_tagger.h"

#include "../helix_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/invalidation_count.h"
#include "../test_helpers/printer_image_regions_test_access.h"
#include "../test_helpers/process_async_timers.h"
#include "../test_helpers/scoped_geometry.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl_private.h"
#include "panel_widget_registry.h"
#include "printer_image_filament.h"
#include "printer_image_filament_palette.h"
#include "printer_image_regions.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "src/ui/panel_widgets/printer_image_widget.h"

#include <array>
#include <lvgl.h>

#include "../catch_amalgamated.hpp"

using helix::PrinterImageFilamentPalette;
using namespace helix;
using namespace helix::settings;

TEST_CASE_METHOD(HelixTestFixture, "slot snapshots map global indices and preserve unknown colors",
                 "[printer_image][filament_image]") {
    helix::AmsSystemInfo info;
    helix::AmsUnit unit;
    helix::SlotInfo slot;
    slot.global_index = 2;
    slot.status = helix::SlotStatus::AVAILABLE;
    unit.slots.push_back(slot);
    info.units.push_back(unit);
    CHECK(helix::printer_image_filament_palette(nullptr) == PrinterImageFilamentPalette{});
    CHECK(helix::printer_image_filament_palette(&info) == PrinterImageFilamentPalette{});

    SECTION("global index rather than vector order selects the mask lane") {
        info.units[0].slots[0].color_rgb = 0xff0000;
        const auto palette = helix::printer_image_filament_palette(&info);
        CHECK(palette[2].known);
        CHECK(palette[2].present);
        CHECK(palette[2].color == 0xff0000);
        CHECK_FALSE(palette[0].known);
    }
    SECTION("explicit material makes the default gray a known color") {
        info.units[0].slots[0].material = "PLA";
        CHECK(helix::printer_image_filament_palette(&info)[2].known);
    }
    SECTION("empty does not require filament metadata") {
        info.units[0].slots[0].status = helix::SlotStatus::EMPTY;
        const auto palette = helix::printer_image_filament_palette(&info);
        CHECK(palette[2].known);
        CHECK_FALSE(palette[2].present);
    }
    SECTION("absent units and unknown status do not reuse remembered colors") {
        info.units[0].slots[0].color_rgb = 0xff0000;
        info.units[0].absent = true;
        CHECK(helix::printer_image_filament_palette(&info) == PrinterImageFilamentPalette{});
        info.units[0].absent = false;
        info.units[0].slots[0].status = helix::SlotStatus::UNKNOWN;
        CHECK(helix::printer_image_filament_palette(&info) == PrinterImageFilamentPalette{});
    }
    SECTION("a second unit's slots reach the palette up to the label limit") {
        info.units[0].slots[0].color_rgb = 0xff0000;
        info.units[0].slots[0].global_index = 15;
        const auto palette = helix::printer_image_filament_palette(&info);
        CHECK(palette.size() == 16);
        CHECK(palette[15].color == 0xff0000);
    }
    SECTION("indices no mask can label cannot repaint a lane") {
        info.units[0].slots[0].color_rgb = 0xff0000;
        for (int index : {-1, 16, 100}) {
            info.units[0].slots[0].global_index = index;
            CHECK(helix::printer_image_filament_palette(&info) == PrinterImageFilamentPalette{});
        }
    }
}

TEST_CASE_METHOD(HelixTestFixture, "filament artwork follows physical lane order and emptiness",
                 "[printer_image][filament_image]") {
    PrinterImageFilamentPalette palette{{0x0acc38, true, true},
                                        {0x161616, true, true},
                                        {0xffffff, false, true},
                                        {0x0acc38, true, true}};
    std::vector<uint8_t> pixels(5 * 4, 255);
    const std::vector<uint8_t> mask{1, 255, 0, 255, 2, 255, 0, 255, 3, 255,
                                    0, 255, 4, 128, 0, 255, 0, 255, 0, 255};
    REQUIRE(helix::recolor_printer_image_filament(pixels, 5, 1, mask, 5, 1, palette));
    CHECK(std::vector<uint8_t>(pixels.begin(), pixels.begin() + 8) ==
          std::vector<uint8_t>{10, 204, 56, 255, 22, 22, 22, 255});
    CHECK(pixels[11] == 0); // Empty bottom-rear lane has no visible winding.
    CHECK(pixels[8] == 0);
    CHECK(pixels[9] == 0);
    CHECK(pixels[10] == 0);
    CHECK(std::vector<uint8_t>(pixels.begin() + 12, pixels.begin() + 16) ==
          std::vector<uint8_t>{5, 102, 28, 255});
    CHECK(std::vector<uint8_t>(pixels.begin() + 16, pixels.end()) ==
          std::vector<uint8_t>{255, 255, 255, 255}); // Hardware is untouched.
}

TEST_CASE_METHOD(HelixTestFixture, "unknown filament metadata preserves original pixels",
                 "[printer_image][filament_image]") {
    const std::vector<uint8_t> original{34, 56, 78, 91};
    auto pixels = original;
    const std::vector<uint8_t> mask{1, 255, 0, 255};
    REQUIRE(helix::recolor_printer_image_filament(pixels, 1, 1, mask, 1, 1, {}));
    CHECK(pixels == original);
    CHECK(helix::printer_image_filament_key({}).empty());
}

TEST_CASE_METHOD(HelixTestFixture, "malformed filament masks never partly repaint an image",
                 "[printer_image][filament_image]") {
    const std::vector<uint8_t> original{10, 20, 30, 40, 50, 60, 70, 80};
    auto pixels = original;
    PrinterImageFilamentPalette palette{};
    palette.set(0, {0xff0000, true, true});
    const std::vector<uint8_t> invalid{1, 255, 0, 255, 17, 255, 0, 255};
    CHECK_FALSE(helix::recolor_printer_image_filament(pixels, 2, 1, invalid, 2, 1, palette));
    CHECK(pixels == original);
    CHECK_FALSE(helix::recolor_printer_image_filament(pixels, 2, 1, {1, 255}, 2, 1, palette));
    CHECK(pixels == original);
    CHECK_FALSE(helix::recolor_printer_image_filament(pixels, -2, 1, invalid, 2, 1, palette));
}

TEST_CASE_METHOD(HelixTestFixture, "palettes that show the same art compare and key alike",
                 "[printer_image][filament_image]") {
    PrinterImageFilamentPalette four{};
    four.set(0, {0x00ff00, true, true});
    PrinterImageFilamentPalette grown = four;
    grown.set(9, {0xff0000, true, true});
    CHECK(grown != four);
    CHECK(helix::printer_image_filament_key(grown) != helix::printer_image_filament_key(four));
    grown.set(9, {});
    CHECK(grown == four);
    CHECK(grown.size() == 1);
    CHECK(helix::printer_image_filament_key(grown) == helix::printer_image_filament_key(four));
    CHECK_FALSE(grown.set(PrinterImageFilamentPalette::kMaxSlots, {0xff0000, true, true}));
    CHECK(grown == four);

    // Black filament and an empty slot differ; an empty slot has no color.
    PrinterImageFilamentPalette palette{};
    palette.set(2, {0, true, true});
    const auto loaded_black = helix::printer_image_filament_key(palette);
    palette.set(2, {0, false, true});
    const auto empty = helix::printer_image_filament_key(palette);
    CHECK(empty != loaded_black);
    palette.set(2, {0xff0000, false, true});
    CHECK(helix::printer_image_filament_key(palette) == empty);
    palette.set(2, {0xff0000, true, true});
    CHECK(helix::printer_image_filament_key(palette) != loaded_black);
}

namespace {

void settle() {
    for (int i = 0; i < 4; ++i) {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        process_async_timers();
    }
}

/// Areas over @p obj invalidated in two seconds of animation frames.
int redraws_over(lv_obj_t* obj) {
    helix::ui::UpdateQueue::instance().drain_until_empty();
    lv_refr_now(nullptr);
    helix::test::InvalidatedAreas invalidated(lv_obj_get_display(obj));
    for (int i = 0; i < 60; ++i) {
        lv_tick_inc(33);
        lv_anim_refr_now();
    }
    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    int over = 0;
    for (const lv_area_t& a : invalidated.areas) {
        lv_area_t common;
        if (lv_area_intersect(&common, &a, &coords))
            ++over;
    }
    return over;
}

} // namespace

// [slow]: renders the glow over many animation frames.
TEST_CASE_METHOD(LVGLUITestFixture, "callouts: a climbing bed's glow pulses while its panel shows",
                 "[printer_image][callouts][slow]") {
    ImageRegions r;
    r.src_w = 1601;
    r.src_h = 1204;
    r.nozzle = {0.513f, 0.279f};
    r.bed_left = {0.308f, 0.571f};
    r.bed_right = {0.611f, 0.573f};
    ScopedImageRegions regions({{"generic-corexy", r}});

    auto& display = DisplaySettingsManager::instance();
    const bool prev_animations = display.get_animations_enabled();
    display.set_animations_enabled(true);

    PrinterImageWidget widget("printer_image");
    auto* comp =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "panel_widget_printer_image", nullptr));
    REQUIRE(comp);
    widget.attach(comp, test_screen());
    lv_obj_update_layout(comp);
    widget.on_size_changed(4, 4, 160, 160);

    auto& temps = get_printer_state().temperature_state();
    // Warm enough to glow, still climbing.
    lv_subject_set_int(temps.get_bed_target_subject(), 800);
    lv_subject_set_int(temps.get_bed_temp_subject(), 600);
    settle();

    lv_obj_t* glow = lv_obj_find_by_name(comp, "callout_bed_glow");
    REQUIRE(glow);
    lv_anim_t* pulse = lv_anim_get(glow, nullptr);
    REQUIRE(pulse != nullptr);
    CHECK(pulse->start_value == 150);
    CHECK(pulse->end_value == LV_OPA_COVER);

    pulse->exec_cb(glow, 180);
    CHECK(lv_obj_get_style_image_opa(glow, LV_PART_MAIN) == 180);

    REQUIRE(redraws_over(glow) > 0);

    // An overlay covers the panel while the bed keeps climbing.
    widget.on_deactivate();
    lv_subject_set_int(temps.get_bed_temp_subject(), 610);
    settle();
    CHECK(redraws_over(glow) == 0);
    CHECK(lv_obj_get_style_image_opa(glow, LV_PART_MAIN) == LV_OPA_COVER);

    widget.on_activate();
    settle();
    CHECK(redraws_over(glow) > 0);

    lv_subject_set_int(temps.get_bed_target_subject(), 0);
    settle();
    CHECK(lv_anim_get(glow, nullptr) == nullptr);
    CHECK(lv_obj_get_style_image_opa(glow, LV_PART_MAIN) == LV_OPA_COVER);

    widget.detach();
    lv_obj_delete(comp);
    display.set_animations_enabled(prev_animations);
}

// The printer image tagger's Save: a labelled header action that shows
//        once every prompt is answered, inside the screen at 480x272 and
//        800x480, and whose tap stores the tags.

namespace {

struct ScreenSize {
    const char* what;
    int32_t w;
    int32_t h;
};

constexpr ScreenSize kSizes[] = {
    {"480x272", 480, 272},
    {"800x480", 800, 480},
};

constexpr const char* kKey = "custom:tagger-save-test";

bool shown(lv_obj_t* obj) {
    for (lv_obj_t* p = obj; p != nullptr; p = lv_obj_get_parent(p)) {
        if (lv_obj_is_hidden(p)) {
            return false;
        }
    }
    return true;
}

bool inside_screen(lv_obj_t* obj, const ScreenSize& s) {
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return a.x1 >= 0 && a.y1 >= 0 && a.x2 < s.w && a.y2 < s.h;
}

class TaggerSaveFixture : public LVGLUITestFixture {
  protected:
    TaggerSaveFixture() {
        for (auto& p : panels_) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels_.data());
    }

    ~TaggerSaveFixture() override {
        UITest::cleanup();
        StaticPanelRegistry::instance().destroy_all();
        settle();
    }

    void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }

    lv_obj_t* find(const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(lv_screen_active(), name);
        REQUIRE(obj != nullptr);
        return obj;
    }

    void open_tagger() {
        ImageTagTarget target;
        target.path = "A:assets/images/printers/tagger-save-test.png";
        target.key = kKey;
        target.natural_w = 300;
        target.natural_h = 150;
        REQUIRE(get_printer_image_tagger_overlay().show(lv_screen_active(), target));
        settle();
        lv_obj_update_layout(lv_screen_active());
        UITest::init(lv_screen_active());
    }

    /// Answers every prompt with a tap on the middle of the image.
    void tap_every_prompt() {
        lv_obj_t* img = find("tagger_image");
        lv_area_t a;
        lv_obj_get_coords(img, &a);
        for (int i = 0; i < ImageTagSession::kPromptCount; ++i) {
            REQUIRE(UITest::click_at((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2));
            settle();
        }
        lv_obj_update_layout(lv_screen_active());
    }

    std::array<lv_obj_t*, kUiPanelCount> panels_{};
};

} // namespace

TEST_CASE_METHOD(TaggerSaveFixture,
                 "Tagger Save is a labelled header action that shows once every prompt is "
                 "answered, and its tap stores the tags",
                 "[image_tagger][save_header]") {
    for (const ScreenSize& s : kSizes) {
        INFO(s.what);
        const ConfigDirGuard cfg("tagger_save");
        helix::test::ScopedGeometry screen(s.w, s.h);
        open_tagger();

        lv_obj_t* save = find("btn_tagger_save");
        CHECK_FALSE(shown(save));

        tap_every_prompt();
        REQUIRE(shown(save));
        CHECK(inside_screen(save, s));
        lv_obj_t* label = ui_button_get_label(save);
        REQUIRE(label != nullptr);
        CHECK(shown(label));
        // The header holds it: the bottom row no longer carries a Save.
        CHECK_FALSE(lv_obj_find_by_name(find("tagger_buttons"), "btn_tagger_save"));

        CHECK(lookup_user_image_regions(kKey, 300, 150) == nullptr);
        REQUIRE(UITest::click(save));
        settle();
        CHECK(lookup_user_image_regions(kKey, 300, 150) != nullptr);

        reset_user_image_regions(kKey);
        for (lv_obj_t* orphan : StaticPanelRegistry::instance().destroy_all()) {
            lv_obj_delete(orphan);
        }
        settle();
    }
}
