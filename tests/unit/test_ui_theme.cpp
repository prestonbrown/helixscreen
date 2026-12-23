// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../src/ui/theme/theme_manager_internal.h"
#include "theme_manager.h"
#include "theme_token_table.h"

#include <cstring>

#include "../catch_amalgamated.hpp"

// Helper to extract RGB from lv_color_t (masks out alpha channel)
// lv_color_to_u32() returns 0xAARRGGBB, we only care about 0x00RRGGBB
#define COLOR_RGB(color) (lv_color_to_u32(color) & 0x00FFFFFF)

TEST_CASE("UI Theme: anything but a whole '#' color parses as black", "[ui_theme][color][error]") {
    const struct {
        const char* text;
        uint32_t rgb;
    } rows[] = {
        {"#FF0000", 0xFF0000}, {nullptr, 0}, {"", 0},          {"#", 0},
        {"FF0000", 0},         {"#FF", 0},   {"#FF0000zz", 0}, {"#GGGGGG", 0},
    };
    for (const auto& row : rows) {
        CAPTURE(row.text ? row.text : "(null)");
        CHECK(COLOR_RGB(theme_manager_parse_hex_color(row.text)) == row.rgb);
    }
}

// Multi-File Responsive Constants Tests
// Responsive constants (_small/_medium/_large) are read from ALL XML files, not
// just globals.xml.
// Functions under test: parse_xml_file_for_suffix(), find_xml_files(),
// parse_all_xml_for_suffix()

#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

// Test fixture helper: creates a temp directory and cleans up on destruction
class TempXmlDirectory {
  public:
    TempXmlDirectory() {
        // Create unique temp directory for test isolation
        // Use atomic counter + thread ID to avoid race conditions in parallel tests
        static std::atomic<int> counter{0};
        std::ostringstream oss;
        oss << "/tmp/helix_test_xml_" << getpid() << "_" << counter.fetch_add(1) << "_"
            << std::this_thread::get_id();
        m_path = oss.str();
        std::filesystem::create_directories(m_path);
    }

    ~TempXmlDirectory() {
        // Cleanup temp directory and all contents
        std::filesystem::remove_all(m_path);
    }

    const std::string& path() const {
        return m_path;
    }

    // Create an XML file with given content
    void create_file(const std::string& filename, const std::string& content) {
        std::string filepath = m_path + "/" + filename;
        std::ofstream out(filepath);
        out << content;
        out.close();
    }

  private:
    std::string m_path;
};

TEST_CASE("Parse XML file for suffix: extracts name and value", "[ui_theme][responsive]") {
    TempXmlDirectory temp_dir;
    temp_dir.create_file("tokens.xml", R"(
        <component>
            <consts>
                <px name="button_height_small" value="32"/>
                <px name="button_height_medium" value="40"/>
                <px name="padding" value="8"/>
                <color name="card_bg_light" value="#FFFFFF"/>
                <color name="card_bg_dark" value="#1A1A1A"/>
                <string name="font_body_small" value="noto_sans_14"/>
                <string name="font_body_medium" value="noto_sans_18"/>
            </consts>
        </component>
    )");
    const std::string filepath = temp_dir.path() + "/tokens.xml";

    const struct {
        const char* element;
        const char* suffix;
        const char* base;
        const char* value;
    } rows[] = {{"px", "_small", "button_height", "32"},
                {"color", "_light", "card_bg", "#FFFFFF"},
                {"string", "_medium", "font_body", "noto_sans_18"}};
    for (const auto& row : rows) {
        CAPTURE(row.element, row.suffix);
        std::unordered_map<std::string, std::string> results;
        theme_manager_parse_xml_file_for_suffix(filepath.c_str(), row.element, row.suffix, results);
        CHECK(results == std::unordered_map<std::string, std::string>{{row.base, row.value}});
    }
}

TEST_CASE("Parse XML file for suffix: handles malformed XML gracefully", "[ui_theme][responsive]") {
    TempXmlDirectory temp_dir;
    // A missing name, a missing value and a file cut off inside an element.
    temp_dir.create_file("broken.xml", R"(
        <component>
            <consts>
                <px value="10"/>
                <px name="missing_value_small"/>
                <px name="valid_small" value="20"/>
                <px name="cut_small" value="30"
    )");
    const std::string filepath = temp_dir.path() + "/broken.xml";

    std::unordered_map<std::string, std::string> results;
    theme_manager_parse_xml_file_for_suffix(filepath.c_str(), "px", "_small", results);
    CHECK(results == std::unordered_map<std::string, std::string>{{"valid", "20"}});
}

TEST_CASE("Find XML files: the directory's own .xml files, sorted, as full paths",
          "[ui_theme][responsive]") {
    TempXmlDirectory temp_dir;
    for (const char* name :
         {"zebra.xml", "apple.xml", "mango.xml", "readme.txt", "data.json", "upper.XML"}) {
        temp_dir.create_file(name, "<component/>");
    }
    std::filesystem::create_directories(temp_dir.path() + "/subdir");
    temp_dir.create_file("subdir/nested.xml", "<component/>");

    const std::string& dir = temp_dir.path();
    CHECK(theme_manager_find_xml_files(dir.c_str()) ==
          std::vector<std::string>{dir + "/apple.xml", dir + "/mango.xml", dir + "/zebra.xml"});
    CHECK(theme_manager_find_xml_files("/nonexistent/directory/path").empty());
    CHECK(theme_manager_find_xml_files(nullptr).empty());
}

TEST_CASE("Multi-file aggregation: component overrides global", "[ui_theme][responsive]") {
    TempXmlDirectory temp_dir;
    const char* dir = temp_dir.path().c_str();
    CHECK(theme_manager_parse_all_xml_for_suffix(dir, "px", "_small").empty());

    // Files are read in name order, so the component's value wins.
    temp_dir.create_file("globals.xml", R"(<component><consts>
        <px name="button_height_small" value="32"/>
        <px name="card_padding_small" value="8"/>
    </consts></component>)");
    temp_dir.create_file("widget.xml", R"(<component><consts>
        <px name="button_height_small" value="28"/>
        <px name="token_small" value="20"/>
    </consts></component>)");

    CHECK(theme_manager_parse_all_xml_for_suffix(dir, "px", "_small") ==
          std::unordered_map<std::string, std::string>{
              {"button_height", "28"}, {"card_padding", "8"}, {"token", "20"}});
}

TEST_CASE("Token discovery parses an unchanged file once", "[ui_theme][responsive]") {
    // Every LVGL test case and every layout refresh runs discovery over all of
    // ui_xml/; a pass over files that have not changed must cost no parse. The
    // files are the case's own, and trusted as soon as they are written, so a
    // peer editing ui_xml/ cannot make one look freshly changed.
    REQUIRE_FALSE(helix::theme_tokens::enabled());
    struct RestoreWindow {
        int64_t previous = helix::theme::detail::set_token_racy_window_ns(-1);
        ~RestoreWindow() {
            helix::theme::detail::set_token_racy_window_ns(previous);
        }
    } restore_window;
    TempXmlDirectory temp_dir;
    temp_dir.create_file(
        "a.xml", R"(<component><consts><px name="gap_small" value="4"/><px name="gap_large" )"
                 R"(value="12"/></consts></component>)");
    temp_dir.create_file("b.xml", R"(<component><consts><color name="accent" value="0xff0000"/>)"
                                  R"(<px name="pad_small" value="2"/></consts></component>)");
    const char* dir = temp_dir.path().c_str();

    const auto first = theme_manager_parse_all_xml_for_suffix(dir, "px", "_small");
    REQUIRE(first.size() == 2);
    const int parses = theme_manager_token_file_parse_count();

    CHECK(theme_manager_parse_all_xml_for_suffix(dir, "px", "_small") == first);
    CHECK_FALSE(theme_manager_parse_all_xml_for_suffix(dir, "px", "_large").empty());
    CHECK_FALSE(theme_manager_parse_all_xml_for_element(dir, "color").empty());
    CHECK(theme_manager_token_file_parse_count() == parses);
}

TEST_CASE("Token discovery sees a file rewritten right after a scan", "[ui_theme][responsive]") {
    TempXmlDirectory temp_dir;
    const auto file = [](const char* value) {
        return std::string(R"(<component><consts><px name="gap_small" value=")") + value +
               R"("/></consts></component>)";
    };

    temp_dir.create_file("tokens.xml", file("11"));
    CHECK(theme_manager_parse_all_xml_for_suffix(temp_dir.path().c_str(), "px", "_small")["gap"] ==
          "11");

    // Same size, inside one timestamp tick of the first write.
    temp_dir.create_file("tokens.xml", file("22"));
    CHECK(theme_manager_parse_all_xml_for_suffix(temp_dir.path().c_str(), "px", "_small")["gap"] ==
          "22");

    temp_dir.create_file("tokens.xml", file("333"));
    CHECK(theme_manager_parse_all_xml_for_suffix(temp_dir.path().c_str(), "px", "_small")["gap"] ==
          "333");

    std::filesystem::remove(temp_dir.path() + "/tokens.xml");
    CHECK(theme_manager_parse_all_xml_for_suffix(temp_dir.path().c_str(), "px", "_small").empty());
}
