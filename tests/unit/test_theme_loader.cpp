// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "theme_loader.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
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
