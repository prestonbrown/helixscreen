// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/ams_tray_panel_harness.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "src/ui/filament/ui_ams_detail_env_pill.h"
#include "src/ui/filament/ui_ams_detail_tray.h"

#include <lvgl/lvgl.h>

#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

class AmsEnvPillFrameFixture : public helix::test::AmsTrayPanelHarness {
  public:
    void build_with_reading() {
        auto mock = std::make_unique<AmsBackendMock>(4);
        mock->set_unit_model("", helix::PathTopology::HUB);
        mock->set_environment_mode("passive");
        REQUIRE(mock->start().success());
        AmsState::instance().set_backend(std::move(mock));
        build_panel(false);
    }

    /// The pill's place in the unit view it stands in.
    lv_point_t pill_in_view() const {
        lv_obj_t* pill = lv_obj_find_by_name(panel_obj_, "env_indicator");
        lv_obj_t* view = lv_obj_find_by_name(panel_obj_, "unit_detail");
        REQUIRE((pill && view));
        lv_area_t p, v;
        lv_obj_get_coords(pill, &p);
        lv_obj_get_coords(view, &v);
        return {p.x1 - v.x1, p.y1 - v.y1};
    }
};

} // namespace

TEST_CASE_METHOD(AmsEnvPillFrameFixture,
                 "AMS environment pill: a panel that moves after its layout carries the pill",
                 "[ams][tray][ui_integration]") {
    // The filament panel slides in: the tray can lay the unit out mid-slide, and a later
    // placement of the pill, once the panel has moved on, must stand it where the layout put it
    // in the unit view, not where that place was on screen.
    build_with_reading();
    lv_obj_t* pill = lv_obj_find_by_name(panel_obj_, "env_indicator");
    REQUIRE(pill != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(pill));
    REQUIRE(helix::ui::ams_tray::s_tray.env_pill.valid);
    const lv_point_t before = pill_in_view();

    lv_obj_set_x(panel_obj_, lv_obj_get_x(panel_obj_) + 70);
    lv_obj_update_layout(test_screen());
    helix::ui::ams_detail_layout::update_env_pill();
    lv_obj_update_layout(test_screen());

    const lv_point_t after = pill_in_view();
    CAPTURE(before.x, after.x, before.y, after.y);
    CHECK((after.x == before.x && after.y == before.y));
}
