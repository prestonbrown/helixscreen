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

} // namespace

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
