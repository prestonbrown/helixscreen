// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "theme_manager.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;

/**
 * @brief Test fixture for ui_theme constant registration tests
 *
 * Creates a temporary directory for XML files that gets cleaned up after each test.
 * Tests can write XML files and verify the parsing functions return expected results.
 */
class ThemeConstantsFixture : public LVGLTestFixture {
  protected:
    fs::path temp_dir;

    void setup_temp_xml_dir() {
        // Use PID in path to avoid race conditions when running parallel test shards
        temp_dir = fs::temp_directory_path() /
                   ("test_theme_manager_constants_" + std::to_string(getpid()));
        fs::remove_all(temp_dir);
        fs::create_directories(temp_dir);
    }

    void cleanup_temp_dir() {
        if (!temp_dir.empty()) {
            fs::remove_all(temp_dir);
        }
    }

    void write_xml(const std::string& filename, const std::string& content) {
        std::ofstream out(temp_dir / filename);
        out << content;
    }
};

TEST_CASE_METHOD(ThemeConstantsFixture,
                 "ui_theme: constants parse by element, suffixed names kept, later file wins",
                 "[ui_theme][constants][override]") {
    setup_temp_xml_dir();
    write_xml("globals.xml", R"(
<component>
    <consts>
        <px name="radius" value="8"/>
        <px name="radius_small" value="4"/>
        <px name="button_height" value="40"/>
        <string name="font_body" value="noto_sans_18"/>
    </consts>
</component>
)");
    write_xml("widget.xml", R"(
<component>
    <consts>
        <px name="button_height" value="48"/>
    </consts>
</component>
)");
    const std::string dir = temp_dir.string();

    using Values = std::unordered_map<std::string, std::string>;
    CHECK(theme_manager_parse_all_xml_for_element(dir.c_str(), "px") ==
          Values{{"radius", "8"}, {"radius_small", "4"}, {"button_height", "48"}});
    CHECK(theme_manager_parse_all_xml_for_element(dir.c_str(), "string") ==
          Values{{"font_body", "noto_sans_18"}});

    cleanup_temp_dir();
}

TEST_CASE_METHOD(ThemeConstantsFixture, "ui_theme: malformed XML does not affect valid files",
                 "[ui_theme][constants][edge]") {
    setup_temp_xml_dir();

    // Write valid XML first (alphabetically first)
    write_xml("aaa_valid.xml", R"(
<component>
    <consts>
        <color name="valid_color" value="#123456"/>
    </consts>
</component>
)");

    // Write invalid XML second (alphabetically second)
    write_xml("zzz_invalid.xml", R"(
<component>
    <consts>
        <color name="broken" value
)");

    auto result = theme_manager_parse_all_xml_for_element(temp_dir.string().c_str(), "color");

    // Valid file should still be processed
    REQUIRE(result["valid_color"] == "#123456");

    cleanup_temp_dir();
}

// Constant Set Validation Tests

TEST_CASE_METHOD(ThemeConstantsFixture, "ui_theme: a responsive or themed set must be complete",
                 "[ui_theme][validation][responsive][theme]") {
    struct Missing {
        const char* name;
        const char* suffix;
    };
    const struct {
        const char* consts;
        std::vector<Missing> warnings;
    } rows[] = {
        {R"(<px name="h_small" value="32"/><px name="h_medium" value="40"/>
            <px name="h_large" value="48"/>)",
         {}},
        {R"(<px name="h_small" value="32"/><px name="h_medium" value="40"/>)", {{"h", "_large"}}},
        {R"(<px name="h_medium" value="40"/><px name="h_large" value="48"/>)", {{"h", "_small"}}},
        // _sm is a size variant, not a breakpoint.
        {R"(<px name="button_height_sm" value="32"/><px name="border_radius" value="8"/>)", {}},
        {R"(<color name="card_bg_light" value="#FFF"/><color name="card_bg_dark" value="#111"/>)",
         {}},
        {R"(<color name="card_bg_light" value="#FFF"/>)", {{"card_bg", "_dark"}}},
        {R"(<color name="card_bg_dark" value="#111"/>)", {{"card_bg", "_light"}}},
        // No suffix: the same in both themes.
        {R"(<color name="success_color" value="#10B981"/>)", {}},
        {R"(<px name="h_small" value="32"/><px name="h_medium" value="40"/>
            <color name="card_bg_light" value="#FFF"/>)",
         {{"h", "_large"}, {"card_bg", "_dark"}}},
        // Only border_radius_small is exempt, and only while it is the sole tier.
        {R"(<px name="border_radius_small" value="4"/><px name="swatch_gap_small" value="4"/>)",
         {{"swatch_gap", "_"}}},
        {R"(<px name="border_radius_small" value="4"/><px name="border_radius_medium" value="8"/>)",
         {{"border_radius", "_large"}}},
    };
    for (const auto& row : rows) {
        CAPTURE(row.consts);
        setup_temp_xml_dir();
        write_xml("set.xml",
                  std::string("<component><consts>") + row.consts + "</consts></component>");
        const auto warnings = theme_manager_validate_constant_sets(temp_dir.string().c_str());
        CHECK(warnings.size() == row.warnings.size());
        for (const auto& missing : row.warnings) {
            CAPTURE(missing.name);
            CHECK(std::any_of(warnings.begin(), warnings.end(), [&](const std::string& w) {
                return w.find(missing.name) != std::string::npos &&
                       w.find("missing") != std::string::npos &&
                       w.find(missing.suffix) != std::string::npos;
            }));
        }
    }
    cleanup_temp_dir();
}

TEST_CASE("ui_xml has no incomplete constant sets", "[ui_theme][validation]") {
    const auto warnings = theme_manager_validate_constant_sets("ui_xml");
    for (const auto& w : warnings) {
        UNSCOPED_INFO(w);
    }
    CHECK(warnings.empty());
}

TEST_CASE_METHOD(ThemeConstantsFixture,
                 "ui_theme: only border_radius_small is exempt from the responsive set rule",
                 "[ui_theme][validation]") {
    setup_temp_xml_dir();

    write_xml("fixed.xml", R"(
<component>
    <consts>
        <px name="border_radius_small" value="4"/>
        <px name="swatch_gap_small" value="4"/>
    </consts>
</component>
)");

    auto warnings = theme_manager_validate_constant_sets(temp_dir.string().c_str());

    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].find("swatch_gap") != std::string::npos);

    cleanup_temp_dir();
}

TEST_CASE_METHOD(ThemeConstantsFixture,
                 "ui_theme: border_radius loses its exemption once it grows a second tier",
                 "[ui_theme][validation]") {
    setup_temp_xml_dir();

    write_xml("fixed.xml", R"(
<component>
    <consts>
        <px name="border_radius_small" value="4"/>
        <px name="border_radius_medium" value="8"/>
    </consts>
</component>
)");

    auto warnings = theme_manager_validate_constant_sets(temp_dir.string().c_str());

    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].find("border_radius") != std::string::npos);
    CHECK(warnings[0].find("_large") != std::string::npos);

    cleanup_temp_dir();
}

TEST_CASE_METHOD(ThemeConstantsFixture,
                 "ui_theme: constant sets are checked in nested subdirectories too",
                 "[ui_theme][validation]") {
    setup_temp_xml_dir();
    fs::create_directories(temp_dir / "components");
    fs::create_directories(temp_dir / "components" / "cards");

    write_xml("components/tile.xml", R"(
<component>
    <consts>
        <px name="tile_pad_small" value="4"/>
    </consts>
</component>
)");
    write_xml("components/cards/panel.xml", R"(
<component>
    <consts>
        <color name="strip_bg_light" value="#FFFFFF"/>
    </consts>
</component>
)");

    auto warnings = theme_manager_validate_constant_sets(temp_dir.string().c_str());

    REQUIRE(warnings.size() == 2);
    bool found_px = false;
    bool found_color = false;
    for (const auto& w : warnings) {
        found_px |= w.find("tile_pad") != std::string::npos;
        found_color |= w.find("strip_bg") != std::string::npos;
    }
    CHECK(found_px);
    CHECK(found_color);

    cleanup_temp_dir();
}
