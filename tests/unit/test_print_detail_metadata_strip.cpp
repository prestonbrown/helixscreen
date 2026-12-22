// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The print file detail view's metadata strip, driven through the real
// PrintSelectPanel: the panel owns the selected file's subjects the strip binds.

#include "ui_panel_print_select.h"
#include "ui_print_select_detail_view.h"

#include "../test_helpers/print_select_panel_fixture.h"
#include "../test_helpers/print_select_panel_test_access.h"
#include "lvgl.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Holds the strip in its full landscape form (above micro) for the test's span.
class FullStrip {
  public:
    FullStrip()
        : bp_(lv_xml_get_subject(nullptr, "ui_breakpoint")),
          portrait_(lv_xml_get_subject(nullptr, "ui_is_portrait")) {
        REQUIRE(bp_ != nullptr);
        REQUIRE(portrait_ != nullptr);
        real_bp_ = lv_subject_get_int(bp_);
        real_portrait_ = lv_subject_get_int(portrait_);
        lv_subject_set_int(bp_, 3);
        lv_subject_set_int(portrait_, 0);
    }
    ~FullStrip() {
        lv_subject_set_int(bp_, real_bp_);
        lv_subject_set_int(portrait_, real_portrait_);
    }

  private:
    lv_subject_t* bp_;
    lv_subject_t* portrait_;
    int32_t real_bp_ = 0;
    int32_t real_portrait_ = 0;
};

lv_obj_t* detail_root(PrintSelectPanel& panel) {
    helix::ui::PrintSelectDetailView* view = PrintSelectPanelTestAccess::detail_view(panel);
    REQUIRE(view != nullptr);
    lv_obj_t* const root = view->get_widget();
    REQUIRE(root != nullptr);
    return root;
}

bool inside(lv_obj_t* outer, lv_obj_t* inner) {
    lv_area_t o;
    lv_area_t i;
    lv_obj_get_coords(outer, &o);
    lv_obj_get_coords(inner, &i);
    return i.x1 >= o.x1 && i.x2 <= o.x2 && i.y1 >= o.y1 && i.y2 <= o.y2;
}

} // namespace

TEST_CASE_METHOD(PrintSelectPanelFixture,
                 "The material stat shows a named material only where the Filaments card does not",
                 "[print_select][detail][metadata_strip]") {
    FullStrip full;
    panel_->set_selected_file("cube.gcode", "", "1h", "10 g", 50, "10 mm", 0.2, "PLA");
    drain();
    lv_obj_t* const material = lv_obj_find_by_name(detail_root(*panel_), "detail_stat_material");
    REQUIRE(material != nullptr);
    lv_subject_t* const card = lv_xml_get_subject(nullptr, "filament_mapping_visible");
    REQUIRE(card != nullptr);

    lv_subject_set_int(card, 0);
    CHECK_FALSE(lv_obj_is_hidden(material));
    lv_subject_set_int(card, 1);
    CHECK(lv_obj_is_hidden(material));

    // A file that names no material (a USB file, no metadata) shows no bare icon.
    lv_subject_set_int(card, 0);
    panel_->set_selected_file("usb.gcode", "", "--", "--", 0, "--", 0.0, "");
    drain();
    CHECK(lv_obj_is_hidden(material));
    panel_->set_selected_file("cube.gcode", "", "1h", "10 g", 50, "10 mm", 0.2, "PETG");
    drain();
    CHECK_FALSE(lv_obj_is_hidden(material));
}
