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

#include <filesystem>
#include <string>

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
    REQUIRE(j["properties"].size() == 4);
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
