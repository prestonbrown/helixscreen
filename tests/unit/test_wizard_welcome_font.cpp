// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_wizard_welcome_font.cpp
 * @brief The cycling Welcome header's glyphs, and the language rows under it.
 */

#include "ui_breakpoint.h"
#include "ui_wizard.h"
#include "ui_wizard_language_chooser.h"

#include "../lvgl_ui_test_fixture.h"
#include "system_settings_manager.h"

#include <lvgl/lvgl.h>

#include "../catch_amalgamated.hpp"

namespace {

/// The wizard's cycling strings, by their widest codepoints: 欢 (welcome) and
/// よ (kana). Latin/Cyrillic coverage is every face's base range.
bool face_draws_welcome_glyphs(const lv_font_t* font) {
    lv_font_glyph_dsc_t dsc{};
    return lv_font_get_glyph_dsc(font, &dsc, 0x6B22, 0) && // 欢
           lv_font_get_glyph_dsc(font, &dsc, 0x3088, 0);   // よ
}

} // namespace

TEST_CASE("Every welcome header face can draw the cycling strings", "[wizard][1599][1609][font]") {
    for (int tier = to_int(UiBreakpoint::Micro); tier <= to_int(UiBreakpoint::XXLarge); ++tier) {
        CAPTURE(tier);
        CHECK(face_draws_welcome_glyphs(
            helix::wizard_welcome_header_font(static_cast<UiBreakpoint>(tier))));
    }
}

// Needs the ui_xml/ component tree readable from disk: run from the repo root.

class WizardLanguageUIFixture : public LVGLUITestFixture {
  public:
    WizardLanguageUIFixture() {
        wizard_ = ui_wizard_create(test_screen());
        if (!wizard_) {
            return;
        }
        force_language_chooser_step(true);
        ui_wizard_navigate_to_step(helix::wizard::StepId::Language);
        lv_obj_t* header = lv_obj_find_by_name(wizard_, "welcome_header");
        ready_ = (header != nullptr);
        // Halt the crossfade cycle so the font is asserted on a settled label.
        get_wizard_language_chooser_step()->stop_cycle_timer();
    }

    ~WizardLanguageUIFixture() override {
        get_wizard_language_chooser_step()->cleanup();
        wizard_ = nullptr;
    }

    void require_ready() {
        if (!ready_) {
            SKIP("XML infrastructure not available (ui_integration test)");
        }
    }

    lv_obj_t* wizard_ = nullptr;
    bool ready_ = false;
};

TEST_CASE_METHOD(WizardLanguageUIFixture, "Each language row picks its language and shows a flag",
                 "[wizard][ui]") {
    require_ready();

    const std::pair<const char*, const char*> rows[] = {
        {"lang_item_en_gb", "en-GB"}, {"lang_item_de", "de"}, {"lang_item_fr", "fr"},
        {"lang_item_es", "es"},       {"lang_item_ru", "ru"}, {"lang_item_pt", "pt"},
        {"lang_item_it", "it"},       {"lang_item_en", "en"},
    };
    lv_obj_t* previous = nullptr;
    for (const auto& [name, code] : rows) {
        CAPTURE(name);
        lv_obj_t* row = lv_obj_find_by_name(wizard_, name);
        REQUIRE(row != nullptr);
        CHECK(lv_image_get_src(lv_obj_get_child(row, 0)) != nullptr);
        lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
        CHECK(helix::SystemSettingsManager::instance().get_language() == code);
        // The chosen row alone is lit.
        CHECK(lv_obj_get_style_bg_opa(row, LV_PART_MAIN) > LV_OPA_TRANSP);
        if (previous) {
            CHECK(lv_obj_get_style_bg_opa(previous, LV_PART_MAIN) == LV_OPA_TRANSP);
        }
        previous = row;
    }
}
