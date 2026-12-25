// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_filament_mapping_overlay.h"
#include "ui_nav.h"

#include "../ui_test_utils.h"

/**
 * @brief Friend access to FilamentMappingOverlay's toggle and confirm paths.
 *
 * Both are reachable in production only from an LVGL callback — the toggle from
 * the switch's VALUE_CHANGED, confirm from the header action — and neither
 * touches a widget on the way in. Driving them directly is the point: the unit
 * under test is what the pair does to the PERSISTED auto-color preference, and
 * clicking a switch through the widget tree would test LVGL's event routing
 * instead of the revert.
 */
class FilamentMappingOverlayTestAccess {
  public:
    static void toggle(helix::ui::FilamentMappingOverlay& modal, bool auto_color) {
        modal.on_toggle_changed(auto_color);
    }

    /// The Cancel button: the page pops with nothing confirmed.
    static void cancel(helix::ui::FilamentMappingOverlay& page) {
        helix::ui::UpdateQueue::instance().drain(); // a page takes taps once its push has run
        lv_obj_send_event(lv_obj_find_by_name(page.get_root(), "btn_mapping_cancel"),
                          LV_EVENT_CLICKED, nullptr);
        UITest::advance_ms(400);
    }

    static void ok(helix::ui::FilamentMappingOverlay& modal) {
        modal.confirm();
        UITest::advance_ms(400);
    }

    /// The text one remap row shows for its mapped position.
    static std::string slot_display_text(const helix::ui::FilamentMappingOverlay& modal,
                                         const helix::ToolMapping& mapping) {
        return modal.get_slot_display_text(mapping);
    }

    /// Deliver a slot-picker result the way the picker's own callback does.
    /// Production reaches this only from an LVGL context menu, and the unit
    /// under test is what a hand-picked lane does to the mapping - not how the
    /// menu was dismissed.
    static void select_slot(helix::ui::FilamentMappingOverlay& modal, int tool_index,
                            const helix::ui::FilamentSlotPicker::Selection& selection) {
        modal.on_slot_selected(tool_index, selection);
    }
};
