// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_filament_catalog_picker.h"

#include "lvgl.h"

namespace helix::ui {

// Test-only accessor for FilamentCatalogPickerOverlay's selection state (now
// delegated to the embedded FilamentCatalogSelector).
struct FilamentPickerTestAccess {
    static void select_first_product(FilamentCatalogPickerOverlay& m) {
        m.selector_.select_first_product_for_test();
    }

    // Taps the product row named @p product_id, as a finger does.
    static void tap_row(FilamentCatalogPickerOverlay& m, const std::string& product_id) {
        lv_obj_t* row = lv_obj_find_by_name(m.get_root(), product_id.c_str());
        if (row)
            lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    }

    static std::string highlighted_id(const FilamentCatalogPickerOverlay& m) {
        const auto* ef = m.selector_.highlighted();
        return ef ? ef->id : std::string();
    }

    static std::string type_options(const FilamentCatalogPickerOverlay& m) {
        return m.selector_.type_options();
    }

    // The row that opens the preset material's macro setting. It is hidden
    // unless a preset-editing caller set a macro callback before show().
    static lv_obj_t* macro_row(const FilamentCatalogPickerOverlay& m) {
        return lv_obj_find_by_name(m.get_root(), "preheat_macro_row");
    }

    // Presses the row the way a tap does.
    static void press_macro(FilamentCatalogPickerOverlay& m) {
        lv_obj_send_event(macro_row(m), LV_EVENT_CLICKED, nullptr);
    }
};

} // namespace helix::ui
