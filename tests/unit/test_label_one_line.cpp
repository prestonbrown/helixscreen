// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_label_one_line.cpp
 * @brief A dotted label holds exactly one line of its own font.
 *
 * LVGL's DOTS mode ellipsizes only when the wrapped text is taller than the
 * label. A label at content height grows to fit whatever it wraps to, so it
 * never ellipsizes: the text wraps onto two or three lines and pushes its
 * siblings out of the way (prestonbrown/helixscreen#1775). text_* and ui_button
 * cap a dotted label with lv_label_set_max_lines() (prestonbrown/helixscreen#2110).
 * These tests pin the height that cap gives, and the cases that opt out of it.
 */

#include "ui_text.h"

#include "../test_fixtures.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "helix/ui/shared_font_style.h"
#include "lvgl/lvgl.h"
#include "theme_manager.h"

#include <cstring>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

/// Far wider than any test container in any font the suite loads.
constexpr const char* kLongText =
    "An extremely long spool name that cannot possibly fit on one line of a narrow row";

/// Registers a one-off component from an XML string and instantiates it.
/// Returns the named child, or nullptr.
lv_obj_t* build(XMLTestFixture& fx, const char* comp_name, const std::string& body,
                const char* child_name) {
    const std::string xml = "<component><view extends=\"lv_obj\" width=\"160\" height=\"300\""
                            " style_pad_all=\"0\" flex_flow=\"column\">" +
                            body + "</view></component>";
    lv_xml_component_unregister(comp_name);
    if (lv_xml_register_component_from_data(comp_name, xml.c_str()) != LV_RESULT_OK)
        return nullptr;
    lv_obj_t* root = fx.create_component(comp_name);
    if (!root)
        return nullptr;
    lv_obj_update_layout(root);
    return lv_obj_find_by_name(root, child_name);
}

int32_t line_height(const char* font_const) {
    const lv_font_t* font = theme_manager_get_font(font_const);
    REQUIRE(font != nullptr);
    return lv_font_get_line_height(font);
}

bool ends_with_dots(lv_obj_t* label) {
    const char* text = lv_label_get_text(label);
    const size_t len = text ? strlen(text) : 0;
    return len >= 3 && strcmp(text + len - 3, "...") == 0;
}

void settle(lv_obj_t* label) {
    lv_obj_update_layout(lv_obj_get_screen(label));
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "a dotted label's height cap and the ways out of it",
                 "[ui_text][one_line][max_lines][ui_button]") {
    struct Row {
        const char* tag;
        const char* attrs;
        const char* text;
        const char* font; ///< theme font the label must have, or nullptr for its own
        int lines;        ///< 0: wraps past one line
        int px;           ///< explicit height that wins, or 0
        bool dots;
    };
    const char* const dots = "width=\"100%\" long_mode=\"dots\"";
    const Row rows[] = {
        {"text_small", dots, kLongText, "font_small", 1, 0, true},
        {"text_body", "width=\"100%\" height=\"content\" long_mode=\"dots\"", kLongText,
         "font_body", 1, 0, true},
        {"text_small", "width=\"100%\" height=\"57\" long_mode=\"dots\"", kLongText, nullptr, 1, 57,
         true},
        {"text_small", "width=\"100%\" style_max_height=\"200\" long_mode=\"dots\"", kLongText,
         "font_small", 0, 0, false},
        {"text_small", "width=\"100%\" long_mode=\"dots\" max_lines=\"2\"", kLongText, "font_small",
         2, 0, true},
        {"text_small", "width=\"100%\" long_mode=\"dots\" max_lines=\"2\"", "Short", "font_small",
         1, 0, false},
        {"text_small", "width=\"100%\" long_mode=\"dots\" max_lines=\"0\"", kLongText, "font_small",
         1, 0, true},
        {"text_small", "width=\"100%\" height=\"57\" long_mode=\"dots\" max_lines=\"2\"", kLongText,
         nullptr, 2, 57, true},
        {"text_small",
         "width=\"100%\" long_mode=\"dots\" style_pad_top=\"5\" style_pad_bottom=\"3\"", kLongText,
         "font_small", 1, 0, true},
        {"text_button", "width=\"100%\" long_mode=\"dots\" max_lines=\"2\"", kLongText, nullptr, 2,
         0, true},
        {"ui_button", "width=\"90\" height=\"80\" long_mode=\"dots\"", kLongText, nullptr, 1, 0,
         true},
        {"text_small", "width=\"100%\" long_mode=\"wrap\"", kLongText, "font_small", 0, 0, false},
        {"text_small", "width=\"100%\" long_mode=\"scroll\"", kLongText, "font_small", -1, 0,
         false},
    };
    int index = 0;
    for (const Row& row : rows) {
        const std::string xml = std::string("<") + row.tag + " name=\"l\" " + row.attrs +
                                " text=\"" + row.text + "\"/>";
        CAPTURE(xml);
        const std::string component = "one_line_row_" + std::to_string(index++);
        lv_obj_t* label = build(*this, component.c_str(), xml, "l");
        REQUIRE(label != nullptr);
        if (!lv_obj_check_type(label, &lv_label_class)) {
            lv_obj_t* button = label;
            label = nullptr;
            for (uint32_t i = 0; i < lv_obj_get_child_count(button); ++i) {
                lv_obj_t* child = lv_obj_get_child(button, static_cast<int32_t>(i));
                if (lv_obj_check_type(child, &lv_label_class))
                    label = child;
            }
            REQUIRE(label != nullptr);
        }
        settle(label);

        const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
        REQUIRE(font != nullptr);
        const int32_t line = row.font ? line_height(row.font) : lv_font_get_line_height(font);
        const int32_t pad = lv_obj_get_style_space_top(label, LV_PART_MAIN) +
                            lv_obj_get_style_space_bottom(label, LV_PART_MAIN);
        if (row.px) {
            CHECK(lv_obj_get_height(label) == row.px);
            CHECK(lv_label_get_max_lines(label) == 0);
            continue;
        }
        if (row.lines > 0) {
            CHECK(lv_obj_get_height(label) ==
                  line * row.lines +
                      lv_obj_get_style_text_line_space(label, LV_PART_MAIN) * (row.lines - 1) +
                      pad);
        } else {
            // wrap and scroll are left at content height
            CHECK(lv_obj_get_style_height(label, LV_PART_MAIN) == LV_SIZE_CONTENT);
            if (row.lines == 0)
                CHECK(lv_obj_get_height(label) > line);
        }
        CHECK(ends_with_dots(label) == row.dots);
    }
}

TEST_CASE_METHOD(XMLTestFixture, "the one-line height follows a font and padding change",
                 "[ui_text][one_line]") {
    const std::string xml =
        std::string("<text_small name=\"l\" width=\"100%\" long_mode=\"dots\" text=\"") +
        kLongText + "\"/>";
    REQUIRE(line_height("font_heading") != line_height("font_small"));
    const lv_font_t* heading = theme_manager_get_font("font_heading");

    lv_obj_t* local = build(*this, "one_line_refont", xml, "l");
    REQUIRE(local != nullptr);
    lv_obj_set_style_text_font(local, heading, LV_PART_MAIN);
    settle(local);
    CHECK(lv_obj_get_height(local) == line_height("font_heading"));
    CHECK(ends_with_dots(local));
    lv_obj_set_style_pad_bottom(local, 6, LV_PART_MAIN);
    settle(local);
    CHECK(lv_obj_get_height(local) == line_height("font_heading") + 6);

    lv_obj_t* shared = build(*this, "one_line_reface", xml, "l");
    REQUIRE(shared != nullptr);
    helix::ui::apply_font_style(shared, heading);
    settle(shared);
    CHECK(lv_obj_get_height(shared) == line_height("font_heading"));
}
