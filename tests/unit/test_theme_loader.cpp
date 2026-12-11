// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "theme_loader.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {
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
} // namespace

TEST_CASE("ThemeData::is_valid checks palettes and name", "[theme]") {
    ThemeData theme;
    theme.name = "Test";

    // Set all 16 colors in dark palette to valid hex
    for (size_t i = 0; i < 16; ++i) {
        theme.dark.at(i) = "#aabbcc";
    }

    REQUIRE(theme.is_valid());

    // Empty name should be invalid
    theme.name = "";
    REQUIRE_FALSE(theme.is_valid());
    theme.name = "Test";

    // Invalid color format should fail
    theme.dark.screen_bg = "invalid";
    REQUIRE_FALSE(theme.is_valid());

    // Short hex should fail
    theme.dark.screen_bg = "#abc";
    REQUIRE_FALSE(theme.is_valid());
}

TEST_CASE("parse_theme_json parses valid dual-palette theme", "[theme]") {
    const char* json = R"({
        "name": "Test Theme",
        "dark": {
            "screen_bg": "#2e3440",
            "overlay_bg": "#3b4252",
            "card_bg": "#434c5e",
            "elevated_bg": "#4c566a",
            "border": "#616e88",
            "text": "#eceff4",
            "text_muted": "#d8dee9",
            "text_subtle": "#b8c2d1",
            "primary": "#88c0d0",
            "secondary": "#81a1c1",
            "tertiary": "#5e81ac",
            "info": "#b48ead",
            "success": "#a3be8c",
            "warning": "#ebcb8b",
            "danger": "#bf616a",
            "focus": "#8fbcbb"
        },
        "border_radius": 8,
        "border_width": 2,
        "border_opacity": 50,
        "shadow_intensity": 10
    })";

    auto theme = helix::parse_theme_json(json, "test.json");

    REQUIRE(theme.name == "Test Theme");
    REQUIRE(theme.dark.screen_bg == "#2e3440");
    REQUIRE(theme.dark.focus == "#8fbcbb");
    REQUIRE(theme.properties.border_radius_size == 2); // 8px -> Subtle
    REQUIRE(theme.properties.shadow_intensity == 10);
    REQUIRE(theme.is_valid());
}

TEST_CASE("get_builtin_fallback_theme returns valid theme", "[theme]") {
    auto theme = helix::get_builtin_fallback_theme();

    REQUIRE(theme.name == "HelixScreen");
    REQUIRE(theme.filename == helix::kDefaultTheme);
    REQUIRE(theme.is_valid());
    REQUIRE(theme.dark.screen_bg == "#19191C");
    REQUIRE(theme.light.screen_bg == "#F0F0F4");
}

TEST_CASE("parse_theme_json returns the built-in theme on invalid JSON", "[theme]") {
    auto theme = helix::parse_theme_json("{ invalid json", "bad.json");

    REQUIRE(theme.name == "HelixScreen");
    REQUIRE(theme.is_valid());
}

TEST_CASE("parse_theme_json returns the built-in theme when missing palettes", "[theme]") {
    // JSON with no dark or light palette falls back to the compiled-in theme
    const char* json = R"({
        "name": "Invalid Theme",
        "border_radius": 8
    })";

    auto theme = helix::parse_theme_json(json, "missing_palettes.json");

    REQUIRE(theme.name == "HelixScreen");
    REQUIRE(theme.is_valid());
}

TEST_CASE("parse_theme_json fills missing/empty color keys with defaults", "[theme]") {
    // A theme that omits some keys and supplies an empty string for another.
    // Empty palette fields escaping the loader flood the log with
    // "[Theme] Invalid hex color string:" and render widgets black
    // (prestonbrown/helixscreen#989). The loader must substitute the default
    // theme color so no palette field is ever empty.
    const char* json = R"({
        "name": "Partial Theme",
        "dark": {
            "screen_bg": "#123456",
            "card_bg": "",
            "text": "#eceff4"
        }
    })";

    auto theme = helix::parse_theme_json(json, "partial.json");
    auto defaults = helix::get_builtin_fallback_theme();

    // Explicit, non-empty value is preserved
    REQUIRE(theme.name == "Partial Theme");
    REQUIRE(theme.dark.screen_bg == "#123456");

    // Every dark field is a valid #RRGGBB — never empty
    for (size_t i = 0; i < 16; ++i) {
        INFO("dark color index " << i << " = '" << theme.dark.at(i) << "'");
        REQUIRE_FALSE(theme.dark.at(i).empty());
        REQUIRE(theme.dark.at(i)[0] == '#');
        REQUIRE(theme.dark.at(i).size() == 7);
    }

    // Empty-valued key and missing key both fall back to the default color
    REQUIRE(theme.dark.card_bg == defaults.dark.card_bg);       // present but ""
    REQUIRE(theme.dark.overlay_bg == defaults.dark.overlay_bg); // absent key
}

TEST_CASE("save_theme_to_file and load_theme_from_file roundtrip", "[theme]") {
    auto original = helix::get_builtin_fallback_theme();
    original.name = "Roundtrip Test";
    original.properties.border_radius_size = 5; // Bold

    std::string path = "/tmp/test_theme_roundtrip_" + std::to_string(getpid()) + ".json";
    REQUIRE(helix::save_theme_to_file(original, path));

    auto loaded = helix::load_theme_from_file(path);

    REQUIRE(loaded.name == "Roundtrip Test");
    REQUIRE(loaded.properties.border_radius_size == 5);
    REQUIRE(loaded.dark.screen_bg == original.dark.screen_bg);
    REQUIRE(loaded.light.screen_bg == original.light.screen_bg);
    REQUIRE(loaded.is_valid());

    // Cleanup
    std::remove(path.c_str());
}

// ============================================================================
// Two-Tier Theme Loading Tests
// ============================================================================

TEST_CASE("get_default_themes_directory returns defaults path", "[theme]") {
    auto path = helix::get_default_themes_directory();
    REQUIRE(path.find("/defaults") != std::string::npos);
}

TEST_CASE_METHOD(ThemeDirFixture, "load_theme_from_file falls back to defaults directory",
                 "[theme]") {
    // Setup: Theme exists only in defaults/, not in themes/
    // The "nord" theme should exist in defaults/ but not themes/
    std::string themes_dir = helix::get_themes_directory();
    std::string defaults_dir = helix::get_default_themes_directory();

    // Ensure nord doesn't exist in user themes dir
    std::string user_nord = themes_dir + "/nord.json";
    std::remove(user_nord.c_str());

    // Load should fall back to defaults
    auto theme = helix::load_theme_from_file("nord");

    REQUIRE(theme.is_valid());
    REQUIRE(theme.name == "Nord");
}

TEST_CASE_METHOD(ThemeDirFixture, "user theme overrides default theme with same name", "[theme]") {
    std::string themes_dir = helix::get_themes_directory();

    // Create a user theme with the same name as a default theme
    helix::ThemeData user_theme = helix::get_builtin_fallback_theme();
    user_theme.name = "User Nord Override";
    user_theme.dark.screen_bg = "#111111"; // Different color to identify it

    std::string user_path = themes_dir + "/nord.json";
    REQUIRE(helix::save_theme_to_file(user_theme, user_path));

    // Load should return user version
    auto loaded = helix::load_theme_from_file("nord");

    REQUIRE(loaded.name == "User Nord Override");
    REQUIRE(loaded.dark.screen_bg == "#111111");

    // Cleanup
    std::remove(user_path.c_str());
}

TEST_CASE_METHOD(ThemeDirFixture, "discover_themes merges user and default themes", "[theme]") {
    std::string themes_dir = helix::get_themes_directory();

    // Create a user-only theme
    helix::ThemeData user_only = helix::get_builtin_fallback_theme();
    user_only.name = "User Only Theme";
    user_only.filename = "user_only_test";

    std::string user_path = themes_dir + "/user_only_test.json";
    REQUIRE(helix::save_theme_to_file(user_only, user_path));

    // Discover themes - should include both defaults and user themes
    auto themes = helix::discover_themes(themes_dir);

    // Check that we have some themes (defaults + user)
    REQUIRE(themes.size() > 1);

    // Check that user-only theme is included
    bool found_user_only = false;
    for (const auto& info : themes) {
        if (info.filename == "user_only_test") {
            found_user_only = true;
            REQUIRE(info.display_name == "User Only Theme");
            break;
        }
    }
    REQUIRE(found_user_only);

    // Check that a default theme is also included (e.g., nord)
    bool found_default = false;
    for (const auto& info : themes) {
        if (info.filename == "nord") {
            found_default = true;
            break;
        }
    }
    REQUIRE(found_default);

    // Cleanup
    std::remove(user_path.c_str());
}

TEST_CASE("has_default_theme returns true for bundled themes", "[theme]") {
    // "nord" is a shipped default theme
    REQUIRE(helix::has_default_theme("nord") == true);
    REQUIRE(helix::has_default_theme("gruvbox") == true);
    REQUIRE(helix::has_default_theme("catppuccin") == true);
}

TEST_CASE("has_default_theme returns false for user-created themes", "[theme]") {
    // Non-existent themes
    REQUIRE(helix::has_default_theme("my-custom-theme") == false);
    REQUIRE(helix::has_default_theme("nonexistent") == false);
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

TEST_CASE_METHOD(ThemeDirFixture, "reset_theme_to_default returns nullopt for user-created themes",
                 "[theme]") {
    std::string themes_dir = helix::get_themes_directory();

    // Create a user-only theme (no default exists)
    helix::ThemeData user_theme = helix::get_builtin_fallback_theme();
    user_theme.name = "My Custom Theme";
    user_theme.filename = "my_custom_test";

    std::string user_path = themes_dir + "/my_custom_test.json";
    REQUIRE(helix::save_theme_to_file(user_theme, user_path));

    // Try to reset - should return nullopt since there's no default
    auto result = helix::reset_theme_to_default("my_custom_test");

    REQUIRE_FALSE(result.has_value());

    // User file should still exist
    struct stat st;
    REQUIRE(stat(user_path.c_str(), &st) == 0);

    // Cleanup
    std::remove(user_path.c_str());
}

namespace {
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

namespace {
constexpr const char* kMinimalDarkTheme = R"({
    "name": "Spacing Test",
    "dark": {"screen_bg": "#101010"},
    "border_radius_size": 3%s
})";

ThemeData parse_with(const std::string& extra) {
    char buf[512];
    std::snprintf(buf, sizeof(buf), kMinimalDarkTheme, extra.c_str());
    return helix::parse_theme_json(buf, "spacing_test.json");
}
} // namespace

TEST_CASE("parse_theme_json reads widget_spacing and card_style", "[theme]") {
    auto theme = parse_with(R"(, "widget_spacing": 2, "card_style": "separate")");
    CHECK(theme.properties.widget_spacing == 2);
    CHECK(theme.properties.card_style == CardStyle::Separate);
}

TEST_CASE("parse_theme_json keeps today's grid look for a theme without the keys", "[theme]") {
    auto theme = parse_with("");
    CHECK(theme.properties.widget_spacing == 0);
    CHECK(theme.properties.card_style == CardStyle::Fused);
}

TEST_CASE("parse_theme_json bounds widget_spacing and reads an unknown card_style as fused",
          "[theme]") {
    auto high = parse_with(R"(, "widget_spacing": 9, "card_style": "floating")");
    CHECK(high.properties.widget_spacing == 2);
    CHECK(high.properties.card_style == CardStyle::Fused);
    auto low = parse_with(R"(, "widget_spacing": -1)");
    CHECK(low.properties.widget_spacing == 0);
}

TEST_CASE("theme_to_json writes widget_spacing and card_style back", "[theme]") {
    auto theme = parse_with(R"(, "widget_spacing": 1, "card_style": "separate")");
    auto again = helix::parse_theme_json(theme_to_json(theme).dump(), "again.json");
    CHECK(again.properties.widget_spacing == 1);
    CHECK(again.properties.card_style == CardStyle::Separate);
}

TEST_CASE("the shipped Bamboo theme has separate cards one spacing step up", "[theme]") {
    auto bamboo =
        helix::load_theme_from_file(helix::get_default_themes_directory() + "/bamboo.json");
    CHECK(bamboo.properties.widget_spacing == 1);
    CHECK(bamboo.properties.card_style == CardStyle::Separate);
    auto helix_default =
        helix::load_theme_from_file(helix::get_default_themes_directory() + "/helixscreen.json");
    CHECK(helix_default.properties.widget_spacing == 0);
    CHECK(helix_default.properties.card_style == CardStyle::Fused);
}

TEST_CASE("parse_theme_json reads button_style and button_radius_size", "[theme]") {
    auto theme = parse_with(R"(, "button_style": "tonal", "button_radius_size": 6)");
    CHECK(theme.properties.button_style == ButtonStyle::Tonal);
    CHECK(theme.properties.effective_button_radius_size() == 6);
    CHECK(theme.properties.border_radius_size == 3);
}

TEST_CASE("parse_theme_json keeps solid buttons with the card radius for a theme without the keys",
          "[theme]") {
    auto theme = parse_with("");
    CHECK(theme.properties.button_style == ButtonStyle::Solid);
    CHECK_FALSE(theme.properties.button_radius_size.has_value());
    CHECK(theme.properties.effective_button_radius_size() == 3);
}

TEST_CASE("parse_theme_json reads an unknown button_style as solid and bounds the button radius",
          "[theme]") {
    auto bad = parse_with(R"(, "button_style": "neon", "button_radius_size": 12)");
    CHECK(bad.properties.button_style == ButtonStyle::Solid);
    CHECK(bad.properties.effective_button_radius_size() == 7);
    for (const char* word : {"tinted", "outline"}) {
        auto theme = parse_with(std::string(R"(, "button_style": ")") + word + "\"");
        CHECK(std::string(button_style_keyword(theme.properties.button_style)) == word);
    }
}

TEST_CASE("theme_to_json writes button_style back and leaves an unset button radius unset",
          "[theme]") {
    auto theme = parse_with(R"(, "button_style": "outline")");
    auto again = helix::parse_theme_json(theme_to_json(theme).dump(), "again.json");
    CHECK(again.properties.button_style == ButtonStyle::Outline);
    CHECK_FALSE(again.properties.button_radius_size.has_value());
    theme.properties.button_radius_size = 5;
    again = helix::parse_theme_json(theme_to_json(theme).dump(), "again.json");
    CHECK(again.properties.effective_button_radius_size() == 5);
}

TEST_CASE("the shipped themes carry the approved button styles", "[theme]") {
    auto load = [](const char* name) {
        return helix::load_theme_from_file(helix::get_default_themes_directory() + "/" + name +
                                           ".json")
            .properties;
    };
    CHECK(load("helixscreen").button_style == ButtonStyle::Tonal);
    CHECK(load("nord").button_style == ButtonStyle::Tinted);
    CHECK(load("hazard").button_style == ButtonStyle::Outline);
    CHECK(load("gruvbox").button_style == ButtonStyle::Solid);
    CHECK(load("material-design").effective_button_radius_size() == 6);
    CHECK_FALSE(load("nord").button_radius_size.has_value());
}

TEST_CASE("parse_theme_json reads progress_style, sweep when missing or unknown", "[theme]") {
    CHECK(parse_with(R"(, "progress_style": "glow")").properties.progress_style ==
          helix::ProgressStyle::Glow);
    CHECK(parse_with("").properties.progress_style == helix::ProgressStyle::Sweep);
    CHECK(parse_with(R"(, "progress_style": "neon")").properties.progress_style ==
          helix::ProgressStyle::Sweep);
    for (const char* word : {"flat", "glass"}) {
        auto theme = parse_with(std::string(R"(, "progress_style": ")") + word + "\"");
        CHECK(std::string(helix::progress_style_keyword(theme.properties.progress_style)) == word);
    }
}

TEST_CASE("theme_to_json writes progress_style back", "[theme]") {
    auto theme = parse_with(R"(, "progress_style": "glass")");
    auto again = helix::parse_theme_json(theme_to_json(theme).dump(), "again.json");
    CHECK(again.properties.progress_style == helix::ProgressStyle::Glass);
}

TEST_CASE("every shipped theme names its approved progress style", "[theme]") {
    const std::pair<const char*, const char*> picks[] = {
        {"helixscreen", "sweep"}, {"catppuccin", "sweep"}, {"rose-pine", "sweep"},
        {"everforest", "sweep"},  {"kanagawa", "sweep"},   {"nord", "sweep"},
        {"ayu", "sweep"},         {"onedark", "sweep"},    {"petrol", "sweep"},
        {"bamboo", "flat"},       {"hazard", "flat"},      {"material-design", "flat"},
        {"chatgpt", "flat"},      {"gruvbox", "flat"},     {"solarized", "flat"},
        {"cupertino", "glass"},   {"tokyonight", "glow"},  {"dracula", "glow"},
        {"midnight", "glow"},     {"yami", "glow"},
    };
    for (const auto& [name, word] : picks) {
        INFO(name);
        const std::string path = helix::get_default_themes_directory() + "/" + name + ".json";
        // Written out in every file, so a changed default never moves a shipped theme.
        std::ifstream in(path);
        const std::string text((std::istreambuf_iterator<char>(in)), {});
        CHECK(text.find(std::string("\"progress_style\": \"") + word + "\"") != std::string::npos);
        CHECK(std::string(helix::progress_style_keyword(
                  helix::load_theme_from_file(path).properties.progress_style)) == word);
    }
}
