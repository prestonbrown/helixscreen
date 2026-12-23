// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_panel_controls.h"

#include "../lvgl_ui_test_fixture.h"
#include "core/update_queue.h"

#include "../catch_amalgamated.hpp"

/// A ControlsPanel with no printer API, built from its XML the way production builds it.
class ControlsPanelFixture : public LVGLUITestFixture {
  public:
    ControlsPanelFixture() : panel(state(), nullptr) {}

    ~ControlsPanelFixture() override {
        if (panel_obj) {
            panel.on_deactivate(DeactivateReason::NavigateAway);
            lv_obj_delete(panel_obj);
            panel_obj = nullptr;
        }
        helix::ui::UpdateQueue::instance().drain();
        panel.deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
    }

    void build() {
        panel.init_subjects();
        panel_obj = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "controls_panel", nullptr));
        REQUIRE(panel_obj != nullptr);
        panel.setup(panel_obj, test_screen());
        lv_obj_update_layout(test_screen());
        process_lvgl(20);
        settle();
    }

    /// The panel's observers no-op until it is active.
    void build_and_activate() {
        build();
        panel.on_activate();
        settle();
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
        lv_obj_update_layout(test_screen());
    }

    lv_obj_t* named(const char* name, lv_obj_t* root = nullptr) {
        lv_obj_t* obj = lv_obj_find_by_name(root ? root : panel_obj, name);
        REQUIRE(obj != nullptr);
        return obj;
    }

    /// Whether the named widget or anything above it is hidden.
    bool hidden_in_panel(const char* name) {
        for (lv_obj_t* obj = named(name); obj && obj != panel_obj; obj = lv_obj_get_parent(obj)) {
            if (lv_obj_is_hidden(obj)) {
                return true;
            }
        }
        return false;
    }

    ControlsPanel panel;
    lv_obj_t* panel_obj = nullptr;
};
