// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_hardware_health.h
 * @brief Hardware Health overlay - the printer's hardware inventory
 *
 * Rows, from the last validation result:
 * - Critical: core hardware missing (no extruder)
 * - Not found: hardware in use or accepted that discovery no longer reports
 * - New: hardware never answered; each row offers the setup step for its kind
 * - All hardware: every other row, with its state
 *
 * Each row's buttons come from inventory::row_actions(): Set up opens the kind's
 * settings page, Ignore silences it, Watch undoes Ignore, and an extruder can be
 * marked Not a tool (or back), which offers a restart since discovery reads the mark.
 *
 * @pattern Overlay (lazy init, dynamic row creation)
 * @threading Main thread only
 *
 * @see HardwareValidator for validation logic
 * @see hardware_inventory.h for the states and the row decision
 */

#pragma once

#include "ui_widget_ref.h"

#include "core/static_panel_registry.h"
#include "hardware_inventory.h"
#include "lvgl/lvgl.h"
#include "overlay_base.h"

#include <memory>
#include <string>
#include <vector>

namespace helix {
class PrinterState;
}

namespace helix::settings {

/**
 * @class HardwareHealthOverlay
 * @brief Overlay listing the hardware inventory with each row's actions
 *
 * ## Usage:
 *
 * @code
 * auto& overlay = helix::settings::get_hardware_health_overlay();
 * overlay.set_printer_state(&printer_state);
 * overlay.show(parent_screen);  // Creates overlay if needed, shows; on_activate populates rows
 * @endcode
 *
 * ## Rows
 *
 * Each row is a hardware_issue_row created with lv_xml_create(). Both buttons carry
 * the row's index into rows_ as event user_data.
 */
class HardwareHealthOverlay : public OverlayBase {
  public:
    const char* get_name() const override {
        return "Hardware Health";
    }
    const char* xml_component() const override {
        return "hardware_health_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }

    void on_activate() override;

    /// Closes any open dialog.
    void on_deactivating(DeactivateReason reason) override;

    void register_callbacks() override;

    void set_printer_state(PrinterState* printer_state) {
        printer_state_ = printer_state;
    }

    bool is_created() const {
        return overlay_root_ != nullptr;
    }

    /// Run row @p index's primary (@p primary) or secondary button.
    void handle_row_action(size_t index, bool primary);

  private:
    /// Rebuild every list from the cached validation result.
    void populate_hardware_issues();

    /// Store @p state for @p name, re-validate and rebuild the lists.
    void set_state(const std::string& name, inventory::Stored state);

    /// Open the settings page that gives @p kind a role.
    void open_setup_step(inventory::Kind kind);

    /// Ask whether extruder @p name is a tool, or confirm marking it Not a tool.
    void confirm_not_a_tool(const std::string& name, bool ask);

    /// The Not a tool mark takes effect at the next discovery: offer a restart.
    void offer_restart();

    void close_dialog();

    static void on_row_button(lv_event_t* e, bool primary);

    PrinterState* printer_state_{nullptr};

    /// Each row's inventory item, indexed by the row's `index` prop
    std::vector<inventory::Item> rows_;

    /// Whether the rows' extruders may be marked Not a tool, from the same result
    bool not_a_tool_applies_ = false;

    /// The one dialog this overlay may have open; nulls itself when the dialog dies
    helix::ui::WidgetRef dialog_;
};

inline HardwareHealthOverlay& get_hardware_health_overlay() {
    return lazy_global<HardwareHealthOverlay>("HardwareHealthOverlay");
}

} // namespace helix::settings
