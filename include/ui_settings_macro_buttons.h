// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_macro_buttons.h
 * @brief Macro Buttons overlay - configures quick action buttons and standard macro slots
 *
 * This overlay allows users to configure:
 * - Quick Buttons: Assign a standard macro slot, or the light toggle, to each of
 *   the four quick action buttons
 * - Standard Macros: Override auto-detected macros for each operation slot
 *
 * Standard Macro Slots:
 * - LoadFilament, UnloadFilament, Purge
 * - Pause, Resume, Cancel
 * - BedMesh, BedLevel, CleanNozzle, HeatSoak, ParkToolhead
 *
 * @pattern Overlay (lazy init)
 * @threading Main thread only
 *
 * @see StandardMacros for macro slot management
 * @see Config for persistence
 */

#pragma once

#include "core/static_panel_registry.h"
#include "overlay_base.h"
#include "standard_macros.h"

#include <functional>
#include <string>
#include <vector>

namespace helix::settings {

/// The printer's discovered gcode_macros, sorted; empty when not connected.
std::vector<std::string> sorted_printer_macros();

/**
 * @brief The macro pickers' lists and selections, as subjects the rows bind.
 *
 * `macro_quick_options` is the four Quick Button pickers' list ("(Empty)", the standard
 * slots, the light) and `macro_quick_<n>_selected` each one's index. Per standard slot,
 * `macro_slot_<slot_name>_options` is its list (the automatic entry, then the printer's
 * macros) and `macro_slot_<slot_name>_selected` the index of its configured macro.
 * `macro_paused_options` is the two paused-menu pickers' list and
 * `macro_paused_<n>_selected` each one's index.
 * Created on first use: the overlays that bind them and Web Setup call this first.
 */
void init_macro_choice_subjects();

/// Fills every macro picker's list and selection from StandardMacros, the stored quick
/// buttons and the printer's macros, in the current language. A list that did not change
/// is not set again; a selection is always re-sent, so a dropdown that moved without a
/// change follows it back.
void publish_macro_choices();

/// What a Quick Button picker's change runs, on the screen and from a browser: stores the
/// slot @p index names (0 empty, then the standard slots, then the light) for @p button
/// (0-3), then publishes.
void apply_quick_button_pick(size_t button, int index);

/// What a standard macro picker's change runs, on the screen and from a browser: index 0
/// clears the slot's configured macro (the automatic entry), index i sets the (i-1)th macro
/// of the list last published for @p slot. Then publishes. An index past that list changes
/// nothing.
void apply_standard_macro_pick(StandardMacroSlot slot, int index);

/// Puts a setting back as it was saved; false when that is no longer possible.
using MacroRestore = std::function<bool()>;

/// What a paused-menu macro picker's change runs, on the screen and from a browser:
/// index 0 clears picker @p i (0-1), index k stores the (k-1)th pickable macro, for
/// the active printer. Then publishes.
void apply_paused_macro_pick(size_t i, int index);

/// The macro picked for paused-menu picker @p i: the restore stores it again.
MacroRestore save_paused_macro(size_t i);

/// The stored value of Quick Button @p button, or its absence: the restore writes the value
/// back, or removes the key so the default (and the light's fill) applies again.
MacroRestore save_quick_button(size_t button);

/// The macro configured for @p slot, by name: the restore sets it again, or reports false
/// when the printer no longer lists it.
MacroRestore save_standard_macro(StandardMacroSlot slot);

/**
 * @class MacroButtonsOverlay
 * @brief Overlay for configuring quick action buttons and standard macro slots
 *
 * This overlay provides dropdowns for:
 * - Quick Buttons 1-4: Select which StandardMacroSlot (or the light) to trigger
 * - Standard Slots (11 rows): Select which printer macro to use for each operation
 *
 * ## State Management:
 *
 * Quick buttons are stored in Config at /standard_macros/quick_button_1 to _4
 * (kQuickButtonKeys).
 * Standard macros are managed by the StandardMacros singleton.
 *
 * ## Usage:
 *
 * @code
 * auto& overlay = helix::settings::get_macro_buttons_overlay();
 * overlay.show(parent_screen);  // Creates overlay if needed, publishes the lists, shows
 * @endcode
 */
class MacroButtonsOverlay : public OverlayBase {
  public:
    const char* get_name() const override {
        return "Macro Buttons";
    }
    const char* xml_component() const override {
        return "macro_buttons_overlay";
    }
    /// Freed on close, or kept for a fast reopen (OverlayRetention).
    bool destroy_on_close() const override {
        return true;
    }

    /**
     * @brief Register event callbacks with lv_xml system
     *
     * Registers callbacks for:
     * - on_quick_button_1_changed through on_quick_button_4_changed
     * - on_load_filament_changed, on_unload_filament_changed, etc.
     */
    void register_callbacks() override;

    /// The pickers bind the macro choice subjects.
    void init_subjects() override;

    /// Publishes the pickers' lists: the printer's macros may have changed since.
    void on_activate() override;

    //
    // Event Handlers
    //

    /**
     * @brief Convert dropdown index to slot name for quick buttons
     * @param index Dropdown index (0 = Empty, 1+ = slots)
     * @return Slot name or empty string
     */
    static std::string quick_button_index_to_slot_name(int index);
};

/**
 * @brief Global instance accessor
 *
 * Creates the overlay on first access and registers it for cleanup
 * with StaticPanelRegistry.
 *
 * @return Reference to singleton MacroButtonsOverlay
 */
inline MacroButtonsOverlay& get_macro_buttons_overlay() {
    return lazy_global<MacroButtonsOverlay>("MacroButtonsOverlay");
}

} // namespace helix::settings
