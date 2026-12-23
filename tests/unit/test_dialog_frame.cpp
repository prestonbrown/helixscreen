// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_dialog_frame.cpp
 * @brief dialog_frame: the shared modal card every dialog extends.
 *
 * A dialog's own widgets land in the body, its buttons in the footer, the icon
 * sits before the title in the header, and a body taller than #dialog_content_max scrolls inside
 * the card. modal_dialog (modal_confirm's card) is built on the frame.
 */

#include "ui_icon_codepoints.h"
#include "ui_modal.h"
#include "ui_print_completion_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_geometry.h"
#include "core/data_root_resolver.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "notice.h"
#include "printer_state.h"
#include "theme_manager.h"

#include <algorithm>
#include <cstring>
#include <string>

#include "../catch_amalgamated.hpp"

using ::ModalSeverity;

namespace {

bool is_ancestor(lv_obj_t* ancestor, lv_obj_t* obj) {
    for (lv_obj_t* p = obj; p != nullptr; p = lv_obj_get_parent(p)) {
        if (p == ancestor)
            return true;
    }
    return false;
}

/// The visible labels under @p root whose text is @p icon's glyph.
int visible_glyphs(lv_obj_t* root, const char* icon) {
    const char* glyph = helix::ui::icon::lookup_codepoint(icon);
    REQUIRE(glyph != nullptr);
    int found = 0;
    const uint32_t n = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < n; ++i) {
        lv_obj_t* child = lv_obj_get_child(root, static_cast<int32_t>(i));
        if (lv_obj_is_hidden(child))
            continue;
        if (lv_obj_check_type(child, &lv_label_class) &&
            std::strcmp(lv_label_get_text(child), glyph) == 0)
            ++found;
        found += visible_glyphs(child, icon);
    }
    return found;
}

void register_test_dialog() {
    static bool registered = false;
    if (registered)
        return;
    REQUIRE(lv_xml_register_component_from_data(
                "dialog_frame_test_dialog",
                "<component>"
                "<api><prop name=\"icon\" type=\"string\" default=\"\"/></api>"
                "<view extends=\"dialog_frame\" title=\"Rename\" icon=\"$icon\" "
                "icon_variant=\"warning\">"
                "<text_body name=\"body_line\" text=\"Body\"/>"
                "<dialog_frame-footer>"
                "<modal_button_row primary_text=\"Save\"/>"
                "</dialog_frame-footer>"
                "</view>"
                "</component>") == LV_RESULT_OK);
    registered = true;
}

lv_obj_t* create_test_dialog(const char* icon) {
    register_test_dialog();
    const char* attrs[] = {"icon", icon, nullptr};
    auto* dlg = static_cast<lv_obj_t*>(
        lv_xml_create(lv_screen_active(), "dialog_frame_test_dialog", attrs));
    REQUIRE(dlg != nullptr);
    lv_obj_update_layout(dlg);
    return dlg;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "dialog_frame fills its title, icon, body and footer slots",
                 "[dialog_frame][xml]") {
    lv_obj_t* dlg = create_test_dialog("alert");

    lv_obj_t* body = lv_xml_component_get_slot(dlg, nullptr);
    lv_obj_t* footer = lv_xml_component_get_slot(dlg, "footer");
    REQUIRE(body != nullptr);
    REQUIRE(footer != nullptr);
    CHECK(body == lv_obj_find_by_name(dlg, "dialog_body"));

    lv_obj_t* line = lv_obj_find_by_name(dlg, "body_line");
    REQUIRE(line != nullptr);
    CHECK(lv_obj_get_parent(line) == body);

    lv_obj_t* save = lv_obj_find_by_name(dlg, "btn_primary");
    REQUIRE(save != nullptr);
    CHECK(is_ancestor(footer, save));
    CHECK_FALSE(is_ancestor(body, save));
    CHECK_FALSE(lv_obj_is_hidden(footer));

    lv_obj_t* title = lv_obj_find_by_name(dlg, "dialog_title");
    lv_obj_t* icon = lv_obj_find_by_name(dlg, "dialog_icon");
    REQUIRE(title != nullptr);
    REQUIRE(icon != nullptr);
    CHECK(std::string(lv_label_get_text(title)) == "Rename");
    CHECK_FALSE(lv_obj_is_hidden(icon));
    CHECK(visible_glyphs(dlg, "alert") == 1);

    // Icon, then title; header, body, footer from the top.
    lv_area_t icon_a, title_a, body_a, footer_a;
    lv_obj_get_coords(icon, &icon_a);
    lv_obj_get_coords(title, &title_a);
    lv_obj_get_coords(body, &body_a);
    lv_obj_get_coords(footer, &footer_a);
    CHECK(icon_a.x2 <= title_a.x1);
    CHECK(title_a.y2 <= body_a.y1);
    CHECK(body_a.y2 <= footer_a.y1);

    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(create_test_dialog(""), "dialog_icon")));
    auto* bare = static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "dialog_frame", nullptr));
    REQUIRE(bare != nullptr);
    CHECK(lv_obj_is_hidden(lv_xml_component_get_slot(bare, "footer")));
    CHECK(lv_obj_is_hidden(lv_xml_component_get_slot(bare, "header_extra")));
}

TEST_CASE_METHOD(LVGLUITestFixture, "dialog_frame caps the body and scrolls it",
                 "[dialog_frame][xml]") {
    lv_obj_t* dlg = create_test_dialog("");
    lv_obj_t* body = lv_xml_component_get_slot(dlg, nullptr);
    REQUIRE(body != nullptr);

    for (int i = 0; i < 60; ++i) {
        lv_obj_t* row = lv_obj_create(body);
        lv_obj_set_size(row, 50, 40);
    }
    lv_obj_update_layout(dlg);

    const int32_t cap = lv_obj_get_style_max_height(body, LV_PART_MAIN);
    CHECK(cap != LV_COORD_MAX);
    CHECK(lv_obj_get_height(body) <= cap);
    CHECK(lv_obj_is_scrollable(body));
    CHECK(lv_obj_get_scroll_bottom(body) > 0);

    // Fitted to the screen as the Modal system fits every dialog, the body is
    // the part that scrolls and the footer stays on the card and the screen.
    helix::ui::fit_dialog_to_screen(dlg);
    lv_obj_update_layout(dlg);
    CHECK(lv_obj_get_scroll_bottom(body) > 0);
    lv_area_t dlg_a, footer_a;
    lv_obj_get_coords(dlg, &dlg_a);
    lv_obj_get_coords(lv_xml_component_get_slot(dlg, "footer"), &footer_a);
    CHECK(footer_a.y1 > dlg_a.y1);
    CHECK(footer_a.y2 <= dlg_a.y2);
    CHECK(dlg_a.y2 < lv_obj_get_height(lv_screen_active()));
}

// The close X keeps its small glyph on the smallest screens, but its touch area
// reaches a full touch target, and a tap at the target's edge finds the X, not
// the title beside it.
TEST_CASE_METHOD(LVGLUITestFixture, "dialog_frame's close X takes a full touch target",
                 "[dialog_frame][xml]") {
    static bool registered = false;
    if (!registered) {
        REQUIRE(lv_xml_register_component_from_data(
                    "dialog_frame_test_close_dialog",
                    "<component><view extends=\"dialog_frame\" title=\"A long dialog title\" "
                    "icon=\"alert\" hide_close=\"false\">"
                    "<text_body text=\"Body\"/>"
                    "</view></component>") == LV_RESULT_OK);
        registered = true;
    }
    constexpr int32_t kTarget = 44;
    auto check_at = [](int32_t w, int32_t h) {
        helix::test::ScopedGeometry geometry(w, h);
        auto* dlg = static_cast<lv_obj_t*>(
            lv_xml_create(lv_screen_active(), "dialog_frame_test_close_dialog", nullptr));
        REQUIRE(dlg != nullptr);
        lv_obj_update_layout(lv_screen_active());
        lv_obj_t* close = lv_obj_find_by_name(dlg, "btn_close");
        REQUIRE(close != nullptr);
        REQUIRE_FALSE(lv_obj_is_hidden(close));

        lv_area_t btn;
        lv_obj_get_coords(close, &btn);
        CAPTURE(w, h, lv_area_get_width(&btn), lv_area_get_height(&btn));
        REQUIRE(lv_area_get_width(&btn) < kTarget);
        const int32_t cx = (btn.x1 + btn.x2) / 2;
        const int32_t cy = (btn.y1 + btn.y2) / 2;
        // Across, the full target. Up and down it reaches as far as the header
        // row it sits in; past that the tap belongs to the backdrop or the body.
        lv_area_t header;
        lv_obj_get_coords(lv_obj_find_by_name(dlg, "dialog_header"), &header);
        const int32_t half = kTarget / 2 - 1;
        lv_point_t points[] = {{cx - half, cy},
                               {cx + half, cy},
                               {cx, std::max(cy - half, header.y1)},
                               {cx, std::min(cy + half, header.y2)}};
        for (lv_point_t& p : points) {
            CAPTURE(p.x, p.y);
            CHECK(lv_indev_search_obj(lv_screen_active(), &p) == close);
        }
        lv_obj_delete(dlg);
    };
    SECTION("480x272") {
        check_at(480, 272);
    }
    SECTION("480x320") {
        check_at(480, 320);
    }
}

// The abort dialog's E-STOP is the way out of a cancel that hangs: on a
// 480x272 screen it sits whole on the card, with nothing to scroll to.
TEST_CASE_METHOD(LVGLUITestFixture, "the abort dialog shows its whole E-STOP at 480x272",
                 "[dialog_frame][xml][abort]") {
    helix::test::ScopedGeometry micro(480, 272);
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/abort_progress_modal.xml").c_str());
    auto* dlg =
        static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "abort_progress_modal", nullptr));
    REQUIRE(dlg != nullptr);
    lv_obj_update_layout(lv_screen_active());

    lv_obj_t* body = lv_obj_find_by_name(dlg, "dialog_body");
    lv_obj_t* estop = lv_obj_find_by_name(dlg, "abort_estop_btn");
    REQUIRE(body != nullptr);
    REQUIRE(estop != nullptr);
    CHECK(lv_obj_get_height(estop) >= theme_manager_get_spacing("modal_button_height"));
    CHECK(lv_obj_get_scroll_bottom(body) <= 0);
    lv_area_t body_a, estop_a;
    lv_obj_get_coords(body, &body_a);
    lv_obj_get_coords(estop, &estop_a);
    CAPTURE(lv_obj_get_height(body), estop_a.y1, estop_a.y2, body_a.y2);
    CHECK(estop_a.y2 <= body_a.y2);
    lv_obj_delete(dlg);
}

TEST_CASE_METHOD(LVGLUITestFixture, "modal_confirm draws the icon of its severity",
                 "[dialog_frame][modal]") {
    helix::ui::modal_init_subjects();
    struct Row {
        ModalSeverity severity;
        const char* icon;
    };
    const Row rows[] = {{ModalSeverity::Warning, "alert"}, {ModalSeverity::Error, "alert_octagon"}};
    for (const Row& row : rows) {
        CAPTURE(row.icon);
        lv_obj_t* dlg =
            helix::ui::modal_confirm("Careful", "Body", row.severity, "Go", nullptr, {});
        REQUIRE(dlg != nullptr);
        process_lvgl(50);
        for (const char* icon : {"alert", "alert_octagon", "info"}) {
            INFO(icon);
            CHECK(visible_glyphs(dlg, icon) == (std::string(icon) == row.icon ? 1 : 0));
        }
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "a failed print's completion dialog draws its icon in danger",
                 "[dialog_frame][print_completion]") {
    helix::init_print_completion_subjects();
    helix::publish_ui_request({.kind = helix::UiRequestKind::ShowPrintCompletion,
                               .code = static_cast<int>(helix::PrintJobState::ERROR),
                               .text = "benchy.gcode"});
    lv_obj_t* dlg = ModalStack::instance().top_dialog();
    REQUIRE(dlg != nullptr);
    lv_obj_t* icon = lv_obj_find_by_name(dlg, "dialog_icon");
    REQUIRE(icon != nullptr);
    CHECK(lv_color_eq(lv_obj_get_style_text_color(icon, LV_PART_MAIN),
                      theme_manager_get_color("danger")));
    helix::publish_ui_request({.kind = helix::UiRequestKind::DismissPrintCompletion});
}
