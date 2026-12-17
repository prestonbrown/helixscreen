// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_ams.h"

#include "ui_ams_detail.h"
#include "ui_ams_device_operations_overlay.h"
#include "ui_ams_dryer_entry.h"
#include "ui_ams_environment_overlay.h"
#if HELIX_HAS_PATH_SENSORS
#include "ui_ams_path_sensors_overlay.h"
#endif
#include "ui_ams_sidebar.h"
#include "ui_ams_slot.h"
#include "ui_ams_slot_layout.h"
#include "ui_endless_spool_arrows.h"
#include "ui_error_reporting.h"
#include "ui_event_safety.h"
#include "ui_external_spool_menu.h"
#include "ui_fault_path.h"
#include "ui_filament_path_canvas.h"
#include "ui_fonts.h"
#include "ui_icon.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_overlay_qr_scanner.h"
#include "ui_panel_ams_overview.h"
#include "ui_panel_common.h"
#include "ui_side_band.h"
#include "ui_spool_canvas.h"
#include "ui_unclaimed_toolhead_modal.h"
#include "ui_unit_art.h"
#include "ui_utils.h"
#include "ui_widget_ref.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "buffer_status_modal.h"
#include "color_utils.h"
#include "config.h"
#include "core/data_root_resolver.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "filament_accounting_controller.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "overlay_base.h"
#include "printer_detector.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "spoolman_manager.h"
#include "system/crash_handler.h"
#include "theme_manager.h"
#include "tool_change_request.h"
#include "ui/ams_drawing_utils.h"
#include "ui/ui_widget_helpers.h"
#include "wizard_config_paths.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <any>
#include <cmath>
#include <memory>
#include <unordered_map>

using namespace helix;

// Default slot width for endless arrows canvas (when layout not yet computed)
static constexpr int32_t kDefaultSlotWidth = 80;

// Unit index handed to the shared ams_detail_* helpers, which take a unit to
// scope to or -1 for "every unit". This panel is always the whole-system view:
// the AMS Overview panel owns the per-unit presentation, via its own inline
// detail view rather than through here.
static constexpr int kAllUnits = -1;

// Logo path mapping moved to AmsState::get_logo_path()

// Lazy registration flag - widgets and XML registered on first use
static bool s_ams_widgets_registered = false;

/**
 * @brief Register AMS widgets and XML component (lazy, called once on first use)
 *
 * Registers:
 * - spool_canvas: 3D filament spool visualization widget
 * - ams_slot: Individual slot widget with spool and status
 * - filament_path_canvas: Filament routing visualization
 * - ams_panel.xml: Main panel component
 * - ams_context_menu.xml: Slot context menu component
 *
 * Non-static so integration tests can bring the same registration set up rather
 * than keeping their own copy of this list — two of them had already drifted,
 * missing the environment-indicator click callback, the device-operations and
 * environment overlay callbacks, and three XML components.
 */
void ensure_ams_widgets_registered() {
    if (s_ams_widgets_registered) {
        return;
    }

    spdlog::info("[AMS Panel] Lazy-registering AMS widgets and XML components");

    // Register custom widgets (order matters - dependencies first)
    ui_spool_canvas_register();
    ui_ams_slot_register();
    ui_filament_path_canvas_register();
    ui_endless_spool_arrows_register();

    // Register sidebar callbacks BEFORE XML parsing (callbacks must exist when parser sees them)
    helix::ui::AmsOperationSidebar::register_callbacks_static();

    // Register the environment-indicator badge (component + click callback).
    // Shared with the multi-unit overview via one process-lifetime guard; must
    // run before ams_panel.xml is parsed since it nests <ams_environment_indicator>.
    helix::ui::ensure_ams_env_indicator_registered();

    // Tool text observers are initialized in ui_ams_current_tool_init() at
    // app startup so the print status panel's lane label works before any
    // AMS panel has been opened.

    // Register AMS overlay callbacks BEFORE XML parsing
    helix::ui::get_ams_device_operations_overlay().register_callbacks();
    helix::ui::get_ams_environment_overlay().register_callbacks();
    helix::ui::ams_dryer_entry_register_callbacks();

    // Context menu callbacks registered by helix::ui::AmsContextMenu class
    // Slot editor and color picker callbacks registered by helix::ui::AmsEditOverlay class

    // Register XML components
    // NOTE: Old AMS settings panels removed - Device Operations overlay is registered in
    // xml_registration.cpp
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/components/ams_unit_detail.xml").c_str());
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/components/ams_loaded_card.xml").c_str());
    // ams_environment_indicator registered above via ensure_ams_env_indicator_registered()
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/components/ams_sidebar.xml").c_str());
    lv_xml_register_component_from_file(helix::asset_component_uri("ui_xml/ams_panel.xml").c_str());
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/ams_context_menu.xml").c_str());
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/ams_selector_menu.xml").c_str());
    // NOTE: ams_edit_overlay.xml is registered
    // globally in xml_registration.cpp (needed by FilamentPanel without AMS lazy init)
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/ams_loading_error_modal.xml").c_str());
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/ams_environment_overlay.xml").c_str());

    s_ams_widgets_registered = true;
    spdlog::debug("[AMS Panel] Widget and XML registration complete");
}

// XML event callbacks now handled by helix::ui::AmsOperationSidebar class
// Context menu callbacks handled by helix::ui::AmsContextMenu class
// Slot editor callbacks handled by helix::ui::AmsEditOverlay class

// Construction

AmsPanel::AmsPanel(PrinterState& printer_state, IMoonrakerAPI* api)
    : PanelBase(printer_state, api) {
    spdlog::debug("[AmsPanel] Constructed");
}

// PanelBase Interface

void AmsPanel::init_subjects() {
    if (subjects_initialized_) {
        spdlog::warn("[{}] init_subjects() called twice - ignoring", get_name());
        return;
    }

    // AmsState handles all subject registration centrally
    // We just ensure it's initialized before panel creation
    AmsState::instance().init_subjects(true);

    // NOTE: Backend creation is handled by:
    // - main.cpp (mock mode at startup)
    // - AmsState::init_backend_from_capabilities() (real printer connection)
    // Panel should NOT create backends - it just observes the existing one.

    // Register observers for state changes
    // Using observer factory for action and slot_count; others use traditional callbacks
    using helix::ui::observe;

    slots_version_observer_ = observe<int>(
        AmsState::instance().get_slots_version_subject(), this,
        [](AmsPanel* self, int) {
            if (!self->open_ || !self->subjects_initialized_ || !self->panel_)
                return;
            spdlog::trace("[AmsPanel] Gates version changed - refreshing slots");
            const auto info = AmsState::instance().system_info();
            if (info)
                self->hand_off_if_multi_unit(*info);
            self->refresh_slots();
            if (info && !self->slot_creation_pending_ && self->current_slot_count_ > 0 &&
                self->drawings_changed(*info)) {
                self->slot_creation_pending_ = true;
                self->object_lifetime_.defer("AmsPanel::drawing_relayout", [self]() {
                    self->slot_creation_pending_ = false;
                    if (self->open_ && self->current_slot_count_ > 0)
                        self->create_slots(self->current_slot_count_);
                });
            }
        },
        AmsState::instance().get_subjects_lifetime());

    // Simplified action observer - only handles panel-specific concerns
    // (path canvas heat glow and error modal). Step progress is handled by sidebar_.
    action_observer_ = observe<int>(
        AmsState::instance().get_ams_action_subject(), this,
        [](AmsPanel* self, int action_int) {
            // Record the previous value before any early return so the
            // ERROR-exit edge stays accurate across ticks that bail out.
            const int prev_action = self->prev_ams_action_;
            self->prev_ams_action_ = action_int;
            if (!self->open_)
                return;
            self->apply_action(action_int, prev_action);
        },
        AmsState::instance().get_subjects_lifetime());

    // A resumed print is the second signal that a filament fault is over. The
    // user may have recovered by a route this panel never observes, leaving the
    // dialog up for the rest of the job (#1185).
    //
    // Edge INTO PRINTING, never a level: an error raised while the print is
    // already running must stay on screen. helix::printer_has_job() and
    // print_start_nav_should_navigate() are deliberately not used here — they
    // count PAUSED as active, so a PAUSED -> PRINTING resume is not an edge
    // under them, and an AFC fault normally pauses the print, which makes that
    // resume the exact transition this needs to catch.
    //
    // The lifetime token is mandatory: PrinterState is a separate singleton and
    // its subjects can be torn down while this guard is still alive (#705).
    // RAW_PRINT_STATE_OK: subscribes to the WIRE deliberately - paired with the keep-raw
    // comparison below; see the marker there for the full reason.
    print_state_observer_ = observe<int>(
        printer_state_.print_state().get_print_state_enum_subject(), this,
        [](AmsPanel* self, int print_state) {
            // Record before the teardown guard so the edge stays accurate
            // across ticks that bail out, matching the action observer above.
            const int prev_state = self->prev_print_state_;
            self->prev_print_state_ = print_state;

            if (!self->subjects_initialized_)
                return;

            // First tick is the observer syncing the current value, not a change.
            if (prev_state < 0)
                return;

            // RAW_PRINT_STATE_OK: a value question about what the printer
            // reports, not the capability question job_holds_machine() answers.
            // print_lifecycle stays Preparing for the whole of a firmware-side
            // PRINT_START, so reading it here would move this dismissal to the
            // END of PRINT_START. Pinned by the keep-raw case in
            // tests/unit/test_ams_error_modal_autodismiss.cpp.
            constexpr int printing = static_cast<int>(helix::PrintJobState::PRINTING);
            if (print_state != printing || prev_state == printing)
                return;

            self->dismiss_error_modal_silently("print resumed");
        },
        printer_state_.print_state().get_static_subjects_lifetime());

    current_slot_observer_ = observe<int>(
        AmsState::instance().get_current_slot_subject(), this,
        [](AmsPanel* self, int slot) {
            if (!self->open_ || !self->subjects_initialized_ || !self->panel_)
                return;
            spdlog::debug("[AmsPanel] Current slot changed: {}", slot);
            self->update_current_slot_highlight(slot);
            self->update_path_canvas_from_backend();

            // Auto-set active Spoolman spool when slot becomes active, unless
            // something else switches it (spool_to_activate()).
            const int spool =
                self->api_ ? spool_to_activate(AmsState::instance().get_backend(), slot) : 0;
            if (spool > 0) {
                spdlog::info("[AmsPanel] Slot {} has Spoolman ID {}, setting as active spool", slot,
                             spool);
                self->api_->spoolman().set_active_spool(
                    spool, []() { spdlog::debug("[AmsPanel] Active spool set successfully"); },
                    [](const MoonrakerError& err) {
                        spdlog::warn("[AmsPanel] Failed to set active spool: {}", err.message);
                    });
            }
        },
        AmsState::instance().get_subjects_lifetime());

    // Slot count observer for dynamic slot creation (non-scoped mode only).
    // Deferred via object_lifetime_ to avoid deleting children during LVGL layout refresh (#563).
    slot_count_observer_ = observe<int>(
        AmsState::instance().get_slot_count_subject(), this,
        [](AmsPanel* self, int) {
            if (!self->open_ || !self->panel_)
                return;
            if (!self->slot_creation_pending_) {
                self->slot_creation_pending_ = true;
                self->object_lifetime_.defer("AmsPanel::create_slots", [self]() {
                    self->slot_creation_pending_ = false;
                    if (!self->open_) {
                        return;
                    }
                    // Read when the rebuild runs, not when it was queued: this
                    // observer is re-added on every open, and its first, queued
                    // notification lands after on_activate() has already built
                    // the slots for the current count.
                    const int count =
                        lv_subject_get_int(AmsState::instance().get_slot_count_subject());
                    if (count == self->current_slot_count_) {
                        return;
                    }
                    spdlog::debug("[AmsPanel] Slot count changed to {}", count);
                    self->create_slots(count);
                });
            }
        },
        AmsState::instance().get_subjects_lifetime());

    // Path state observers for filament path visualization.
    // Deferred via object_lifetime_ to avoid modifying widgets during LVGL layout refresh (#563).
    auto path_handler = [](AmsPanel* self, int) {
        if (!self->open_ || !self->subjects_initialized_ || !self->panel_)
            return;
        if (!self->path_update_pending_) {
            self->path_update_pending_ = true;
            self->object_lifetime_.defer("AmsPanel::update_path_canvas", [self]() {
                self->path_update_pending_ = false;
                spdlog::debug("[AmsPanel] Path state changed - updating path canvas");
                self->update_path_canvas_from_backend();
            });
        }
    };
    path_segment_observer_ =
        observe<int>(AmsState::instance().get_path_filament_segment_subject(), this, path_handler,
                     AmsState::instance().get_subjects_lifetime());
    path_topology_observer_ =
        observe<int>(AmsState::instance().get_path_topology_subject(), this, path_handler,
                     AmsState::instance().get_subjects_lifetime());
    // A lane the unit moves on its own streams on the path, with no operation running.
    path_lane_motion_observer_ =
        observe<int>(AmsState::instance().get_path_lane_motion_subject(), this, path_handler,
                     AmsState::instance().get_subjects_lifetime());
    // A bowden move advances its tip within one path segment.
    path_bowden_progress_observer_ =
        observe<int>(AmsState::instance().get_path_bowden_progress_subject(), this, path_handler,
                     AmsState::instance().get_subjects_lifetime());
#if HELIX_HAS_PATH_SENSORS
    // The path's sensors clamp the drawn tip and mark their bands.
    path_sensors_observer_ =
        observe<int>(AmsState::instance().get_path_sensors_version_subject(), this, path_handler,
                     AmsState::instance().get_subjects_lifetime());
#endif

    // The path canvas's buffer control follows the buffer reading while the panel is open.
    auto& ams_state = AmsState::instance();
    buffer_present_observer_ = observe<int>(ams_state.get_buffer_present_subject(), this,
                                            path_handler, ams_state.get_subjects_lifetime());
    buffer_slider_observer_ = observe<int>(ams_state.get_buffer_slider_subject(), this,
                                           path_handler, ams_state.get_subjects_lifetime());
    buffer_bias_observer_ = observe<int>(ams_state.get_buffer_bias_pct_subject(), this,
                                         path_handler, ams_state.get_subjects_lifetime());
    buffer_status_observer_ = observe<int>(ams_state.get_buffer_status_subject(), this,
                                           path_handler, ams_state.get_subjects_lifetime());
    buffer_gauge_observer_ = observe<int>(ams_state.get_buffer_gauge_subject(), this, path_handler,
                                          ams_state.get_subjects_lifetime());

    // Observe external spool color changes to reactively update bypass in path canvas.
    // NOTE: set_external_spool_info() calls lv_subject_set_int() directly (not via
    // queue_update) which is safe because all current callers are on the LVGL thread.
    // If callers from background threads are added, those must use queue_update().
    external_spool_observer_ = observe<int>(
        AmsState::instance().get_external_spool_color_subject(), this,
        [](AmsPanel* self, int /*color_int*/) {
            if (self->path_canvas_) {
                // Use full spool info check (not just color != 0) to handle black spools correctly
                auto ext_spool = AmsState::instance().get_external_spool_info();
                // …and only while the bypass node is on the path at all (#1229).
                bool has_spool = ext_spool.has_value() && helix::ui::bypass_node_visible_for(
                                                              AmsState::instance().get_backend());
                ui_filament_path_canvas_set_bypass_has_spool(self->path_canvas_, has_spool);
                if (has_spool) {
                    ui_filament_path_canvas_set_bypass_color(
                        self->path_canvas_, static_cast<uint32_t>(ext_spool->color_rgb));
                }
            }

            // Update bypass spool holder (3D spool in left column)
            self->update_bypass_spool_from_state();
        },
        AmsState::instance().get_subjects_lifetime());

    // Bypass support is not fixed at setup time. Happy Hare publishes has_bypass
    // from the live mmu object, and our own default stands in as true until that
    // first status lands, so the node has to be able to appear and disappear
    // after the panel is built.
    supports_bypass_observer_ = observe<int>(
        AmsState::instance().get_supports_bypass_subject(), this,
        [](AmsPanel* self, int /*supported*/) { self->sync_bypass_path(); },
        AmsState::instance().get_subjects_lifetime());

    // The ring marks the node the printer is actually feeding from. Engaging
    // bypass touches no slot, so nothing else on this panel refreshes for it.
    bypass_active_observer_ = observe<int>(
        AmsState::instance().get_bypass_active_subject(), this,
        [](AmsPanel* self, int /*active*/) { self->sync_bypass_path(); },
        AmsState::instance().get_subjects_lifetime());

    // Under bypass the slot stays -2 while the toolhead sensor fills or empties.
    filament_loaded_observer_ = observe<int>(
        AmsState::instance().get_filament_loaded_subject(), this,
        [](AmsPanel* self, int /*loaded*/) {
            if (!self->open_ || !self->subjects_initialized_ || !self->panel_)
                return;
            self->update_current_slot_highlight(
                lv_subject_get_int(AmsState::instance().get_current_slot_subject()));
        },
        AmsState::instance().get_subjects_lifetime());

    // On a virtual bypass the setting alone decides whether the node is on the path, and the
    // Device Operations toggle changes nothing the backend publishes.
    always_show_bypass_observer_ = observe<int>(
        SettingsManager::instance().subject_ams_always_show_bypass_spool(), this,
        [](AmsPanel* self, int /*shown*/) { self->sync_bypass_path(); },
        SettingsManager::instance().get_subjects_lifetime());

    // ams_panel.xml hides the line for kinds Hidden and On (hide_when_healthy); the path stands
    // over it, so it showing or hiding lays the unit and its path out again.
    endless_status_observer_ = observe<int>(
        AmsState::instance().get_endless_state_subject(), this,
        [](AmsPanel* self, int kind) {
            const int shown =
                kind != static_cast<int>(helix::printer::EndlessSpoolStatusKind::Hidden) &&
                kind != static_cast<int>(helix::printer::EndlessSpoolStatusKind::On);
            const bool changed =
                self->endless_status_shown_ >= 0 && shown != self->endless_status_shown_;
            self->endless_status_shown_ = shown;
            if (!changed || !self->open_ || !self->panel_ || self->slot_creation_pending_)
                return;
            self->slot_creation_pending_ = true;
            self->object_lifetime_.defer("AmsPanel::endless_status_relayout", [self]() {
                self->slot_creation_pending_ = false;
                if (self->open_ && self->current_slot_count_ > 0)
                    self->create_slots(self->current_slot_count_);
            });
        },
        AmsState::instance().get_subjects_lifetime());

    // UI module subjects are now encapsulated in their respective classes:
    // - helix::ui::AmsEditOverlay

    subjects_initialized_ = true;
    spdlog::debug("[{}] Subjects initialized via AmsState + observers registered", get_name());
}

void AmsPanel::setup(lv_obj_t* panel, lv_obj_t* parent_screen) {
    // Call base class to store panel_ and parent_screen_
    PanelBase::setup(panel, parent_screen);

    if (!panel_) {
        spdlog::error("[{}] NULL panel", get_name());
        return;
    }

    spdlog::debug("[{}] Setting up...", get_name());

    // Use standard overlay panel setup (header bar, responsive padding)
    ui_overlay_panel_setup_standard(panel_, parent_screen_, "overlay_header", "overlay_content");

    // Setup UI components. The system header needs no setup call: its logo and
    // name are bound to the ams_system_logo / ams_system_name subjects.
    setup_slots();
    setup_path_canvas();

    // Setup bypass spool holder (left column, below path canvas)
    setup_bypass_spool();

    // Setup endless spool arrows
    setup_endless_arrows();

    // Setup shared sidebar component
    sidebar_ = helix::ui::AmsOperationSidebar::attach(printer_state_, panel_);

    spdlog::debug("[{}] Setup complete!", get_name());
}

void AmsPanel::apply_action(int action_int, int prev_action) {
    if (!subjects_initialized_ || !panel_)
        return;
    auto action = static_cast<AmsAction>(action_int);

    // Path canvas heat glow (panel-specific)
    if (path_canvas_) {
        bool heating = (action == AmsAction::HEATING);
        ui_filament_path_canvas_set_heat_active(path_canvas_, heating);
        // An operation can end with no segment change to repaint the path.
        ui_filament_path_canvas_set_action(path_canvas_, action_int);
    }

    // Error modal (panel-specific)
    if (action == AmsAction::ERROR) {
        if (!error_modal_ || !error_modal_->is_visible()) {
            // Cooldown: don't re-show within 3s of user dismissal
            auto now = std::chrono::steady_clock::now();
            auto elapsed =
                std::chrono::duration_cast<std::chrono::seconds>(now - error_modal_dismiss_time_);
            if (elapsed.count() >= 3) {
                show_loading_error_modal();
            }
        }
    } else {
        // Error cleared — reset cooldown so next error shows immediately
        error_modal_dismiss_time_ = {};

        // The fault resolved without the dialog being touched (recovered
        // from the console, another client, or a macro), so its
        // Resume/Eject/Recover buttons no longer describe anything real
        // (#1185). Edge only: a prev_action of -1 never equals ERROR, so a
        // first look at the state can't trigger this.
        if (prev_action == static_cast<int>(AmsAction::ERROR)) {
            dismiss_error_modal_silently("AMS action left ERROR");
        }
    }
}

void AmsPanel::on_activate() {
    spdlog::debug("[{}] Activated - syncing from backend", get_name());
    const bool opening = !open_;
    open_ = true;
    if (opening) {
        const auto info = AmsState::instance().system_info();
        opened_single_unit_ = info && !info->is_multi_unit();
        overview_handoff_queued_ = false;
    }
    if (!sidebar_) {
        sidebar_ = helix::ui::AmsOperationSidebar::attach(printer_state_, panel_);
    }

    // Sync state when panel becomes visible
    AmsState::instance().sync_from_backend();

    int slot_count = lv_subject_get_int(AmsState::instance().get_slot_count_subject());
    const auto activated_info = AmsState::instance().system_info();
    if (slot_count != current_slot_count_ ||
        (activated_info && current_slot_count_ > 0 && drawings_changed(*activated_info))) {
        create_slots(slot_count);
    }

    // Re-read non-subject slot fields on reactivation. The MATERIAL label has no
    // backing subject (unlike color, which self-refreshes via sync_from_backend()
    // above), so it is only re-read by refresh_slots(). Without this call the
    // material label stays stale until the next slots_version bump (#981).
    // refresh_slots() guards panel_ && subjects_initialized_ internally.
    refresh_slots();

    update_endless_arrows_from_backend();

    // Ensure filament path canvas redraws after being stopped on deactivate
    if (path_canvas_) {
        ui_filament_path_canvas_refresh(path_canvas_);
    }

    // Sync sidebar step progress and preheat feedback from current state
    if (sidebar_) {
        sidebar_->sync_from_state();
    }

    // What the closed panel's observers skipped. The rest of this function
    // already resyncs from the backend.
    if (opening) {
        const int slot = lv_subject_get_int(AmsState::instance().get_current_slot_subject());
        update_current_slot_highlight(slot);
        update_path_canvas_from_backend();
        apply_action(lv_subject_get_int(AmsState::instance().get_ams_action_subject()), -1);
    }

    // Sync Spoolman active spool with currently loaded slot
    sync_spoolman_active_spool();

    // Start Spoolman polling for slot weight updates. Guarded: on_activate()
    // can fire more than once per visit, and each unguarded call took another
    // reference that on_deactivate() never gave back.
    if (!holds_poll_ref_) {
        SpoolmanManager::instance().start_spoolman_polling();
        holds_poll_ref_ = true;
    }
}

void AmsPanel::sync_spoolman_active_spool() {
    if (!api_) {
        return;
    }

    int current_slot = lv_subject_get_int(AmsState::instance().get_current_slot_subject());
    if (current_slot < 0) {
        return; // No active slot
    }

    const int spool = spool_to_activate(AmsState::instance().get_backend(), current_slot);
    if (spool > 0) {
        spdlog::debug("[{}] Syncing Spoolman: slot {} → spool ID {}", get_name(), current_slot,
                      spool);
        api_->spoolman().set_active_spool(
            spool, []() {},
            [](const MoonrakerError& err) {
                spdlog::warn("[AmsPanel] Failed to sync active spool: {}", err.message);
            });
    }
}

bool AmsPanel::rebuild_safe() const {
    return !helix::nav::is_open(panel_) && !(context_menu_ && context_menu_->is_visible()) &&
           !(selector_menu_ && selector_menu_->is_visible());
}

void AmsPanel::on_deactivating(DeactivateReason) {
    if (holds_poll_ref_) {
        SpoolmanManager::instance().stop_spoolman_polling();
        holds_poll_ref_ = false;
    }

    // Stop filament path animations to avoid burning CPU in the background
    if (path_canvas_) {
        ui_filament_path_canvas_stop_animations(path_canvas_);
    }

    spdlog::debug("[{}] Deactivated", get_name());
}

helix::MemoryInfo (*AmsPanel::memory_info_source_)() = helix::get_system_memory_info;

bool AmsPanel::keeps_closed_trees() {
    return memory_info_source_().keeps_closed_ui_trees();
}

void AmsPanel::run_close() {
    if (auto* p = get_existing_ams_panel()) {
        p->on_closed();
    }
    helix::ui::release_closed_ams_trees();
}

void AmsPanel::hand_off_if_multi_unit(const helix::AmsSystemInfo& info) {
    if (!opened_single_unit_ || overview_handoff_queued_ || !info.is_multi_unit())
        return;
    overview_handoff_queued_ = true;
    spdlog::info("[{}] Backend now reports {} units - handing over to the overview", get_name(),
                 info.unit_count());
    helix::ui::hand_ams_panel_to_overview(panel_);
}

void AmsPanel::on_closed() {
    // A close callback can run after a reopen has already pushed the panel again.
    // Its own callback was consumed by that run, so arm the next close again.
    if (helix::nav::is_open(panel_)) {
        helix::nav::on_close(panel_, &AmsPanel::run_close);
        return;
    }
    open_ = false;
    // The tree left the navigation stack: a side band waiting for it may take it.
    helix::ui::SideBand::notify_released(helix::ui::SideBandContent::Ams);
    // What only an open panel runs: the sidebar's operation handlers and stall
    // watchdog, the error and context menus, and the path canvas buffer.
    sidebar_.reset();
    error_modal_.reset();
    context_menu_.reset();
    selector_menu_.reset();
    if (path_canvas_) {
        helix::ui::filament_path_canvas_release_buffer(path_canvas_);
    }
}

bool AmsPanel::rebuild() {
    // A queued open the teardown's drain runs shows the tree again: it stays.
    return panel_ && helix::ui::drop_hidden_ams_panel_ui();
}

void AmsPanel::on_path_canvas_size_changed(lv_event_t* e) {
    if (auto* self = static_cast<AmsPanel*>(lv_event_get_user_data(e)))
        self->update_bypass_spool_position();
}

void AmsPanel::on_lane_row_scrolled(lv_event_t* e) {
    auto* self = static_cast<AmsPanel*>(lv_event_get_user_data(e));
    if (!self || !self->panel_ || !self->lane_row_)
        return;
    if (self->path_canvas_)
        ui_filament_path_canvas_refresh(self->path_canvas_);
    self->update_bypass_spool_position();
    // A row that scrolls starts at the left (no centering offset), so the arrows shift by the
    // scroll alone; reading the layout again here would re-enter LVGL's layout every step.
    lv_obj_t* row = self->lane_row_;
    if (self->endless_arrows_ && lv_obj_get_scroll_left(row) + lv_obj_get_scroll_right(row) > 0)
        ui_endless_spool_arrows_set_slot_offset(self->endless_arrows_, -lv_obj_get_scroll_x(row));
}

void AmsPanel::detach_path_canvas_hooks() {
    // The canvas can outlive this panel; its callback must not.
    helix::ui::remove_event_cb_if_alive(path_canvas_, on_path_canvas_size_changed, this);
    // The row may already be deleted with the panel's tree: the handle reads null then.
    helix::ui::remove_event_cb_if_alive(lane_row_, on_lane_row_scrolled, this);
}

AmsPanel::~AmsPanel() {
    detach_path_canvas_hooks();
}

void AmsPanel::clear_panel_reference() {
    detach_path_canvas_hooks();
    // Mark subjects uninitialized FIRST — observer callbacks check this and bail out
    subjects_initialized_ = false;
    open_ = false;

    // Reset extracted UI modules (they handle their own RAII cleanup)
    sidebar_.reset();
    context_menu_.reset();
    selector_menu_.reset();
    error_modal_.reset();

    // Nullify widget pointers BEFORE resetting observers — any cascading
    // observer callbacks during teardown will see null and bail out.
    panel_ = nullptr;
    parent_screen_ = nullptr;
    slot_grid_ = nullptr;
    lane_row_ = nullptr;
    detail_widgets_ = AmsDetailWidgets{};
    path_canvas_ = nullptr;
    bypass_widgets_ = {};
    endless_arrows_ = nullptr;
    current_slot_count_ = 0;

    for (int i = 0; i < kMaxVisibleSlots; ++i) {
        slot_widgets_[i] = nullptr;
        label_widgets_[i] = nullptr;
    }

    // Now reset observer guards
    slots_version_observer_.reset();
    action_observer_.reset();
    current_slot_observer_.reset();
    slot_count_observer_.reset();
    path_segment_observer_.reset();
    path_topology_observer_.reset();
    path_lane_motion_observer_.reset();
    path_bowden_progress_observer_.reset();
#if HELIX_HAS_PATH_SENSORS
    path_sensors_observer_.reset();
#endif
    buffer_present_observer_.reset();
    buffer_slider_observer_.reset();
    buffer_bias_observer_.reset();
    buffer_status_observer_.reset();
    buffer_gauge_observer_.reset();
    slot_path_observers_.clear();
    print_state_observer_.reset();
    external_spool_observer_.reset();

    // Re-arm the edge sentinels: a rebuilt panel has observed nothing yet.
    prev_ams_action_ = -1;
    prev_print_state_ = -1;

    spdlog::debug("[AMS Panel] Cleared all widget references");
}

// Setup Helpers

void AmsPanel::setup_slots() {
    lv_obj_t* unit_detail = helix::ui::find_required(panel_, "unit_detail", get_name());
    if (!unit_detail) {
        return;
    }

    detail_widgets_ = ams_detail_find_widgets(unit_detail);
    slot_grid_ = detail_widgets_.slot_grid; // Keep for path canvas sync
    lane_row_ = slot_grid_ ? lv_obj_get_parent(slot_grid_) : nullptr;
    // DECLARATIVE_OK: LV_EVENT_SCROLL has no declarative equivalent; the path follows the lanes
    if (lane_row_)
        lv_obj_add_event_cb(lane_row_, on_lane_row_scrolled, LV_EVENT_SCROLL, this);

    spdlog::debug("[{}] setup_slots: widgets resolved, slot creation deferred to on_activate()",
                  get_name());
}

bool AmsPanel::drawings_changed(const AmsSystemInfo& info) const {
    return helix::ui::unit_art_effective_picks(info) != laid_out_drawings_;
}

void AmsPanel::create_slots(int count) {
    (void)count; // Slot count determined by shared helper from backend

    // Destroy existing
    ams_detail_destroy_slots(detail_widgets_, slot_widgets_, current_slot_count_);

    // Show the environment chip for this unit; update_tray places it on the lid.
    ams_detail_pre_show_env_indicator(detail_widgets_, kAllUnits);

    if (const auto info = AmsState::instance().system_info())
        laid_out_drawings_ = helix::ui::unit_art_effective_picks(*info);
    auto result = ams_detail_create_slots(detail_widgets_, slot_widgets_, kMaxVisibleSlots,
                                          kAllUnits, on_slot_clicked, this);

    current_slot_count_ = result.slot_count;

    // Labels overlay for 5+ slots
    ams_detail_update_labels(detail_widgets_, slot_widgets_, result.slot_count, result.layout);

    // Move badges to overlay layer (in front of tray)
    ams_detail_update_badges(detail_widgets_, slot_widgets_, result.slot_count, result.layout);

    if (path_canvas_) {
        ui_filament_path_canvas_set_slot_overlap(path_canvas_, result.layout.overlap);
        ui_filament_path_canvas_set_slot_width(path_canvas_, result.layout.slot_width);
    }

    spdlog::info("[{}] Created {} slot widgets via shared helpers", get_name(), result.slot_count);

    // Wire per-slot LIVE path observers so pushing/pulling filament redraws the
    // path in real time. Built here because the slot count is known.
    setup_slot_path_observers(result.slot_count);

    helix::ui::ams_detail_lay_out_unit(detail_widgets_, slot_widgets_, result.slot_count, kAllUnits,
                                       path_canvas_, relayout_passes_,
                                       [this, count] { create_slots(count); });
    // The path may have moved under its unit without changing size: the bypass spool stands
    // on its merge line wherever that now is.
    update_bypass_spool_position();
}

void AmsPanel::setup_slot_path_observers(int slot_count) {
    // Rebuild from scratch — slot_count may have changed.
    slot_path_observers_.clear();
    if (slot_count <= 0)
        return;

    auto& state = AmsState::instance();
    // This panel always shows every unit's slots, so global slot indices start at 0.
    const int slot_offset = 0;

    // Coalesced redraw handler (same pattern as path_segment_observer_): re-runs
    // the full path setup (which re-reads every slot's live segment + color and
    // repaints when any of them changed) on the next deferred tick.
    auto on_slot_path_change = [](AmsPanel* self, int) {
        if (!self->open_ || !self->subjects_initialized_ || !self->panel_)
            return;
        spdlog::debug("[AmsPanel] Per-slot path subject fired — scheduling path redraw");
        if (!self->path_update_pending_) {
            self->path_update_pending_ = true;
            self->object_lifetime_.defer("AmsPanel::update_path_canvas(slot)", [self]() {
                self->path_update_pending_ = false;
                self->update_path_canvas_from_backend();
            });
        }
    };

    for (int i = 0; i < slot_count; ++i) {
        int global_idx = i + slot_offset;
        // Segment subject — how far filament extends along this lane's path.
        if (auto* seg_subj = state.get_slot_segment_subject(global_idx)) {
            slot_path_observers_.push_back(helix::ui::observe<int>(
                seg_subj, this, on_slot_path_change, state.get_subjects_lifetime()));
        }
        // Toolhead-present subject — live per-slot motion/switch sensor.
        if (auto* th_subj = state.get_slot_toolhead_present_subject(global_idx)) {
            slot_path_observers_.push_back(helix::ui::observe<int>(
                th_subj, this, on_slot_path_change, state.get_subjects_lifetime()));
        }
    }
    spdlog::debug("[AmsPanel] Wired {} per-slot path observers (offset={})",
                  slot_path_observers_.size(), slot_offset);
}

void AmsPanel::setup_path_canvas() {
    path_canvas_ = helix::ui::find_required(panel_, "path_canvas", get_name());
    if (!path_canvas_) {
        return;
    }

    // Set slot click callback (panel-specific)
    ui_filament_path_canvas_set_slot_callback(path_canvas_, on_path_slot_clicked, this);
    helix::ui::filament_path_canvas_set_toolhead_callback(path_canvas_, on_path_toolhead_clicked,
                                                          this);

    // Set selector/hub click callback (opens Happy Hare selector context menu)
    ui_filament_path_canvas_set_hub_callback(path_canvas_, &AmsPanel::on_path_hub_clicked_thunk,
                                             this);

    // Set bypass spool click callback (opens edit modal for external spool)
    ui_filament_path_canvas_set_bypass_callback(path_canvas_, on_bypass_spool_clicked, this);
    ui_filament_path_canvas_set_buffer_callback(path_canvas_, on_buffer_clicked, this);
#if HELIX_HAS_PATH_SENSORS
    // The "!" beside a sensor that contradicts the path opens the readout.
    helix::ui::filament_path_canvas_set_sensor_mark_callback(path_canvas_, on_sensor_mark_clicked,
                                                             this);
#endif

    // Configure from backend using shared helper
    relayout_if_capped(ams_detail_setup_path_canvas(path_canvas_, slot_grid_, kAllUnits));

    spdlog::debug("[{}] Path canvas setup complete", get_name());
}

void AmsPanel::update_path_canvas_from_backend() {
    relayout_if_capped(ams_detail_setup_path_canvas(path_canvas_, slot_grid_, kAllUnits));
}

void AmsPanel::relayout_if_capped(bool capped) {
    // The path is set up from observers of the slots themselves, so the slots are made again
    // only after the callback returns.
    if (!capped || relayout_pending_)
        return;
    relayout_pending_ = true;
    object_lifetime_.defer("AmsPanel::relayout_if_capped", [this]() {
        relayout_pending_ = false;
        if (!panel_)
            return;
        create_slots(current_slot_count_);
        update_path_canvas_from_backend();
    });
}

void AmsPanel::setup_bypass_spool() {
    if (!path_canvas_) {
        spdlog::debug("[{}] No path canvas — skipping bypass spool setup", get_name());
        return;
    }

    // Built unconditionally, then shown or hidden by update_bypass_spool_from_state()
    // via bypass_node_visible_for(). Skipping creation here instead would make the
    // node's presence a one-shot decision taken before the backend has published
    // its first status: a system whose bypass only becomes visible later (Happy
    // Hare gates has_bypass on selector calibration) would keep the sidebar toggle
    // and the Device Operations section, which are subject-bound, but never grow
    // the spool back onto the path. AmsOverviewPanel already builds it this way.
    lv_obj_t* path_container = lv_obj_get_parent(path_canvas_);
    if (!path_container) {
        return;
    }

    bypass_widgets_ = helix::ui::bypass_spool_create(
        path_container,
        [](lv_event_t* e) {
            if (auto* self = static_cast<AmsPanel*>(lv_event_get_user_data(e))) {
                self->handle_bypass_spool_click();
            }
        },
        this);

    if (!bypass_widgets_.valid()) {
        spdlog::warn("[{}] Failed to create bypass spool widgets", get_name());
        return;
    }

    // Seed color/fill/material from current state
    update_bypass_spool_from_state();

    // Reposition whenever the path canvas resizes — the canvas size at the
    // time setup_bypass_spool() runs is not its final size; the surrounding
    // flex layout adjusts it later (we observed 251→283px height growth, which
    // shifted the rendered tube ~13px and left the spool stranded above it).
    lv_obj_add_event_cb(path_canvas_, on_path_canvas_size_changed, LV_EVENT_SIZE_CHANGED, this);

    update_bypass_spool_position();
}

void AmsPanel::sync_bypass_path() {
    if (!path_canvas_)
        return;
    // The path lays the bypass out (or stops keeping its room) first, so the spool is placed
    // on the merge line the path now draws.
    update_path_canvas_from_backend();
    update_bypass_spool_from_state();
}

void AmsPanel::update_bypass_spool_position() {
    if (!bypass_widgets_.valid() || !path_canvas_)
        return;
    helix::ui::ams_detail_place_bypass_spool(path_canvas_, bypass_widgets_);
}

void AmsPanel::update_bypass_spool_from_state() {
    if (!bypass_widgets_.valid()) {
        return;
    }

    const bool node_visible =
        helix::ui::bypass_node_visible_for(AmsState::instance().get_backend());
    helix::ui::bypass_spool_sync_from_state(bypass_widgets_, node_visible);
    // Placed again whether shown or not: the material label's visibility moves what stands
    // above the card, and a hidden spool gives the canvas back its default spot.
    update_bypass_spool_position();
}

void AmsPanel::setup_endless_arrows() {
    endless_arrows_ = helix::ui::find_required(panel_, "endless_arrows", get_name());
    if (!endless_arrows_) {
        return;
    }

    spdlog::info("[{}] Found endless_arrows widget", get_name());

    // Initial configuration from backend
    update_endless_arrows_from_backend();

    spdlog::info("[{}] Endless spool arrows setup complete", get_name());
}

void AmsPanel::update_endless_arrows_from_backend() {
    if (!endless_arrows_) {
        return;
    }

    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        ui_endless_spool_arrows_clear(endless_arrows_);
        return;
    }

    // Check if endless spool is supported
    auto capabilities = backend->get_endless_spool_capabilities();
    if (!capabilities.available()) {
        ui_endless_spool_arrows_clear(endless_arrows_);
        return;
    }

    // The widget receives the whole group relation and decides per group
    // whether it is a bracket (unordered) or arrows (ordered).
    const auto config = backend->get_endless_spool_config();
    int slot_count = std::min(backend->get_system_info().total_slots, helix::kAmsMaxSlots);
    if (config.empty() || slot_count <= 0 ||
        helix::ui::endless_spool_marks(config, slot_count).empty()) {
        spdlog::trace("[{}] No endless spool backups configured - hiding arrows", get_name());
        ui_endless_spool_arrows_clear(endless_arrows_);
        return;
    }
    spdlog::trace("[{}] Endless spool relation has {} group(s) over {} slots", get_name(),
                  config.groups.size(), slot_count);

    int32_t slot_width = kDefaultSlotWidth;
    int32_t overlap = 0;
    int32_t offset = 0;
    if (slot_grid_) {
        lv_obj_t* slot_area = lv_obj_get_parent(slot_grid_);
        if (slot_area) {
            lv_obj_update_layout(slot_area);
            int32_t available_width = lv_obj_get_content_width(slot_area);
            auto layout = helix::ui::ams_detail_slot_layout(available_width, slot_count);
            slot_width = layout.slot_width > 0 ? layout.slot_width : kDefaultSlotWidth;
            overlap = layout.overlap;
            // A row that scrolls starts at the left, where its scroll leaves it.
            offset = layout.centering_offset - lv_obj_get_scroll_x(slot_area);
        }
    }

    ui_endless_spool_arrows_set_slot_count(endless_arrows_, slot_count);
    ui_endless_spool_arrows_set_slot_width(endless_arrows_, slot_width);
    ui_endless_spool_arrows_set_slot_overlap(endless_arrows_, overlap);
    ui_endless_spool_arrows_set_slot_offset(endless_arrows_, offset);
    // Shows the widget: the relation draws at least one mark.
    ui_endless_spool_arrows_set_groups(endless_arrows_, config);

    spdlog::debug("[{}] Endless arrows updated with {} slots", get_name(), slot_count);
}

// Step progress, start_operation, preheat methods moved to AmsOperationSidebar

// Public API

void AmsPanel::refresh_slots() {
    if (!panel_ || !subjects_initialized_) {
        return;
    }

    update_slot_colors();
    // One reading of the system info serves both the bay states and the path canvas.
    const AmsBackend* backend = AmsState::instance().get_backend();
    const auto info = AmsState::instance().system_info();
    if (backend && info)
        helix::ui::ams_detail_sync_slot_states(slot_widgets_, current_slot_count_, *info);

    int current_slot = lv_subject_get_int(AmsState::instance().get_current_slot_subject());
    update_current_slot_highlight(current_slot);

    // A per-slot status change (e.g. idle-lane unload, #1045) must also
    // re-read the backend's per-slot filament segments so a now-empty lane's
    // stale lane→hub tube is cleared. update_path_canvas_from_backend() reads
    // get_slot_filament_segment() live and repaints the canvas. It internally
    // guards against a missing canvas (ams_detail_setup_path_canvas() returns
    // early when canvas/backend is null) and never writes slot subjects, so it
    // can't recurse back into a slots_version bump.
    if (backend && info)
        relayout_if_capped(
            ams_detail_setup_path_canvas(path_canvas_, slot_grid_, kAllUnits, backend, *info));
}

// UI Update Handlers

void AmsPanel::update_slot_colors() {
    int slot_count = lv_subject_get_int(AmsState::instance().get_slot_count_subject());

    for (int i = 0; i < kMaxVisibleSlots; ++i) {
        if (!slot_widgets_[i]) {
            continue;
        }

        if (i >= slot_count) {
            lv_obj_set_hidden(slot_widgets_[i], true);
            continue;
        }

        lv_obj_set_hidden(slot_widgets_[i], false);

        // Material and fill are not pushed here: the ams_slot widget observes its
        // own per-slot subjects (AmsState::get_slot_material_subject /
        // get_slot_fill_subject), written by sync_from_backend. Observing in the
        // widget keeps every panel that hosts an ams_slot reactive (#1065), so no
        // container re-reads them imperatively. Only non-subject state (tool
        // badge, error indicator) is refreshed from the backend here.
        ui_ams_slot_refresh(slot_widgets_[i]);
    }
}

void AmsPanel::update_current_slot_highlight(int slot_index) {
    // NOTE: Visual highlight (border + glow) on spool_container is fully handled
    // by slot-level observers in ui_ams_slot.cpp (apply_current_slot_highlight).
    // Loaded card display is handled by sidebar's own current_slot observer.

    // Update bypass-related state for path canvas visualization
    AmsBackend* backend = AmsState::instance().get_backend();
    const bool bypass_active = slot_index == -2 && backend && backend->is_bypass_active() &&
                               helix::ui::bypass_filament_at_toolhead(backend->get_system_info());

    if (path_canvas_) {
        ui_filament_path_canvas_set_bypass_active(path_canvas_, bypass_active);
    }
}

// Event Callbacks

void AmsPanel::on_bypass_spool_clicked(void* user_data) {
    auto* self = static_cast<AmsPanel*>(user_data);
    if (self) {
        self->handle_bypass_spool_click();
    }
}

void AmsPanel::handle_bypass_spool_click() {
    helix::ui::show_external_spool_menu(parent_screen_, path_canvas_, context_menu_,
                                        helix::ui::sidebar_external_spool_hooks(sidebar_.get()),
                                        /*at_tap=*/true);
}

void AmsPanel::on_buffer_clicked(void* user_data) {
    auto* self = static_cast<AmsPanel*>(user_data);
    if (self) {
        self->handle_buffer_click();
    }
}

#if HELIX_HAS_PATH_SENSORS
void AmsPanel::on_sensor_mark_clicked(void* user_data) {
    auto* self = static_cast<AmsPanel*>(user_data);
    if (self && self->parent_screen_) {
        helix::ui::get_ams_path_sensors_overlay().show(self->parent_screen_);
    }
}
#endif

void AmsPanel::handle_buffer_click() {
    if (!AmsState::instance().get_backend())
        return;
    BufferStatusModal::show_for(-1);
}

void AmsPanel::on_path_slot_clicked(int slot_index, void* user_data) {
    auto* self = static_cast<AmsPanel*>(user_data);
    if (!self) {
        return;
    }

    spdlog::info("[AmsPanel] Path slot {} clicked - opening context menu", slot_index);

    // Tapping the filament tube/line opens the per-slot context menu (Load /
    // Unload / Eject / Edit / …) — the same AmsContextMenu the spool box opens
    // — rather than firing an unconfirmed load/swap directly. This prevents
    // accidental tool changes from a stray tap on the path canvas. The canvas
    // slot callback only carries a slot index (no click point), so anchor the
    // menu to the canvas widget and let it position itself.
    int slot_count = lv_subject_get_int(AmsState::instance().get_slot_count_subject());
    if (slot_index < 0 || slot_index >= slot_count) {
        spdlog::warn("[AmsPanel] Ignoring path click - invalid slot {} (slot_count={})", slot_index,
                     slot_count);
        return;
    }

    if (!self->path_canvas_) {
        return;
    }

    // Capture the live touch point so the menu pops up at the tap location.
    // This runs synchronously inside the canvas's input event handler, so the
    // active indev still reports the press coordinates.
    lv_point_t click_pt = {0, 0};
    if (lv_indev_t* indev = lv_indev_active()) {
        lv_indev_get_point(indev, &click_pt);
    }

    self->show_context_menu(slot_index, self->path_canvas_, click_pt);
}

void AmsPanel::on_path_toolhead_clicked(int slot_index, void* user_data) {
    auto* self = static_cast<AmsPanel*>(user_data);
    if (!self) {
        return;
    }

    // A head showing filament no lane owns asks what it is, the prompt AmsState
    // raises on its own for that state.
    if (slot_index < 0) {
        if (AmsState::instance().unclaimed_toolhead_now()) {
            helix::ui::UnclaimedToolheadModal::offer();
        }
        return;
    }

    // A head tap mounts that head's tool. Its own tube and spool open the slot
    // menu instead (on_path_slot_clicked), so a tap meant for the filament
    // never moves the carriage.
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        return;
    }
    const AmsSystemInfo info = backend->get_system_info();
    const SlotInfo* slot = info.get_slot_global(slot_index);
    if (!slot || slot->mapped_tool < 0) {
        on_path_slot_clicked(slot_index, user_data);
        return;
    }

    spdlog::info("[AmsPanel] Toolhead {} (T{}) clicked", slot_index, slot->mapped_tool);
    const auto verdict = helix::ui::offer_tool_change(self->printer_state_, slot->mapped_tool);
    // The mounted head's tap is the slot menu's, the same as its tube's.
    if (verdict == helix::ui::ToolChangeVerdict::AlreadyActive) {
        on_path_slot_clicked(slot_index, user_data);
    }
}

void AmsPanel::on_path_hub_clicked_thunk(lv_point_t click_pt, void* user_data) {
    auto* self = static_cast<AmsPanel*>(user_data);
    if (!self) {
        return;
    }
    self->on_path_hub_clicked(click_pt);
}

void AmsPanel::on_path_hub_clicked(lv_point_t click_pt) {
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend || !backend->supports_gate_select()) {
        return; // Selector/Happy Hare backends only
    }
    selector_menu_ = std::make_unique<helix::ui::AmsSelectorMenu>();
    selector_menu_->set_action_callback([](helix::ui::AmsSelectorMenu::SelectorAction a) {
        helix::ui::ams_dispatch_selector_action(a);
    });
    selector_menu_->show_at(parent_screen_, path_canvas_, click_pt, backend);
}

void AmsPanel::on_slot_clicked(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[AmsPanel] on_slot_clicked");
    auto* self = static_cast<AmsPanel*>(lv_event_get_user_data(e));
    if (self) {
        // Use current_target (widget callback was registered on) not target (originally clicked
        // child)
        lv_obj_t* slot = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
        auto slot_index = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(slot)));
        self->handle_slot_tap(slot_index);
    }
    LVGL_SAFE_EVENT_CB_END();
}

// Observer Callbacks live as lambdas in init_subjects().

// Action Handlers

void AmsPanel::handle_slot_tap(int slot_index) {
    spdlog::info("[{}] Slot {} tapped", get_name(), slot_index);

    // Validate slot index against configured slot count
    int slot_count = lv_subject_get_int(AmsState::instance().get_slot_count_subject());
    if (slot_index < 0 || slot_index >= slot_count) {
        spdlog::warn("[{}] Invalid slot index {} (slot_count={})", get_name(), slot_index,
                     slot_count);
        return;
    }

    if (slot_index >= 0 && slot_index < kMaxVisibleSlots && slot_widgets_[slot_index]) {
        show_context_menu(slot_index, slot_widgets_[slot_index]);
    }
}

// Context Menu Management (delegates to helix::ui::open_slot_context_menu)

void AmsPanel::show_context_menu(int slot_index, lv_obj_t* near_widget,
                                 std::optional<lv_point_t> tap) {
    if (!parent_screen_ || !near_widget) {
        return;
    }

    if (!context_menu_) {
        context_menu_ = std::make_unique<helix::ui::AmsContextMenu>();
    }

    helix::ui::SlotMenuHost host;
    host.parent_screen = parent_screen_;
    host.api = api_;
    host.log_tag = "[AmsPanel]";
    host.path_canvas = [this]() -> lv_obj_t* { return path_canvas_; };
    host.sidebar = [this] { return sidebar_.get(); };
    helix::ui::open_slot_context_menu(*context_menu_, host, slot_index, near_widget, tap);
}

void AmsPanel::show_loading_error_modal() {
    if (!parent_screen_) {
        spdlog::warn("[{}] Cannot show error modal - no parent screen", get_name());
        return;
    }

    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        return;
    }

    // A backend that publishes its own fault owns the surface: AmsErrorBridge
    // presents current_error() with that backend's title, wording and recovery
    // actions. This dialog is the fallback for the ones that do not, and firing
    // both stacks two dialogs on one fault.
    if (backend->current_error().has_value()) {
        return;
    }

    // Create modal on first use (lazy initialization)
    if (!error_modal_) {
        error_modal_ = std::make_unique<helix::ui::AmsLoadingErrorModal>();
    }

    AmsSystemInfo info = backend->get_system_info();
    // A fixed phrase is stored as its catalog key; firmware text passes through.
    std::string error_message = lv_tr(info.operation_detail.c_str());
    if (error_message.empty()) {
        error_message = lv_tr("An error occurred during filament loading.");
    }

    // Store slot for retry
    int retry_slot = info.current_slot;

    helix::ui::show_ams_error_dialog(
        *error_modal_, parent_screen_, error_message, retry_slot,
        [this]() { error_modal_dismiss_time_ = std::chrono::steady_clock::now(); },
        [this, retry_slot]() {
            // Retry load operation for the same slot
            if (retry_slot >= 0) {
                AmsBackend* backend = AmsState::instance().get_backend();
                if (backend) {
                    spdlog::info("[AmsPanel] Retrying load for slot {}", retry_slot);
                    // Reset the AMS first, then load
                    backend->reset();
                    if (this->sidebar_) {
                        this->sidebar_->handle_load_with_preheat(retry_slot);
                    }
                }
            }
        });
}

namespace helix::ui {

void show_ams_error_dialog(AmsLoadingErrorModal& modal, lv_obj_t* parent,
                           const std::string& message, int slot, std::function<void()> on_dismissed,
                           AmsLoadingErrorModal::RetryCallback retry) {
    // Clear backend error state when user dismisses (Close/X/Cancel/backdrop).
    // AFC maintains a persistent message_queue and error_state that won't clear
    // until RESET_FAILURE + AFC_CLEAR_MESSAGE are sent. Without this, the error
    // dialog reappears immediately because AFC keeps reporting ERROR. (#497)
    modal.set_dismiss_callback([slot, on_dismissed = std::move(on_dismissed)]() {
        if (on_dismissed) {
            on_dismissed();
        }
        AmsBackend* backend = AmsState::instance().get_backend();
        if (!backend) {
            return;
        }

        // Backends with a persistent message/error queue (AFC) must clear it on
        // dismiss or the error dialog re-fires immediately (#497). clear_fault()
        // owns that sequence for every backend.
        spdlog::info("[AmsPanel] Clearing error state on dismiss (type={})",
                     ams_type_to_string(backend->get_type()));
        backend->clear_fault(slot);
    });

    // Some firmware welds a monospace position diagram onto its lane faults,
    // which our proportional font renders as noise (#1184). Publish the stop
    // point to the modal's <fault_path> graphic and drop the art rows from the
    // text. An unrecognised message sets the subject to 0 (graphic hidden) and
    // comes back unchanged, so a backend whose faults carry no position clears
    // a previous fault's marker rather than inheriting it.
    modal.show(parent, fault_path_apply(message), std::move(retry));
}

AmsStandingFaultDialog::AmsStandingFaultDialog(PrinterState& printer) : printer_(printer) {
    auto& ams = AmsState::instance();
    action_observer_ = observe<int>(
        ams.get_ams_action_subject(), this,
        [](AmsStandingFaultDialog* self, int) { self->evaluate(); }, ams.get_subjects_lifetime());
    // RAW_PRINT_STATE_OK: the printer's own pause is what a filament fault
    // stops the print with.
    print_state_observer_ = observe<int>(
        printer_.print_state().get_print_state_enum_subject(), this,
        [](AmsStandingFaultDialog* self, int) { self->evaluate(); },
        printer_.get_subjects_lifetime());
    // The stop reason can land after the pause, read from gcode_store.
    stop_reason_observer_ = observe<const char*>(
        printer_.print_state().get_print_stop_reason_subject(), this,
        [](AmsStandingFaultDialog* self, const char*) { self->evaluate(); },
        printer_.get_subjects_lifetime());
}

void AmsStandingFaultDialog::evaluate() {
    auto& print = printer_.print_state();
    // RAW_PRINT_STATE_OK: see the print-state observer in the constructor.
    const PrintJobState job = print.get_print_job_state();
    const bool paused = job == PrintJobState::PAUSED;
    const bool printing = job == PrintJobState::PRINTING;
    auto& ams = AmsState::instance();
    ams.refresh_fault_cause();
    const auto ev = ams.standing_fault();
    const StandingFaultStep step =
        trigger_.update(ev.has_value(), paused, printing, !ams.fault_cause().empty());
    if (!trigger_.raised()) {
        if (modal_) {
            modal_->dismiss_silently();
        }
        return;
    }
    // A fault the user closed stays closed when its cause arrives.
    if (step == StandingFaultStep::None || (step == StandingFaultStep::Explain && !is_visible())) {
        return;
    }
    spdlog::info("[AmsStandingFaultDialog] filament fault: {}", ev->detail);
    ensure_ams_widgets_registered();
    if (!modal_) {
        modal_ = std::make_unique<AmsLoadingErrorModal>();
    }
    // The cause that now explains the fault replaces the backend's own text.
    modal_->dismiss_silently();
    show_ams_error_dialog(*modal_, lv_screen_active(), ev->detail,
                          ams.get_backend()->get_system_info().current_slot, nullptr,
                          []() { navigate_to_ams_panel(); });
}

void init_ams_standing_fault_dialog() {
    helix::lazy_global<AmsStandingFaultDialog>("AmsStandingFaultDialog", get_printer_state());
}

} // namespace helix::ui

void AmsPanel::dismiss_error_modal_silently(const char* reason) {
    if (!error_modal_ || !error_modal_->is_visible()) {
        return;
    }

    spdlog::info("[{}] Auto-dismissing filament error dialog: {}", get_name(), reason);
    // dismiss_silently() skips the dismiss callback, which would send
    // fault-clearing gcode for a fault that is already gone and arm the 3s
    // re-show cooldown against a genuinely new error (#1185).
    error_modal_->dismiss_silently();
}

// Global Instance

static helix::ui::WidgetRef s_ams_panel_obj;
// Theme generation the cached tree was built under; its widgets keep the
// colours they were created with.
static int s_ams_panel_theme_gen = 0;

// The shared sequence lives in helix::ui::teardown_overlay_ui(); this site
// differs from OverlayBase::destroy_overlay_ui() only in the two things a
// site is allowed to differ in:
//   1. DetachSubtree deletion — the root contains grid/flex layouts whose
//      grid_update/flex_update must be structurally unable to race teardown
//      (#983).
//   2. clear_panel_reference() as the before-delete hook — it destroys the
//      sidebar/context-menu/modal sub-objects that own widgets in this
//      subtree, so it must run while the tree is still attached.
namespace {
bool teardown_ams_panel_ui(std::function<bool()> keep_after_drain);
} // namespace

void helix::ui::destroy_ams_panel_ui() {
    teardown_ams_panel_ui(nullptr);
}

namespace {

// With @p keep_after_drain, a tree it keeps stays as it was, released to no one.
bool teardown_ams_panel_ui(std::function<bool()> keep_after_drain) {
    auto hooks = helix::ui::TeardownHooks::before([]() {
        if (auto* panel = helix::lazy_global_if_exists<AmsPanel>()) {
            panel->clear_panel_reference();
        }
    });
    const bool conditional = static_cast<bool>(keep_after_drain);
    hooks.keep_after_drain = std::move(keep_after_drain);
    const bool deleted = helix::ui::teardown_overlay_ui(s_ams_panel_obj, "AmsPanel",
                                                        helix::ui::TeardownDelete::DetachSubtree,
                                                        nullptr, std::move(hooks));
    if (conditional && !deleted) {
        return false;
    }

    helix::ui::SideBand::notify_released(helix::ui::SideBandContent::Ams);

    // Note: Widget registrations remain (LVGL doesn't support unregistration)
    // Note: the AmsPanel instance stays for state preservation
    return deleted;
}

} // namespace

bool helix::ui::drop_hidden_ams_panel_ui(const std::function<bool()>& also_keep) {
    auto keep = [also_keep]() {
        return helix::nav::is_showing(s_ams_panel_obj) || (also_keep && also_keep());
    };
    if (!s_ams_panel_obj || keep()) {
        return false;
    }
    return teardown_ams_panel_ui(keep);
}

AmsPanel& get_global_ams_panel() {
    AmsPanel& panel = helix::lazy_global_with_teardown<AmsPanel>(
        "AmsPanel", helix::ui::destroy_ams_panel_ui, get_printer_state(), get_moonraker_api());

    const int theme_gen = lv_subject_get_int(theme_manager_get_changed_subject());
    if (s_ams_panel_obj && s_ams_panel_theme_gen != theme_gen &&
        !helix::nav::is_showing(s_ams_panel_obj)) {
        helix::ui::destroy_ams_panel_ui();
    }

    // Lazy create the panel UI if not yet created
    if (!s_ams_panel_obj) {
        s_ams_panel_theme_gen = theme_gen;
        // Ensure widgets and XML are registered
        ensure_ams_widgets_registered();

        // Initialize AmsState subjects BEFORE XML creation so bindings work
        AmsState::instance().init_subjects(true);

        lv_obj_t* screen = lv_screen_active();
        s_ams_panel_obj = helix::ui::create_xml_hidden(screen, "ams_panel");

        if (s_ams_panel_obj) {
            // Initialize panel observers (AmsState already initialized above)
            if (!panel.are_subjects_initialized()) {
                panel.init_subjects();
            }

            // Setup the panel
            panel.setup(s_ams_panel_obj, screen);
            lv_obj_set_hidden(s_ams_panel_obj, true); // Hidden by default

            // Kept alive between opens where keeps_closed_trees() holds: building
            // it is most of an open's cost on slow hardware. Closing runs
            // AmsPanel::on_closed(); a close on a smaller board, memory pressure, a
            // theme change, a hot reload, a printer switch and the unit-count flip
            // drop the tree. open_ams_detail_panel() registers the overlay and its
            // close callback on every open.
            helix::nav::register_overlay(s_ams_panel_obj, &panel);

            spdlog::info("[AMS Panel] Lazy-created panel UI");
        } else {
            spdlog::error("[AMS Panel] Failed to create panel from XML");
        }
    }

    return panel;
}

AmsPanel* get_existing_ams_panel() {
    return helix::lazy_global_if_exists<AmsPanel>();
}
