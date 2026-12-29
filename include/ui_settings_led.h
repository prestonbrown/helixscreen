// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_led.h
 * @brief LED Settings overlay - startup preference, auto state, macro devices
 *
 * This overlay allows users to configure:
 * - LED on at start preference
 * - Automatic LED state control (color changes based on printer state)
 * - View auto-detected macro LED devices
 *
 * @pattern Overlay (lazy init)
 * @threading Main thread only
 *
 * @see LedController for LED config persistence
 * @see LedAutoState for automatic state control
 */

#pragma once

#include "ui_dropdown_subjects.h"

#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "helix/xml/indexed_subject_pool.h"
#include "led/idle_timer_picker.h"
#include "led/led_auto_state.h"
#include "lvgl/lvgl.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"

#include <string>
#include <utility>
#include <vector>

namespace helix::settings {

/// A printer state Automatic LED Control maps: its key and the row's English label.
struct LedStateRow {
    const char* key;
    const char* label;
};
/// The state rows LED Settings lists, in order.
const std::vector<LedStateRow>& led_state_rows();

/// The action types a state may take now, in the dropdown's order: off and brightness
/// always; color, effect, WLED preset and macro where the devices it applies to can.
std::vector<std::string> led_action_types();

/// What a state does, as its row shows it. A color on lights that have none only sets their
/// brightness, so it reads as brightness there.
helix::led::LedStateAction led_shown_action(const std::string& state_key,
                                            const std::vector<std::string>& types);

/// The dropdown's English label for an action type ("" for none).
const char* led_action_label(const std::string& type);

/// What a state row's macro dropdown offers: each configured macro device's label, and the
/// G-code a pick stores (its on macro, else its toggle macro).
std::vector<std::pair<std::string, std::string>> led_auto_macro_choices();

/// A macro device as the editor's Save checks it: the name trimmed in place; nullptr when
/// it may be saved, else the refusal as an English key.
const char* check_macro_device(helix::led::LedMacroInfo& device);

/// What LED Settings' rows run, on the screen and from a browser. Each saves; a caller
/// other than the page itself calls LedSettingsOverlay::refresh() after.
void apply_led_on_at_start(bool on);
void apply_keep_light_after_failure(bool on);
void apply_startup_brightness(int percent);
void apply_led_auto_enabled(bool on);
void apply_led_auto_strips(const std::vector<std::string>& ids);
void apply_led_auto_mapping(const std::string& state_key, const helix::led::LedStateAction& action);
/// The two above without evaluating Automatic LED Control: a caller storing several parts
/// evaluates once after the last.
void store_led_auto_strips(const std::vector<std::string>& ids);
void store_led_auto_mapping(const std::string& state_key, const helix::led::LedStateAction& action);
/// The whole list of macro devices, as the editor's Save and Delete store it. A device no
/// longer listed leaves Automatic LED Control's targets.
void apply_macro_devices(const std::vector<helix::led::LedMacroInfo>& devices);
/// The stored macro devices: the editor's unsaved new device is not one.
std::vector<helix::led::LedMacroInfo> saved_macro_devices();

/**
 * @class LedSettingsOverlay
 * @brief Overlay for configuring LED-related settings
 *
 * ## Usage:
 *
 * @code
 * auto& overlay = helix::settings::get_led_settings_overlay();
 * overlay.show(parent_screen);
 * @endcode
 */
class LedSettingsOverlay : public OverlayBase {
    // Test access for exercising private handlers (macro deletion, chip clicks).
    friend class LedSettingsOverlayTestAccess;

  public:
    ~LedSettingsOverlay() override;

    //
    // OverlayBase Interface
    //

    void init_subjects() override;
    void register_callbacks() override;

    const char* get_name() const override {
        return "LED Settings";
    }
    const char* xml_component() const override {
        return "led_settings_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }

    void on_activate() override;
    /// Leaving the overlay drops unsaved macro edits: the form closes and a
    /// device added but never saved is removed.
    void on_dismissed() override;

    bool is_created() const {
        return overlay_root_ != nullptr;
    }

    /// Shows the stored settings again, when the page is built: a change made elsewhere.
    void refresh();

    /// True while a macro device's edit form is open: its Save writes by list index.
    bool editing_macro_device() const {
        return overlay_root_ != nullptr && editing_macro_index_ >= 0;
    }

    //
    // Event Handlers (called by the XML callback lambdas)
    //

    void handle_led_on_at_start_changed(bool enabled);
    void handle_startup_brightness_changed(int value);
    void handle_startup_brightness_commit(int value);
    void handle_auto_state_changed(bool enabled);
    void handle_add_macro_device();
    void handle_edit_macro_device(int index);
    void handle_delete_macro_device(int index);
    void handle_save_macro_device(int index);
    /// The "Turn off when idle" dropdown picked row @p index.
    void handle_idle_timer_changed(int index);

  private:
    //
    // Internal Methods
    //

    void init_led_on_at_start_toggle();
    void init_keep_light_toggle();
    void init_auto_state_toggle();
    /// Shows the firmware's idle light timer in its row: hidden until the printer reports one.
    void sync_idle_timer_row();
    void discard_unsaved_macro_entry();
    void populate_macro_devices();
    void populate_macro_devices_impl();
    /// Fill the draft subjects the edit form binds from device @p index.
    void load_macro_draft(int index);
    void handle_add_macro_preset();
    void handle_remove_macro_preset(int preset_index);
    void populate_led_chips();
    void populate_led_chips_impl();
    void handle_led_chip_clicked(const std::string& led_name);
    /// Publishes each Applies-to chip's led_applies_to_sel_<i> from the current targets.
    void sync_led_chip_selection();
    /// The strip each Applies-to chip stands for, by the chip's index.
    std::vector<std::string> chip_strip_ids_;
    /// led_applies_to_sel_<i>: 1 while chip_strip_ids_[i] is an Automatic LED Control target.
    helix::xml::IndexedSubjectPool chip_selected_pool_{"led_applies_to_sel",
                                                       helix::xml::IndexedSubjectPool::Type::Int};

    // Auto-state mapping editor
    void populate_auto_state_rows();
    /// Publish row @p row's action into its led_auto_*_<row> subjects.
    void publish_auto_state_row(size_t row, const helix::led::LedStateAction& action);
    void handle_action_type_changed(const std::string& state_key, int dropdown_index);
    void handle_brightness_changed(const std::string& state_key, int value);
    void handle_color_selected(const std::string& state_key, uint32_t color);
    void handle_color_swatch_clicked(lv_obj_t* swatch, int preset_index);
    void publish_auto_color_presets();
    void handle_effect_selected(const std::string& state_key, const std::string& name);
    void handle_wled_preset_selected(const std::string& state_key, int preset_id);
    void handle_macro_selected(const std::string& state_key, const std::string& gcode);

    // Auto-state editor state
    SubjectManager subjects_;
    helix::Subject auto_state_enabled_subject_{};
    helix::Subject led_on_at_start_subject_{};
    helix::Subject startup_brightness_subject_{}; ///< percent, the slider row's readout
    helix::Subject keep_light_subject_{};
    helix::Subject idle_timer_visible_{};
    helix::Subject idle_timer_options_{};
    char idle_timer_options_buf_[256]{};
    helix::Subject idle_timer_selected_{};
    helix::light_hold::IdlePicker idle_picker_;
    ObserverGuard idle_timer_observer_;
    helix::Subject print_macros_drive_leds_subject_{};
    /// The colour presets every auto-state row's swatches show
    /// (led_auto_color_swatches.xml), and which one each row has picked.
    helix::Subject auto_preset_count_{};
    helix::xml::IndexedSubjectPool auto_preset_color_pool_{
        "led_auto_preset_color", helix::xml::IndexedSubjectPool::Type::Color};
    /// One per kStateRows entry: the preset index ringed, or -1.
    helix::xml::IndexedSubjectPool auto_color_selected_pool_{
        "led_auto_color_sel", helix::xml::IndexedSubjectPool::Type::Int};
    /// One per kStateRows entry: 1 while its action has a detail panel to show.
    helix::xml::IndexedSubjectPool auto_detail_shown_pool_{
        "led_auto_detail_shown", helix::xml::IndexedSubjectPool::Type::Int};
    /// The macro device being edited, as led_macro_edit_form.xml binds it. Save
    /// writes it back to LedController; nothing else does.
    helix::Subject macro_draft_name_{};
    char macro_draft_name_buf_[64]{};
    helix::Subject macro_draft_type_{}; ///< MacroLedType's row in the type dropdown
    helix::Subject macro_draft_on_sel_{};
    helix::Subject macro_draft_off_sel_{};
    helix::Subject macro_draft_toggle_sel_{};
    helix::Subject macro_draft_on_text_{};
    char macro_draft_on_text_buf_[64]{};
    helix::Subject macro_draft_off_text_{};
    char macro_draft_off_text_buf_[64]{};
    helix::Subject macro_draft_toggle_text_{};
    char macro_draft_toggle_text_buf_[64]{};
    helix::Subject macro_draft_preset_count_{};
    helix::xml::IndexedSubjectPool macro_draft_preset_sel_pool_{
        "led_macro_draft_preset_sel", helix::xml::IndexedSubjectPool::Type::Int};
    helix::xml::IndexedSubjectPool macro_draft_preset_text_pool_{
        "led_macro_draft_preset_text", helix::xml::IndexedSubjectPool::Type::String};
    /// Detected LED macros plus "Custom...", one per line: every macro field's options.
    helix::Subject macro_field_options_{};
    helix::ui::SizedOptions macro_field_options_buf_;
    helix::Subject macro_count_{};
    helix::Subject macro_discovered_count_{};
    /// Automatic LED Control's rows (led_auto_state_row.xml), one slot per
    /// kStateRows entry: the action dropdown's row, which controls show, and
    /// each control's value.
    helix::xml::IndexedSubjectPool auto_action_pool_{"led_auto_action",
                                                     helix::xml::IndexedSubjectPool::Type::Int};
    helix::xml::IndexedSubjectPool auto_kind_pool_{"led_auto_kind",
                                                   helix::xml::IndexedSubjectPool::Type::Int};
    helix::xml::IndexedSubjectPool auto_brightness_pool_{"led_auto_brightness",
                                                         helix::xml::IndexedSubjectPool::Type::Int};
    helix::xml::IndexedSubjectPool auto_effect_sel_pool_{"led_auto_effect_sel",
                                                         helix::xml::IndexedSubjectPool::Type::Int};
    helix::xml::IndexedSubjectPool auto_wled_pool_{"led_auto_wled",
                                                   helix::xml::IndexedSubjectPool::Type::Int};
    helix::xml::IndexedSubjectPool auto_wled_label_pool_{
        "led_auto_wled_label", helix::xml::IndexedSubjectPool::Type::String};
    helix::xml::IndexedSubjectPool auto_macro_sel_pool_{"led_auto_macro_sel",
                                                        helix::xml::IndexedSubjectPool::Type::Int};
    helix::Subject auto_action_options_{};
    char auto_action_options_buf_[256]{};
    helix::Subject auto_effect_options_{};
    char auto_effect_options_buf_[2048]{};
    helix::Subject auto_effect_count_{};
    helix::Subject auto_macro_options_{};
    helix::ui::SizedOptions auto_macro_options_buf_;
    helix::Subject auto_macro_count_{};
    std::vector<std::string> action_type_options_; // Maps dropdown index to action type string
    int editing_macro_index_ = -1;                 // -1 = no macro device being edited
};

inline LedSettingsOverlay& get_led_settings_overlay() {
    return lazy_global<LedSettingsOverlay>("LedSettingsOverlay");
}

} // namespace helix::settings
