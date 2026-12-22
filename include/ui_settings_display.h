// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_display.h
 * @brief Display settings overlay - brightness, dim, sleep, screensaver, rotation, UI scale
 *
 * @pattern Overlay (lazy init)
 * @threading Main thread only
 *
 * @see DisplaySettingsManager for persistence
 */

#pragma once

#include "core/static_panel_registry.h"
#include "overlay_base.h"
#include "screensaver_registry.h"

#include <vector>

namespace helix::settings {

class DisplaySettingsOverlay : public OverlayBase {
  public:
    const char* get_name() const override {
        return "Display";
    }
    const char* xml_component() const override {
        return "settings_display_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }

    void register_callbacks() override;
    void on_activate() override;

    /// populate_screensaver_row() on this overlay.
    void init_screensaver_dropdown();

    /// apply_screensaver_pick() on this overlay.
    void handle_screensaver_changed(int index);

  private:
    void init_display_rotation_dropdown();
};

inline DisplaySettingsOverlay& get_display_settings_overlay() {
    return lazy_global<DisplaySettingsOverlay>("DisplaySettingsOverlay");
}

// Rows Settings > Display shares with the setup wizard. Each helper takes the
// container that holds the rows (found by name), so both pages run the same code
// and pick from the same option lists; the callbacks are the overlay's.

/// Moves the brightness slider (row_brightness) to the stored brightness.
void select_brightness_slider(lv_obj_t* root);

/// Selects the stored dim timeout in row_display_dim and row_screensaver_after.
void select_dim_rows(lv_obj_t* root);

/// The dim-timeout option index those rows show for the stored timeout.
int display_dim_index();
/// What picking dim-timeout option @p index on either row does.
void apply_display_dim_index(int index);
/// The sleep-timeout option index row_display_sleep shows for the stored timeout.
int display_sleep_index();
/// What picking sleep-timeout option @p index does.
void apply_display_sleep_index(int index);

/// Selects the stored sleep timeout in row_display_sleep.
void select_sleep_row(lv_obj_t* root);

/// The explicit UI scale percentages a UI scale row offers after Automatic: the
/// steps that fit this display (fitting_ui_scale_percents()).
std::vector<int> ui_scale_percents();

/// Automatic as a percentage of the device's normal size, so a phone at its
/// density's own size reads "Automatic (100%)".
int auto_ui_scale_percent(double auto_scale, double layout_factor);

/// The explicit steps a device with @p layout_factor offers: those whose effective
/// scale (DisplayMetrics::setting_scale()) lies in [1, DisplayMetrics::kMaxScale].
std::vector<int> offered_ui_scale_percents(double layout_factor);

/// The offered steps at which a @p width x @p height screen still holds the
/// smallest layout (480x272) in layout pixels, in either orientation.
std::vector<int> fitting_ui_scale_percents(int width, int height, double layout_factor = 1.0);

/// Whether a row offering Automatic (resolving to @p auto_percent) and @p fitting
/// gives more than one size to choose from.
bool ui_scale_has_choice(const std::vector<int>& fitting, int auto_percent);

/// ui_scale_has_choice() for this display: whether a UI scale row offers a real choice.
bool fitting_ui_scale_has_choice();

/// Fills row_ui_scale with Automatic and the offered steps, selecting the stored one.
void populate_ui_scale_row(lv_obj_t* root);

/// Stores the scale at dropdown @p index of a row filled by populate_ui_scale_row().
/// No toast: the caller says when the size takes effect.
void store_ui_scale_pick(int index);

/// store_ui_scale_pick(), then a toast that the size applies after a restart.
void apply_ui_scale_pick(int index);

/// The scale the app is drawing at now: what the stored setting resolved to at start.
double running_ui_scale();

/// The scale the stored setting resolves to on this display: what the app draws at
/// after its next start.
double stored_ui_scale();

/// Brings up the subjects row_screensaver binds (empty until published), before any XML
/// binds them: SubjectInitializer at startup. Idempotent.
void init_screensaver_row_subjects();

/// Publishes what row_screensaver offers on this board: settings_screensaver_options
/// (Off and the savers it can run, translated, a too-heavy stored saver marked too
/// slow), settings_screensaver_index (the saver that runs for the stored type) and
/// settings_screensaver_closed_text. Creates the subjects on first call. UI thread.
void publish_screensaver_choices();

/// publish_screensaver_choices(), then the parts of row_screensaver under @p root
/// (nullptr for none) a binding cannot reach: the closed field's label and the
/// language-change republish.
void populate_screensaver_row(lv_obj_t* root);

/// Stores the saver at dropdown @p index of row_screensaver, publishes the list again,
/// then refreshes the rows under @p root (nullptr for none) that the choice can change
/// (dim and sleep).
void apply_screensaver_pick(lv_obj_t* root, int index);

} // namespace helix::settings
