// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The AMS panel built around whatever backend AmsState holds, with its unit's tray
// geometry read back, for cases that judge the laid-out unit view.

#pragma once

#include "ui_ams_detail.h"
#include "ui_ams_sidebar.h"
#include "ui_ams_slot.h"
#include "ui_endless_spool_arrows.h"
#include "ui_filament_path_canvas.h"
#include "ui_panel_ams.h"
#include "ui_spool_canvas.h"

#include "../test_fixtures.h"
#include "ams_state.h"
#include "ams_tray_projection.h"
#include "config.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "scoped_geometry.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

namespace helix::test {

/// Registers the AMS panel's components once per screen size.
inline void register_ams_xml_once() {
    static bool done = false;
    static int32_t registered_w = 0, registered_h = 0;
    lv_display_t* disp = lv_display_get_default();
    const int32_t w = lv_display_get_horizontal_resolution(disp);
    const int32_t h = lv_display_get_vertical_resolution(disp);
    // A component's constants resolve when it registers: one registered at another screen size
    // lays a later test's panel out for that size.
    if (done && w == registered_w && h == registered_h)
        return;
    registered_w = w;
    registered_h = h;
    if (!done) {
        ui_spool_canvas_register();
        ui_ams_slot_register();
        ui_filament_path_canvas_register();
        ui_endless_spool_arrows_register();
        helix::ui::AmsOperationSidebar::register_callbacks_static();
    }
    lv_xml_register_component_from_file("A:ui_xml/components/ams_unit_detail.xml");
    lv_xml_register_component_from_file("A:ui_xml/components/ams_loaded_card.xml");
    lv_xml_register_component_from_file("A:ui_xml/components/ams_environment_indicator.xml");
    lv_xml_register_component_from_file("A:ui_xml/components/ams_env_pill.xml");
    lv_xml_register_component_from_file("A:ui_xml/components/ams_sidebar.xml");
    lv_xml_register_component_from_file("A:ui_xml/ams_panel.xml");
    done = true;
}

/// The AMS panel over the backend a case has installed on AmsState.
class AmsTrayPanelHarness : public XMLTestFixture {
  public:
    ~AmsTrayPanelHarness() override {
        if (panel_) {
            panel_->on_deactivate(DeactivateReason::NavigateAway);
            panel_->clear_panel_reference();
        }
        if (panel_obj_)
            lv_obj_delete(panel_obj_);
        process_lvgl(10);
        AmsState::instance().set_backend(nullptr);
        helix::Config::get_instance()->set<std::string>("/ams/spool_style", "3d");
    }

    /// Lays the panel out over AmsState's backend and reads its tray back: a tool changer
    /// has no housing and flat spools stand in none, so neither has a tray.
    void build_panel(bool tool_changer) {
        AmsState::instance().init_subjects(true);
        AmsState::instance().sync_from_backend();
        register_ams_xml_once();
        panel_ = std::make_unique<AmsPanel>(state(), &api());
        panel_->init_subjects();
        lv_obj_t* parent = host_ ? host_ : test_screen();
        panel_obj_ = static_cast<lv_obj_t*>(lv_xml_create(parent, "ams_panel", nullptr));
        REQUIRE(panel_obj_ != nullptr);
        panel_->setup(panel_obj_, test_screen());
        panel_->on_activate();
        lv_obj_update_layout(test_screen());
        process_lvgl(50);
        panel_->refresh_slots();
        process_lvgl(20);
        lv_obj_update_layout(test_screen());

        container_ = lv_obj_find_by_name(panel_obj_, "slot_container");
        slot_grid_ = lv_obj_find_by_name(panel_obj_, "slot_grid");
        REQUIRE(container_ != nullptr);
        REQUIRE(slot_grid_ != nullptr);
        lv_area_t c;
        lv_obj_get_coords(container_, &c);
        origin_ = {c.x1, c.y1};
        REQUIRE(helix::ui::ams_detail_tray_geometry(box_, lid_, lid_h_, half_) !=
                (tool_changer || flat_));
    }

    lv_obj_t* slot(int i) const {
        return lv_obj_get_child(slot_grid_, i);
    }

    bool flat_ = false;
    std::unique_ptr<AmsPanel> panel_;
    lv_obj_t* panel_obj_ = nullptr;
    /// Where build_panel() puts the panel; the screen when null.
    lv_obj_t* host_ = nullptr;
    std::unique_ptr<ScopedGeometry> geometry_; ///< the screen a case sized, if any
    lv_obj_t* container_ = nullptr;
    lv_obj_t* slot_grid_ = nullptr;
    lv_point_t origin_{};
    helix::ui::tray::TrayBox box_{};
    helix::ui::tray::LidMode lid_ = helix::ui::tray::LidMode::None;
    float lid_h_ = 0;
    float half_ = 0;
};

} // namespace helix::test
