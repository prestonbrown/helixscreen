// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_themes.cpp
 * @brief Web Setup's theme editor: themes travel in the theme file format, a save runs the
 *        screen editor's save, a theme from the browser is rebuilt from known fields and
 *        checked against the editor's own bounds, and revert restores the file and the
 *        active theme exactly.
 */

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/unique_temp_dir.h"
#include "core/file_io.h"
#include "core/text_io.h"
#include "display_settings_manager.h"
#include "theme_loader.h"
#include "web_setup_settings.h"
#include "web_setup_themes.h"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using json = nlohmann::json;

namespace {

struct WebThemesFixture : LVGLUITestFixture {
    std::string dir = helix::test::unique_temp_dir("helix_web_themes");
    ScopedEnv config_dir{"HELIX_CONFIG_DIR", dir.c_str()};
    std::string active_before = DisplaySettingsManager::instance().get_theme_name();
    bool editing = false;
    /// The file system refuses the revert's write while set (as a full disk or a
    /// read-only mount would, whoever runs the test).
    bool restore_fails = false;
    ThemesEndpoint endpoint{make_env()};

    WebThemesFixture() {
        std::filesystem::create_directories(dir + "/themes");
    }
    ~WebThemesFixture() override {
        DisplaySettingsManager::instance().set_theme_name(active_before);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    ThemesEndpoint::Env make_env() {
        ThemesEndpoint::Env env = app_themes_env();
        env.editing = [this] { return editing; };
        env.restore = [this](const std::string& path, const std::optional<std::string>& before) {
            return !restore_fails && ThemesEndpoint::restore_theme_file(path, before);
        };
        return env;
    }

    json call(SetupRoute route, const std::string& body, int& status) {
        const SetupReply r = endpoint.handle(route, body);
        status = r.status;
        return json::parse(r.body, nullptr, false);
    }

    /// A valid theme in the file format: the shipped default's.
    static json base_theme() {
        return theme_to_json(load_theme_from_file(kDefaultTheme));
    }

    std::string user_file(const std::string& filename) const {
        return dir + "/themes/" + filename + ".json";
    }
};

} // namespace

TEST_CASE_METHOD(WebThemesFixture,
                 "web themes: GET carries every theme as a file and the editor's own bounds",
                 "[web_setup][web_themes]") {
    int status = 0;
    const json j = call(SetupRoute::GetThemes, "", status);
    REQUIRE(status == 200);
    REQUIRE(j["themes"].size() == discover_themes(get_themes_directory()).size());
    CHECK(j["themes"][0]["theme"].contains("dark"));
    CHECK(j["tokens"].size() == ModePalette::color_names().size());

    // The property bounds are the editor sliders' (theme_editor_overlay.xml).
    std::map<std::string, int> max_of;
    for (const XmlSettingRow& r : scan_page_rows(read_ui_xml, "theme_editor_overlay")) {
        max_of[r.row] = text_io::parse_int<int>(r.max).value_or(-1);
    }
    REQUIRE(j["properties"].size() == 5);
    for (const auto& p : j["properties"]) {
        INFO(p["key"]);
        if (p["key"] == "border_width") {
            CHECK(p["max"] == max_of["row_border_width"]);
        }
    }
}

TEST_CASE_METHOD(WebThemesFixture,
                 "web themes: a new theme saves as the editor's Save As does, and revert "
                 "removes it and restores the active theme",
                 "[web_setup][web_themes]") {
    json theme = base_theme();
    theme["name"] = "My Shop!";
    theme["dark"]["primary"] = "#123456";
    theme["not_a_theme_key"] = 7;
    theme["button_style"] = "tinted";
    theme["button_radius_size"] = 6;
    int status = 0;
    const json j = call(SetupRoute::SaveTheme, json{{"theme", theme}}.dump(), status);
    REQUIRE(status == 200);
    CHECK(j["filename"] == "my_shop");
    CHECK(DisplaySettingsManager::instance().get_theme_name() == "my_shop");

    const auto saved = text_io::read_file(user_file("my_shop"));
    REQUIRE(saved.has_value());
    const json file = json::parse(*saved, nullptr, false);
    CHECK(file["dark"]["primary"] == "#123456");
    CHECK_FALSE(file.contains("not_a_theme_key"));
    CHECK(file["button_style"] == "tinted");
    CHECK(file["button_radius_size"] == 6);

    call(SetupRoute::RevertTheme, "", status);
    CHECK(status == 200);
    CHECK_FALSE(std::filesystem::exists(user_file("my_shop")));
    CHECK(DisplaySettingsManager::instance().get_theme_name() == active_before);
}

TEST_CASE_METHOD(WebThemesFixture,
                 "web themes: a save over a theme puts back the user file it replaced",
                 "[web_setup][web_themes]") {
    json theme = base_theme();
    theme["name"] = "Edited";
    REQUIRE(text_io::write_file(user_file(kDefaultTheme), base_theme().dump()));
    const std::string before = *text_io::read_file(user_file(kDefaultTheme));

    int status = 0;
    call(SetupRoute::SaveTheme, json{{"filename", kDefaultTheme}, {"theme", theme}}.dump(), status);
    REQUIRE(status == 200);
    CHECK(*text_io::read_file(user_file(kDefaultTheme)) != before);

    call(SetupRoute::RevertTheme, "", status);
    CHECK(status == 200);
    CHECK(*text_io::read_file(user_file(kDefaultTheme)) == before);
}

TEST_CASE_METHOD(WebThemesFixture, "web themes: a theme outside the editor's rules is refused",
                 "[web_setup][web_themes]") {
    auto refused = [this](const json& body) {
        int status = 0;
        call(SetupRoute::SaveTheme, body.dump(), status);
        return status == 400;
    };
    json bad_color = base_theme();
    bad_color["light"]["text"] = "red";
    CHECK(refused({{"theme", bad_color}}));

    json missing_token = base_theme();
    missing_token["dark"].erase("focus");
    CHECK(refused({{"theme", missing_token}}));

    json too_wide = base_theme();
    too_wide["border_width"] = 99;
    CHECK(refused({{"theme", too_wide}}));

    json round_buttons = base_theme();
    round_buttons["button_radius_size"] = 9;
    CHECK(refused({{"theme", round_buttons}}));

    CHECK(refused({{"filename", "../settings"}, {"theme", base_theme()}}));
    CHECK(std::filesystem::is_empty(dir + "/themes"));
}

TEST_CASE_METHOD(WebThemesFixture,
                 "web themes: nothing is saved while the editor is open on the screen",
                 "[web_setup][web_themes]") {
    editing = true;
    int status = 0;
    call(SetupRoute::SaveTheme, json{{"theme", base_theme()}}.dump(), status);
    CHECK(status == 409);
    CHECK(std::filesystem::is_empty(dir + "/themes"));
}

TEST_CASE_METHOD(WebThemesFixture,
                 "web themes: a palette whose text cannot be read is refused, in either mode",
                 "[web_setup][web_themes]") {
    int status = 0;
    json dark = base_theme();
    dark["dark"]["text"] = dark["dark"]["screen_bg"];
    json j = call(SetupRoute::SaveTheme, json{{"theme", dark}}.dump(), status);
    CHECK(status == 400);
    CHECK(j["error"].get<std::string>().find("dark text on screen_bg") != std::string::npos);

    json light = base_theme();
    light["light"]["text_muted"] = light["light"]["elevated_bg"];
    j = call(SetupRoute::SaveTheme, json{{"theme", light}}.dump(), status);
    CHECK(status == 400);
    CHECK(j["error"].get<std::string>().find("light text_muted on") != std::string::npos);
    CHECK(std::filesystem::is_empty(dir + "/themes"));
}

TEST_CASE_METHOD(WebThemesFixture, "web themes: malformed themes and names are refused",
                 "[web_setup][web_themes]") {
    auto named = [](const std::string& name) {
        json t = base_theme();
        t["name"] = name;
        return json{{"theme", t}}.dump();
    };
    json no_palette = base_theme();
    no_palette["dark"] = nullptr;
    no_palette["light"] = nullptr;
    const std::vector<std::pair<const char*, std::string>> refused = {
        {"not an object", "[1,2]"},
        {"theme not an object", R"({"theme":"x"})"},
        {"no palette", json{{"theme", no_palette}}.dump()},
        {"a control character", named("A\tB")},
        {"DEL", named("A\x7f")},
        {"a direction override", named("abc\xE2\x80\xAE")},
        {"a zero-width space", named("ab\xE2\x80\x8B")},
        {"only spaces", named("   ")},
        {"a Hangul filler", named("\xE3\x85\xA4")},
        {"a variation selector", named("ab\xEF\xB8\x8F")},
        {"too long", named(std::string(kMaxThemeNameChars + 1, 'a'))},
        {"not UTF-8",
         [&named] {
             std::string b = named("PLACEHOLDER");
             return b.replace(b.find("PLACEHOLDER"), 11, "\xff\xfe");
         }()},
    };
    int status = 0;
    for (const auto& [what, body] : refused) {
        CAPTURE(what);
        call(SetupRoute::SaveTheme, body, status);
        CHECK(status == 400);
    }
    CHECK(std::filesystem::is_empty(dir + "/themes"));

    // The limit counts characters: 48 two-byte ones fit.
    std::string accented;
    for (size_t i = 0; i < kMaxThemeNameChars; ++i) {
        accented += "\xC3\xA9";
    }
    call(SetupRoute::SaveTheme, named(accented), status);
    CHECK(status == 200);
}

TEST_CASE_METHOD(WebThemesFixture,
                 "web themes: a new theme never takes a shipped theme's name, so never hides it",
                 "[web_setup][web_themes]") {
    REQUIRE(has_default_theme("nord"));
    json theme = base_theme();
    theme["name"] = "Nord";
    int status = 0;
    const json j = call(SetupRoute::SaveTheme, json{{"theme", theme}}.dump(), status);
    REQUIRE(status == 200);
    CHECK(j["filename"] != "nord");
    CHECK_FALSE(std::filesystem::exists(user_file("nord")));
}

TEST_CASE_METHOD(WebThemesFixture,
                 "web themes: a revert after the screen changed the theme is refused and dropped",
                 "[web_setup][web_themes]") {
    json theme = base_theme();
    theme["name"] = "Mine";
    int status = 0;
    call(SetupRoute::SaveTheme, json{{"theme", theme}}.dump(), status);
    REQUIRE(status == 200);
    // The screen's editor saved over it since.
    REQUIRE(text_io::write_file(user_file("mine"), base_theme().dump()));
    const json j = call(SetupRoute::RevertTheme, "", status);
    CHECK(status == 409);
    CHECK(j["reason"] == "changed_on_screen");
    CHECK_FALSE(endpoint.can_revert());
    CHECK(std::filesystem::exists(user_file("mine")));
}

TEST_CASE_METHOD(WebThemesFixture,
                 "web themes: a revert that cannot write keeps itself for the next try",
                 "[web_setup][web_themes]") {
    json theme = base_theme();
    theme["name"] = "Mine";
    int status = 0;
    call(SetupRoute::SaveTheme, json{{"theme", theme}}.dump(), status);
    REQUIRE(status == 200);
    restore_fails = true;
    call(SetupRoute::RevertTheme, "", status);
    restore_fails = false;
    CHECK(status == 500);
    CHECK(endpoint.can_revert());

    call(SetupRoute::RevertTheme, "", status);
    CHECK(status == 200);
    CHECK_FALSE(std::filesystem::exists(user_file("mine")));
}

TEST_CASE_METHOD(WebThemesFixture,
                 "web themes: only the text pairs an edit changed must reach the contrast floor",
                 "[web_setup][web_themes]") {
    // Every shipped theme passes as it ships: its own pairs are unchanged.
    for (const ThemeInfo& info : discover_themes(get_themes_directory())) {
        CAPTURE(info.filename);
        const json t = theme_to_json(load_theme_from_file(info.filename));
        CHECK_FALSE(unreadable_text_pair(t, {t}).has_value());
    }

    // A theme on the device with a pair under the floor saves when the edit leaves it alone.
    json dim = base_theme();
    dim["name"] = "Dim";
    dim["dark"]["text_muted"] = "#3a3a40";
    std::ofstream(user_file("dim")) << dim.dump();
    REQUIRE(unreadable_text_pair(dim, {}).has_value());

    json square = dim;
    square["name"] = "Dim Square";
    square["border_radius_size"] = 0;
    // The page writes colors upper-case: the same color is still unchanged.
    for (const char* role : {"text", "text_muted", "card_bg", "elevated_bg", "overlay_bg"}) {
        std::string c = square["dark"][role].get<std::string>();
        for (char& ch : c) {
            ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        }
        square["dark"][role] = c;
    }
    int status = 0;
    call(SetupRoute::SaveTheme, json{{"theme", square}, {"base", "dim"}}.dump(), status);
    CHECK(status == 200);

    // A pair the edit changed is checked, overlay_bg included.
    json changed = dim;
    changed["name"] = "Dim Overlay";
    changed["dark"]["overlay_bg"] = changed["dark"]["text_muted"];
    const json j =
        call(SetupRoute::SaveTheme, json{{"theme", changed}, {"base", "dim"}}.dump(), status);
    CHECK(status == 400);
    CHECK(j["error"].get<std::string>().find("on overlay_bg") != std::string::npos);
}
