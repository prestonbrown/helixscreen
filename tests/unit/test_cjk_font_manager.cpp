// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_fonts.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "cjk_filename_glyphs.h"
#include "cjk_font_manager.h"
#include "core/gcode_filename.h"
#include "core/update_queue.h"
#include "theme_manager.h"

#include <algorithm>
#include <filesystem>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix::system;

class CjkFontManagerFixture : public LVGLTestFixture {
  public:
    CjkFontManagerFixture() : LVGLTestFixture() {}

    ~CjkFontManagerFixture() override {
        CjkFontManager::instance().shutdown();
    }
};

// A zh/ja label resolves through the .bin fallback of a compiled font, and a glyph missing from
// the bake is the tofu the user sees: 汚 (ja), 污 and 脏 (zh). The bake
// (scripts/regen_text_fonts.sh) and the face table (include/cjk_font_faces.inc) are two
// hand-maintained lists that must name the same faces.
TEST_CASE_METHOD(CjkFontManagerFixture,
                 "CjkFontManager: every baked CJK face loads and resolves its glyphs",
                 "[cjk_font][1620]") {
    size_t bin_count = 0;
    for (const auto& entry : std::filesystem::directory_iterator("assets/fonts/cjk")) {
        if (entry.is_regular_file() && entry.path().extension() == ".bin") {
            ++bin_count;
        }
    }
    REQUIRE(bin_count > 0);

    CjkFontManager::instance().on_language_changed("zh");
    REQUIRE(CjkFontManager::instance().is_loaded());
    CHECK(CjkFontManager::instance().loaded_font_count() == bin_count);

    for (uint32_t codepoint : {0x6c5a, 0x6c61, 0x810f}) {
        lv_font_glyph_dsc_t dsc;
        CHECK(lv_font_get_glyph_dsc(&noto_sans_14, &dsc, codepoint, 0));
    }
}

// [slow]: loads and unloads real CJK font files.
TEST_CASE_METHOD(CjkFontManagerFixture,
                 "CjkFontManager: full lifecycle — load, switch, unload, shutdown",
                 "[cjk_font][integration][slow]") {
    auto& mgr = CjkFontManager::instance();

    mgr.on_language_changed("en");
    REQUIRE_FALSE(mgr.is_loaded());

    // A regional code loads like its language, and switching among CJK stays loaded.
    mgr.on_language_changed("ja-JP");
    REQUIRE(mgr.is_loaded());
    mgr.on_language_changed("zh");
    REQUIRE(mgr.is_loaded());
    REQUIRE(noto_sans_14.fallback != nullptr);

    mgr.on_language_changed("fr");
    REQUIRE_FALSE(mgr.is_loaded());
    REQUIRE(noto_sans_14.fallback == nullptr);

    mgr.on_language_changed("zh");
    REQUIRE(mgr.is_loaded());

    mgr.shutdown();
    REQUIRE_FALSE(mgr.is_loaded());
    mgr.shutdown(); // twice is safe
    REQUIRE_FALSE(mgr.is_loaded());
}

// 猫 is in the filename bins and not in the translation set, so only the
// filename glyphs can draw it; 测 is in the translation bins only.
constexpr uint32_t kFilenameOnlyGlyph = 0x732b;
constexpr uint32_t kTranslationGlyph = 0x6d4b;

class CjkFilenameFixture : public LVGLUITestFixture {
  public:
    ~CjkFilenameFixture() override {
        helix::gcode::set_displayed_filename_hook(nullptr);
        CjkFontManager::instance().shutdown();
    }

    static bool filename_fonts_draw(uint32_t codepoint) {
        for (const char* token : {"font_body", "font_small", "font_xs"}) {
            lv_font_glyph_dsc_t dsc;
            if (!lv_font_get_glyph_dsc(theme_manager_get_font(token), &dsc, codepoint, 0))
                return false;
        }
        return true;
    }
};

TEST_CASE_METHOD(CjkFilenameFixture,
                 "CjkFontManager: a CJK filename loads filename glyphs, an ASCII one does not",
                 "[cjk_font][cjk_filename]") {
    auto& mgr = CjkFontManager::instance();
    helix::init_cjk_fonts("en");

    helix::gcode::get_display_filename("models/benchy_v2.gcode");
    REQUIRE(mgr.filename_glyph_sizes().empty());
    REQUIRE_FALSE(filename_fonts_draw(kFilenameOnlyGlyph));

    helix::gcode::get_display_filename("models/猫测试.gcode");
    CHECK_FALSE(mgr.filename_glyph_sizes().empty());
    CHECK_FALSE(mgr.is_loaded());
    CHECK(filename_fonts_draw(kFilenameOnlyGlyph));
    CHECK(filename_fonts_draw(kTranslationGlyph));
}

TEST_CASE_METHOD(CjkFilenameFixture,
                 "CjkFontManager: each CJK filename formatted off the main thread queues a load",
                 "[cjk_font][cjk_filename]") {
    auto& mgr = CjkFontManager::instance();
    helix::init_cjk_fonts("en");
    const auto format_off_main = [] {
        std::thread([] { helix::gcode::get_display_filename("猫.gcode"); }).join();
        helix::ui::UpdateQueue::instance().drain();
    };
    format_off_main();
    REQUIRE_FALSE(mgr.filename_glyph_sizes().empty());

    mgr.shutdown();
    helix::init_cjk_fonts("en");
    REQUIRE(mgr.filename_glyph_sizes().empty());
    format_off_main();
    CHECK_FALSE(mgr.filename_glyph_sizes().empty());
}

// 뵙: a KS X 1001 syllable in no translation and no compiled face. 벤 is in the
// Korean translation, so its bin draws it.
constexpr uint32_t kHangulGlyph = 0xBD59;
constexpr uint32_t kKoreanUiGlyph = 0xBCA4;

static bool draws(const lv_font_t* face, uint32_t codepoint) {
    lv_font_glyph_dsc_t dsc;
    return lv_font_get_glyph_dsc(face, &dsc, codepoint, 0) && !dsc.is_placeholder;
}

TEST_CASE_METHOD(CjkFilenameFixture,
                 "CjkFontManager: a Hangul name loads Hangul, Chinese and Latin ones do not",
                 "[cjk_font][hangul]") {
    auto& mgr = CjkFontManager::instance();
    helix::init_cjk_fonts("en");
    const int line_height = noto_sans_8.line_height;
    const int base_line = noto_sans_8.base_line;

    helix::gcode::get_display_filename("猫测试.gcode");
    CHECK(draws(&noto_sans_8, 'a'));
    CHECK_FALSE(draws(&noto_sans_8, 0x9F98));  // 龘, in no bin
    CHECK_FALSE(draws(&noto_sans_8, 0x1F600)); // emoji
    CHECK(mgr.hangul_glyph_sizes().empty());

    // 8px has no bin of its own and takes the nearest one.
    lv_font_glyph_dsc_t dsc;
    REQUIRE(lv_font_get_glyph_dsc(&noto_sans_8, &dsc, kHangulGlyph, 0));
    CHECK(mgr.hangul_glyph_sizes() == std::vector<int>{8});
    lv_draw_buf_t* buf = lv_draw_buf_create(32, 32, LV_COLOR_FORMAT_A8, 0);
    CHECK(lv_font_get_glyph_bitmap(&dsc, buf) != nullptr);
    lv_font_glyph_release_draw_data(&dsc);
    lv_draw_buf_destroy(buf);
    CHECK(noto_sans_8.line_height == line_height);
    CHECK(noto_sans_8.base_line == base_line);

    // Behind the filename glyphs, at a size that has them.
    CHECK(draws(theme_manager_get_font("font_body"), kHangulGlyph));

    mgr.shutdown();
    CHECK(noto_sans_8.fallback == nullptr);
}

// [slow]: loads every language bin.
TEST_CASE_METHOD(CjkFontManagerFixture,
                 "CjkFontManager: the Korean UI's own syllables come from its bin",
                 "[cjk_font][hangul][slow]") {
    auto& mgr = CjkFontManager::instance();
    mgr.enable_hangul();
    mgr.on_language_changed("ko");
    CHECK(draws(&noto_sans_14, kKoreanUiGlyph));
    CHECK(mgr.hangul_glyph_sizes().empty());
}

TEST_CASE_METHOD(CjkFilenameFixture,
                 "CjkFontManager: a lookup off the main thread leaves the load to it",
                 "[cjk_font][hangul]") {
    auto& mgr = CjkFontManager::instance();
    helix::init_cjk_fonts("en");
    bool found = true;
    std::thread([&] { found = draws(&noto_sans_14, kHangulGlyph); }).join();
    CHECK_FALSE(found);
    CHECK(mgr.hangul_glyph_sizes().empty());
    helix::ui::UpdateQueue::instance().drain();
    CHECK(mgr.hangul_glyph_sizes() == std::vector<int>{14});
    CHECK(draws(&noto_sans_14, kHangulGlyph));
}

TEST_CASE_METHOD(CjkFontManagerFixture,
                 "CjkFontManager: a missing Hangul font is tried once and draws as boxes",
                 "[cjk_font][hangul]") {
    auto& mgr = CjkFontManager::instance();
    mgr.enable_hangul();
    const std::filesystem::path home = std::filesystem::current_path();
    std::filesystem::current_path(std::filesystem::temp_directory_path());
    const bool while_missing = draws(&noto_sans_14, kHangulGlyph);
    std::filesystem::current_path(home);
    CHECK_FALSE(while_missing);
    CHECK_FALSE(draws(&noto_sans_14, kHangulGlyph));
    CHECK(mgr.hangul_glyph_sizes().empty());
}
