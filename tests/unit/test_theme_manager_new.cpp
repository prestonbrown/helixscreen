// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "theme_loader.h"
#include "theme_manager.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

/// A bufferless display of the given size, deleted with the scope.
class ScopedDisplay {
  public:
    ScopedDisplay(int32_t w, int32_t h) : display_(lv_display_create(w, h)) {}
    ~ScopedDisplay() {
        if (display_) {
            lv_display_delete(display_);
        }
    }
    ScopedDisplay(const ScopedDisplay&) = delete;
    ScopedDisplay& operator=(const ScopedDisplay&) = delete;

    lv_display_t* get() const {
        return display_;
    }

  private:
    lv_display_t* display_;
};

const lv_font_t* font_of(lv_obj_t* obj) {
    return lv_obj_get_style_text_font(obj, LV_PART_MAIN);
}

/// A label measured on the active screen, then moved to the top layer: the
/// font it draws with and the height it measured must agree.
void check_label_moved_to_top_layer() {
    lv_obj_t* label = lv_label_create(lv_screen_active());
    lv_label_set_text(label, "Send Report");
    lv_obj_update_layout(label);
    const lv_font_t* screen_font = font_of(label);
    const int32_t measured_h = lv_obj_get_height(label);

    lv_obj_set_parent(label, lv_layer_top());

    CHECK(font_of(lv_layer_top()) == font_of(lv_screen_active()));
    CHECK(font_of(label) == screen_font);
    CHECK(lv_font_get_line_height(font_of(label)) == measured_h);
    lv_obj_delete(label);
}

// Redirects the writable config dir (get_themes_directory() resolves through
// HELIX_CONFIG_DIR) to an isolated temp directory, so theme tests that create,
// overwrite, or delete user theme files never touch a developer's own
// config/themes/.
struct ThemeDirFixture {
    ThemeDirFixture() {
        if (const char* prev = std::getenv("HELIX_CONFIG_DIR")) {
            had_prev_ = true;
            prev_config_dir_ = prev;
        }
        temp_dir_ =
            std::filesystem::temp_directory_path() /
            ("helix_theme_test_" + std::to_string(::getpid()) + "_" + std::to_string(counter_++));
        std::error_code ec;
        std::filesystem::create_directories(temp_dir_ / "themes", ec);
        ::setenv("HELIX_CONFIG_DIR", temp_dir_.c_str(), /*overwrite=*/1);
    }
    ~ThemeDirFixture() {
        if (had_prev_) {
            ::setenv("HELIX_CONFIG_DIR", prev_config_dir_.c_str(), /*overwrite=*/1);
        } else {
            ::unsetenv("HELIX_CONFIG_DIR");
        }
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }
    std::filesystem::path temp_dir_;
    std::string prev_config_dir_;
    bool had_prev_ = false;
    static int counter_;
};

int ThemeDirFixture::counter_ = 0;

// The config/themes/nord.json the release tarball and APK last shipped, byte for byte.
constexpr const char* kShippedNordJson = R"JSON({
  "border_opacity": 40,
  "border_radius_size": 3,
  "border_width": 1,
  "dark": {
    "border": "#616e88",
    "card_bg": "#434c5e",
    "danger": "#bf616a",
    "elevated_bg": "#4c566a",
    "focus": "#8fbcbb",
    "info": "#b48ead",
    "overlay_bg": "#3b4252",
    "primary": "#88c0d0",
    "screen_bg": "#2e3440",
    "secondary": "#81a1c1",
    "success": "#a3be8c",
    "tertiary": "#5e81ac",
    "text": "#eceff4",
    "text_muted": "#d8dee9",
    "text_subtle": "#b8c2d1",
    "warning": "#ebcb8b"
  },
  "handle_color": "primary",
  "handle_style": "round",
  "light": {
    "border": "#cbd5e1",
    "card_bg": "#ffffff",
    "danger": "#b23a48",
    "elevated_bg": "#edeff6",
    "focus": "#8fbcbb",
    "info": "#b48ead",
    "overlay_bg": "#e5e9f0",
    "primary": "#5e81ac",
    "screen_bg": "#eceff4",
    "secondary": "#81a1c1",
    "success": "#3fa47d",
    "tertiary": "#4c566a",
    "text": "#2e3440",
    "text_muted": "#3b4252",
    "text_subtle": "#64748b",
    "warning": "#b08900"
  },
  "name": "Nord",
  "shadow_intensity": 0,
  "shadow_offset_y": 2,
  "shadow_opa": 0
})JSON";

void write_file(const std::string& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "Switch knob is neutral when off and accented when on",
                 "[theme-manager][switch-style]") {
    const bool original_dark = theme_manager_is_dark_mode();
    for (bool dark : {true, false}) {
        INFO((dark ? "dark" : "light") << " mode");
        theme_manager_init(lv_display_get_default(), dark);
        lv_obj_t* sw = lv_switch_create(lv_screen_active());
        const auto& pal = ThemeManager::instance().current_palette();

        lv_obj_remove_state(sw, LV_STATE_CHECKED);
        lv_color_t off = lv_obj_get_style_bg_color(sw, LV_PART_KNOB);
        int32_t off_border = lv_obj_get_style_border_width(sw, LV_PART_KNOB);
        lv_obj_add_state(sw, LV_STATE_CHECKED);
        lv_color_t on = lv_obj_get_style_bg_color(sw, LV_PART_KNOB);

        // Dark: muted gray knob. Light: a card-colored knob, outlined so it reads on the track.
        CHECK(lv_color_eq(off, dark ? pal.text_muted : pal.card_bg));
        CHECK(off_border == (dark ? 0 : 1));
        CHECK_FALSE(lv_color_eq(off, on));

        lv_obj_delete(sw);
    }
    theme_manager_init(lv_display_get_default(), original_dark);
}

TEST_CASE_METHOD(LVGLTestFixture, "A light palette with pure black text keeps its own colors",
                 "[theme-manager][palette]") {
    auto& tm = ThemeManager::instance();
    tm.init();
    struct SavedPalettes {
        ThemePalette light;
        ThemePalette dark;
        ~SavedPalettes() {
            ThemeManager::instance().set_palettes(light, dark);
        }
    } saved{tm.light_palette(), tm.dark_palette()};

    ThemePalette light = tm.light_palette();
    light.text = lv_color_hex(0x000000);
    light.screen_bg = lv_color_hex(0xF2F2F7);
    light.primary = lv_color_hex(0x007AFF);
    light.danger = lv_color_hex(0xFF3B30);
    tm.shutdown();
    tm.set_palettes(light, tm.dark_palette());
    tm.init();
    tm.set_dark_mode(false);

    CHECK(lv_color_to_u32(tm.get_color("danger")) == lv_color_to_u32(lv_color_hex(0xFF3B30)));
    CHECK(lv_color_to_u32(tm.get_color("primary")) == lv_color_to_u32(lv_color_hex(0x007AFF)));
    CHECK(lv_color_to_u32(tm.get_color("text")) == lv_color_to_u32(lv_color_hex(0x000000)));
}

TEST_CASE_METHOD(LVGLTestFixture, "get_color returns palette colors",
                 "[theme-manager][get-color]") {
    auto& tm = ThemeManager::instance();
    tm.init();

    lv_color_t primary = tm.get_color("primary");
    lv_color_t danger = tm.get_color("danger");

    // Should return actual colors (not default black or magenta error)
    REQUIRE((primary.red + primary.green + primary.blue) > 0);
    REQUIRE(danger.red > 0); // Danger should have red component

    // Unknown returns magenta
    lv_color_t unknown = tm.get_color("nonexistent");
    REQUIRE(unknown.red == 0xFF);
    REQUIRE(unknown.green == 0x00);
    REQUIRE(unknown.blue == 0xFF);
}

// theme_manager_get_contrast_adjusted_text: the palette's own text color,
// shifted toward its pole only as far as 4:1 requires

// Every shipped theme, in every mode it supports:
// - the field outline clears 3:1 on every surface
// - the foreground picked for an accent fill clears WCAG AA, which the palette's
//   own text color often does not
// - that text color, adjusted for the fill, clears 4:1 and is left byte for byte
//   alone where it already does
// theme_manager_get_contrast_color() gives light text on dark, dark on light.
TEST_CASE_METHOD(LVGLTestFixture, "every shipped theme keeps outlines and accent labels readable",
                 "[theme][contrast][1648][input-style]") {
    auto c = [](const std::string& hex) { return theme_manager_parse_hex_color(hex.c_str()); };
    int combinations = 0;
    for (const auto& entry :
         std::filesystem::directory_iterator(helix::get_default_themes_directory())) {
        if (entry.path().extension() != ".json")
            continue;
        const std::string filename = entry.path().filename().string();
        std::ifstream in(entry.path());
        std::stringstream buf;
        buf << in.rdbuf();
        helix::ThemeData theme = helix::parse_theme_json(buf.str(), filename);
        CAPTURE(filename);
        REQUIRE(theme.is_valid());

        for (const bool dark : {true, false}) {
            if (dark ? !theme.supports_dark() : !theme.supports_light())
                continue;
            CAPTURE(dark);
            const helix::ModePalette& mp = dark ? theme.dark : theme.light;
            const lv_color_t outline =
                helix::field_outline_color(c(mp.text_subtle), c(mp.screen_bg), c(mp.overlay_bg),
                                           c(mp.card_bg), c(mp.elevated_bg));
            for (const std::string* surface :
                 {&mp.screen_bg, &mp.overlay_bg, &mp.card_bg, &mp.elevated_bg}) {
                CAPTURE(*surface);
                CHECK(helix::contrast_ratio(outline, c(*surface)) >=
                      helix::kFieldOutlineContrastThreshold - 0.01);
            }
            const lv_color_t text = c(mp.text);
            for (const std::string* accent :
                 {&mp.primary, &mp.secondary, &mp.success, &mp.warning, &mp.danger}) {
                const lv_color_t fill = c(*accent);
                const lv_color_t adjusted = theme_manager_get_contrast_adjusted_text(text, fill);
                CAPTURE(*accent, mp.text, lv_color_to_u32(adjusted) & 0xFFFFFF);
                CHECK(wcag::contrast(theme_manager_get_readable_on(fill), fill) >= 4.5);
                CHECK(wcag::contrast(adjusted, fill) >= 4.0);
                if (wcag::contrast(text, fill) >= 4.0)
                    CHECK(lv_color_eq(adjusted, text));
                ++combinations;
            }
        }
    }
    // A wrong directory would pass vacuously; the shipped set is 18 themes.
    REQUIRE(combinations >= 18 * 5);

    ThemeManager::instance().init();
    CHECK(theme_compute_brightness(theme_manager_get_contrast_color(lv_color_hex(0x2E3440))) > 128);
    CHECK(theme_compute_brightness(theme_manager_get_contrast_color(lv_color_hex(0xECEFF4))) < 128);
}

// responsive_dimension: the cramped axis keys the breakpoint ladder

/**
 * The top layer carries the theme's body font.
 *
 * LVGL strips every style off lv_layer_top() when it creates the display, so
 * text there that sets no font of its own falls back to LV_FONT_DEFAULT
 * instead of the breakpoint's body font the screens inherit. A dialog shown
 * on the top layer then renders its button captions in a different size from
 * every other dialog, and one moved there after layout (the crash report
 * dialog) keeps the label size it measured on the screen while drawing the
 * larger font, which clips the caption at 480x272.
 */

TEST_CASE_METHOD(LVGLUITestFixture, "text on the top layer uses the screen's body font",
                 "[theme][modal]") {
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);

    SECTION("at the fixture's resolution") {
        check_label_moved_to_top_layer();
    }

    SECTION("after the base font follows a breakpoint change") {
        const lv_font_t* before = font_of(lv_screen_active());
        {
            ScopedResolution res(disp, 480, 272);
            theme_manager_refresh_base_font(disp);
            // Precondition: the breakpoint really picked a different body font.
            REQUIRE(font_of(lv_screen_active()) != before);
            check_label_moved_to_top_layer();
        }
        theme_manager_refresh_base_font(disp);
        CHECK(font_of(lv_layer_top()) == before);
    }

    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(ThemeDirFixture, "a user theme overrides a shipped one and both are listed",
                 "[theme]") {
    const std::string themes_dir = helix::get_themes_directory();

    helix::ThemeData user_theme = helix::get_builtin_fallback_theme();
    user_theme.name = "User Nord Override";
    user_theme.dark.screen_bg = "#111111";
    REQUIRE(helix::save_theme_to_file(user_theme, themes_dir + "/nord.json"));
    user_theme.name = "User Only Theme";
    user_theme.filename = "user_only_test";
    REQUIRE(helix::save_theme_to_file(user_theme, themes_dir + "/user_only_test.json"));

    const auto loaded = helix::load_theme_from_file("nord");
    CHECK(loaded.name == "User Nord Override");
    CHECK(loaded.dark.screen_bg == "#111111");

    std::map<std::string, std::string> listed;
    for (const auto& info : helix::discover_themes(themes_dir)) {
        listed[info.filename] = info.display_name;
    }
    CHECK(listed["user_only_test"] == "User Only Theme");
    CHECK(listed.count("nord") == 1);
    CHECK(listed.count("gruvbox") == 1); // only in the shipped defaults
}

TEST_CASE_METHOD(ThemeDirFixture, "reset_theme_to_default deletes user file and returns default",
                 "[theme]") {
    std::string themes_dir = helix::get_themes_directory();

    // Uses "gruvbox" rather than the default theme so the file under test is
    // never the one theme_manager_init() loads, which would leave a user
    // override behind and break the stat() check below.
    helix::ThemeData user_override = helix::get_builtin_fallback_theme();
    user_override.name = "Modified Gruvbox";
    user_override.dark.screen_bg = "#222222";

    std::string user_path = themes_dir + "/gruvbox.json";
    REQUIRE(helix::save_theme_to_file(user_override, user_path));

    // Verify user file exists
    struct stat st;
    REQUIRE(stat(user_path.c_str(), &st) == 0);

    // Reset to default
    auto result = helix::reset_theme_to_default("gruvbox");

    REQUIRE(result.has_value());
    REQUIRE(result->name == "Gruvbox");           // Should be original default
    REQUIRE(result->dark.screen_bg != "#222222"); // Should not be user override

    // User file should be deleted
    REQUIRE(stat(user_path.c_str(), &st) != 0);
}

TEST_CASE_METHOD(ThemeDirFixture,
                 "a shipped nord.json in the user layer is removed, an edit is kept", "[theme]") {
    const std::string themes_dir = helix::get_themes_directory();
    const std::string user_path = themes_dir + "/nord.json";
    struct stat st;

    SECTION("the shipped bytes are removed at theme load") {
        write_file(user_path, kShippedNordJson);
        REQUIRE(helix::ensure_themes_directory(themes_dir));
        CHECK(stat(user_path.c_str(), &st) != 0);
    }

    SECTION("a user's edit of it survives") {
        write_file(user_path, std::string(kShippedNordJson) + " ");
        REQUIRE(helix::ensure_themes_directory(themes_dir));
        CHECK(stat(user_path.c_str(), &st) == 0);
    }

    SECTION("another theme with the same bytes is not touched") {
        const std::string other = themes_dir + "/gruvbox.json";
        write_file(other, kShippedNordJson);
        REQUIRE(helix::ensure_themes_directory(themes_dir));
        CHECK(stat(other.c_str(), &st) == 0);
    }
}
