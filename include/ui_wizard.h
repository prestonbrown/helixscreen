// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include "lvgl/lvgl.h"
#include "subject_managed_panel.h"
#include "wizard_step.h" // helix::wizard::StepId

#include <cstddef>
#include <functional>
#include <vector>

namespace helix {
class Config;
}

/**
 * Wizard Container - Responsive Multi-Step UI Component
 *
 * Clean separation: This component handles ONLY navigation and layout.
 * Screen content and business logic belong in the wizard screen components.
 *
 * Initialization Order (CRITICAL):
 *   1. Register XML components (globals.xml, wizard_container.xml, all wizard_*.xml)
 *   2. ui_wizard_init_subjects()
 *   3. ui_wizard_register_event_callbacks()
 *   4. ui_wizard_create(parent)
 *   5. ui_wizard_navigate_to_step(1)
 */

/**
 * Initialize wizard subjects
 *
 * Creates and registers reactive subjects for wizard state:
 * - current_step, total_steps (int)
 * - wizard_title, wizard_subtitle, wizard_step_text, wizard_back_text,
 *   wizard_next_text, wizard_skip_text (string)
 * - wizard_is_final_step, wizard_back_visible, wizard_show_skip,
 *   connection_test_passed (int flags)
 *
 * MUST be called BEFORE creating XML components.
 */
void ui_wizard_init_subjects();

/**
 * Deinitialize wizard subjects
 *
 * Disconnects observers from all wizard subjects before shutdown.
 * Called by StaticPanelRegistry during Application::shutdown().
 */
void ui_wizard_deinit_subjects();

namespace helix::wizard {
/// Runs the shown step's cleanup, which expires its pending async results.
/// ui_wizard_deinit_subjects() deletes the step's widgets without it, so a session
/// abandoned at runtime calls this first.
void cleanup_shown_step();
} // namespace helix::wizard

/**
 * Register event callbacks
 *
 * Registers internal navigation callbacks:
 * - on_back_clicked
 * - on_next_clicked
 *
 * MUST be called BEFORE creating XML components.
 */
void ui_wizard_register_event_callbacks();

/**
 * Create wizard container
 *
 * Creates the wizard UI from wizard_container.xml.
 * Returns the root wizard object.
 *
 * Prerequisites:
 * - ui_wizard_init_subjects() called
 * - ui_wizard_register_event_callbacks() called
 *
 * @param parent Parent object (typically screen root)
 * @return The wizard root object, or NULL on failure
 */
lv_obj_t* ui_wizard_create(lv_obj_t* parent);

/**
 * Navigate to specific step
 *
 * Updates all wizard subjects (title, progress, button text).
 * Handles back button visibility (hidden on step 1).
 *
 * @param step Wizard step id from the step registry.
 */
void ui_wizard_navigate_to_step(helix::wizard::StepId step);

/**
 * Whether a step change (Next, Back or a request below) is pending
 */
// NAMESPACE_OK: joins this header's global ui_wizard_* free-function API
bool ui_wizard_is_navigating();

/**
 * Go to @p step on the next tick, under the same guard as Next and Back.
 *
 * @return false, and nothing done, without a wizard or while a change is pending
 */
// NAMESPACE_OK: joins this header's global ui_wizard_* free-function API
bool ui_wizard_request_step(helix::wizard::StepId step);

/**
 * End the session as its Cancel button does (the wizard's cancel callback).
 *
 * @return false, and nothing done, without a callback or while a change is pending
 */
// NAMESPACE_OK: joins this header's global ui_wizard_* free-function API
bool ui_wizard_cancel_session();

/**
 * Set wizard title
 *
 * Updates the wizard_title subject.
 *
 * @param title New title string
 */
void ui_wizard_set_title(const char* title);

/**
 * Refresh wizard header translations
 *
 * Re-translates the title and subtitle for the current step using lv_tr().
 * Should be called after language changes to update bound subjects with
 * newly translated text.
 */
void ui_wizard_refresh_header_translations();

/**
 * Record the hardware the current selections imply into the hardware inventory
 *
 * Records the heater/fan/LED role keys, the runout sensor chosen in the filament
 * step and the live AMS backend's entry in this printer's hardware inventory,
 * and accepts everything else discovery reported, so none of it reads as new.
 * Also enables the home panel's AMS widget when an AMS is present.
 *
 * Called by ui_wizard_complete() and again when a deferred hardware setup is
 * re-run as a targeted session (#1160); ui_wizard_complete_targeted() records
 * no hardware of its own.
 *
 * @param config Config to read selections from and write the inventory to
 * @return Number of hardware names seen (0 = nothing selected or discovered)
 */
size_t ui_wizard_record_hardware(helix::Config* config);

/**
 * Hardware steps to re-run for a deferred setup (#1160)
 *
 * Evaluates the live skip vector (preset collapsing, "no AMS", "no LEDs",
 * sparse filament sensors) and returns the hardware steps that still have
 * something to ask, in wizard order. Empty means there is nothing to offer.
 *
 * A targeted session runs its list verbatim, so this filtering has to happen
 * before ui_wizard_create_targeted() is called.
 */
std::vector<helix::wizard::StepId> ui_wizard_deferred_hardware_steps();

/**
 * Complete wizard and transition to main UI
 *
 * Called when user clicks Finish on summary screen. Performs:
 * - Cleans up all wizard screens
 * - Deletes wizard container
 * - Connects to Moonraker using saved config
 * - Transitions to main UI (already created underneath)
 *
 * NOTE: Config should already be saved by wizard screens before calling this.
 */
void ui_wizard_complete();

namespace helix::wizard {

/**
 * ui_wizard_complete(), then @p then once the main UI is on Home. The first-run
 * tour is held (FirstRunTour::hold_auto_start()) until what @p then opens calls
 * FirstRunTour::release_auto_start(). The setup wizard's Calibration page opens
 * the guided run this way, so setup is complete before the run starts.
 */
void complete_then(std::function<void()> then);

/// On the last page, the footer's Finish reads "Skip for now" while @p skips:
/// for a last page whose own action finishing would skip.
void set_finish_skips(bool skips);

} // namespace helix::wizard

/**
 * Create a targeted (subset) wizard session
 *
 * Launches the wizard running ONLY the requested step(s), in the given order,
 * for hardware reconfiguration WITHOUT re-running the full first-run wizard.
 * Reuses the standard container/subject setup (ui_wizard_create) and then
 * navigates to the first step in @p steps. While a targeted session is active,
 * the Next/Back navigation advances/retreats only within @p steps; finishing
 * the last step calls ui_wizard_complete_targeted() (which does NOT set the
 * wizard_completed flag) and fires @p on_complete.
 *
 * @param parent      Parent object (typically screen root)
 * @param steps       Ordered subset of wizard steps to run (non-empty)
 * @param on_complete Callback invoked after the subset finishes and the
 *                    container is torn down (typically returns to prior panel)
 * @return The wizard root object, or NULL on failure
 */
lv_obj_t* ui_wizard_create_targeted(lv_obj_t* parent, std::vector<helix::wizard::StepId> steps,
                                    std::function<void()> on_complete);

/**
 * Query the active targeted step subset
 *
 * Returns the ordered subset passed to ui_wizard_create_targeted(). Empty when
 * not running a targeted session (i.e. the normal first-run wizard, or no
 * wizard running).
 */
const std::vector<helix::wizard::StepId>& ui_wizard_active_step_subset();

/**
 * Complete a targeted (subset) wizard session
 *
 * Finishes targeted mode WITHOUT writing the wizard_completed flag and without
 * the hardware inventory recording done by ui_wizard_complete(). Tears down the
 * wizard container (shared with ui_wizard_complete()), clears the active subset,
 * and fires the on_complete callback registered by ui_wizard_create_targeted().
 */
void ui_wizard_complete_targeted();
