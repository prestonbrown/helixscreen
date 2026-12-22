// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "theme_loader.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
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

TEST_CASE("parse_theme_json gives the built-in theme on bad JSON or no palettes", "[theme]") {
    const auto builtin = helix::get_builtin_fallback_theme();
    CHECK(builtin.name == "HelixScreen");
    CHECK(builtin.filename == helix::kDefaultTheme);
    CHECK(builtin.is_valid());
    CHECK(builtin.dark.screen_bg == "#19191C");
    CHECK(builtin.light.screen_bg == "#F0F0F4");

    for (const char* json : {"{ invalid json", R"({"name": "No Palettes", "border_radius": 8})"}) {
        CAPTURE(json);
        const auto theme = helix::parse_theme_json(json, "bad.json");
        CHECK(theme.name == "HelixScreen");
        CHECK(theme.is_valid());
    }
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
    for (size_t i = 0; i < 16; ++i) {
        CAPTURE(i);
        CHECK(loaded.dark.at(i) == original.dark.at(i));
        CHECK(loaded.light.at(i) == original.light.at(i));
    }
    REQUIRE(loaded.is_valid());

    // Cleanup
    std::remove(path.c_str());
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

TEST_CASE("parse_theme_json reads the look keys, and theme_to_json writes them back", "[theme]") {
    using B = ButtonStyle;
    using C = CardStyle;
    using P = helix::ProgressStyle;
    struct Row {
        const char* keys; // after "border_radius_size": 3
        int spacing;
        C card;
        B button;
        std::optional<int> button_radius;
        P progress;
    };
    const Row rows[] = {
        {"", 0, C::Fused, B::Solid, std::nullopt, P::Sweep},
        {R"(, "widget_spacing": 2, "card_style": "separate")", 2, C::Separate, B::Solid,
         std::nullopt, P::Sweep},
        {R"(, "widget_spacing": 9, "card_style": "floating")", 2, C::Fused, B::Solid, std::nullopt,
         P::Sweep},
        {R"(, "widget_spacing": -1)", 0, C::Fused, B::Solid, std::nullopt, P::Sweep},
        {R"(, "button_style": "tonal", "button_radius_size": 6)", 0, C::Fused, B::Tonal, 6,
         P::Sweep},
        {R"(, "button_style": "neon", "button_radius_size": 12)", 0, C::Fused, B::Solid, 7,
         P::Sweep},
        {R"(, "button_style": "tinted")", 0, C::Fused, B::Tinted, std::nullopt, P::Sweep},
        {R"(, "button_style": "outline")", 0, C::Fused, B::Outline, std::nullopt, P::Sweep},
        {R"(, "progress_style": "glow")", 0, C::Fused, B::Solid, std::nullopt, P::Glow},
        {R"(, "progress_style": "neon")", 0, C::Fused, B::Solid, std::nullopt, P::Sweep},
        {R"(, "progress_style": "flat")", 0, C::Fused, B::Solid, std::nullopt, P::Flat},
        {R"(, "progress_style": "glass")", 0, C::Fused, B::Solid, std::nullopt, P::Glass},
    };
    for (const Row& row : rows) {
        INFO(row.keys);
        const auto parsed = parse_with(row.keys);
        const auto again = helix::parse_theme_json(theme_to_json(parsed).dump(), "again.json");
        for (const auto* theme : {&parsed, &again}) {
            const auto& look = theme->properties;
            CHECK(look.widget_spacing == row.spacing);
            CHECK(look.card_style == row.card);
            CHECK(look.button_style == row.button);
            // An unset button radius stays unset, and follows the card's.
            CHECK(look.button_radius_size.has_value() == row.button_radius.has_value());
            CHECK(look.effective_button_radius_size() == row.button_radius.value_or(3));
            CHECK(look.border_radius_size == 3);
            CHECK(look.progress_style == row.progress);
        }
    }
}
