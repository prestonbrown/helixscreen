// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_print_status.h"

#include "ui_ams_current_tool.h"
#include "ui_breakpoint.h"
#include "ui_callback_helpers.h"
#include "ui_camera_switch_menu.h"
#include "ui_error_reporting.h"
#include "ui_event_safety.h"
#include "ui_exclude_object_badges.h"
#include "ui_fan_control_overlay.h"
#include "ui_filament_mapping_card.h"
#include "ui_gcode_viewer.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_next_tick.h"
#include "ui_overlay_temp_graph.h"
#include "ui_panel_common.h"
#include "ui_panel_filament.h"
#include "ui_panel_print_select.h"
#include "ui_pause_markers.h"
#include "ui_print_start_controller.h"
#include "ui_temperature_utils.h"
#include "ui_toast_manager.h"
#include "ui_utils.h"

#include "active_print_render.h"
#include "ams_state.h"
#include "app_constants.h"
#include "app_globals.h"
#include "bed_dimensions.h"
#include "camera_fullscreen.h"
#include "camera_view_settings.h"
#include "config.h"
#include "core/file_io.h"
#include "core/gcode_filename.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "core/timer_guard.h"
#include "core/update_queue.h"
#include "device_display_name.h"
#include "display_format.h"
#include "display_manager.h"
#include "display_numbering.h"
#include "display_settings_manager.h"
#include "filament_mapper.h"
#include "filament_sensor_manager.h"
#include "format_utils.h"
#include "gcode_parser.h"
#include "gcode_preview_fetcher.h"
#include "gcode_preview_setup.h"
#include "gcode_render_mode_policy.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "home_macro_run.h"
#include "i_moonraker_api.h"
#include "job_queue_state.h"
#include "layout_manager.h"
#include "led/led_controller.h"
#include "lvgl.h"
#include "memory_monitor.h"
#include "memory_utils.h"
#include "non_filament_pause.h"
#include "notice.h"
#include "pre_start_exclude.h"
#include "preprint_predictor.h"
#include "print_completion.h"
#include "print_start_checks.h"
#include "print_status_layout_decision.h"
#include "print_status_preview_decision.h"
#include "printer_capabilities_state.h"
#include "printer_fan_state.h"
#include "printer_motion_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "runtime_config.h"
#include "settings_manager.h"
#include "standard_macros.h"
#include "start_estimator.h"
#include "system/crash_handler.h"
#include "system/subject_registry.h"
#include "system/usage_actions.h"
#include "target_tool.h"
#include "theme_manager.h"
#include "tool_state.h"
#include "tune_controller.h"
#include "ui/ui_widget_helpers.h"
#include "webcam_selection.h"
#include "wizard_config_paths.h"
#include "z_offset_utils.h"

#include <spdlog/spdlog.h>

using namespace helix;
using helix::gcode::resolve_gcode_filename;

namespace tio = helix::text_io;

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <set>
#include <vector>

// Take the panel's LV_EVENT_DELETE hook, and the viewer-leaves observer installed
// beside it, off the tree @p root names and clear the tracking pointer. Both carry
// the panel's `this`, and the tree can outlive the panel. The lv_is_initialized()
// guard is what makes this safe from ~PrintStatusPanel(), which can run during
// static destruction after lv_deinit(). Shared by every uninstall path (the
// destructor, explicit teardown, the re-install in create() and a half-built
// create()) so they cannot drift apart.
static void uninstall_root_delete_hook(lv_obj_t*& root, lv_event_cb_t cb, void* owner) {
    if (root != nullptr && lv_is_initialized()) {
        lv_obj_remove_event_cb_with_user_data(root, cb, owner);
        helix::ui::temperature::stop_viewer_leaves(root);
    }
    root = nullptr;
}

// ID of the MemoryMonitor pressure responder. 0 means "not registered".
// Registered lazily on first push_overlay(); unregistered in the static
// panel-destroy callback to prevent calls into a destroyed singleton.
static helix::MemoryMonitor::PressureResponderId s_memory_responder_id = 0;

// Each print status tree this process creates takes the next number, so every
// creation and destruction line names its tree, and a repeat creation can say
// how the tree before it died.
using helix::ui::PrintStatusTreeDestroyCause;

static int s_tree_number = 0;
static int s_last_destroyed_tree = 0;
static PrintStatusTreeDestroyCause s_last_destroy_cause = PrintStatusTreeDestroyCause::OverlayClose;
static PrintState s_last_destroy_state = PrintState::Idle;

static void log_tree_destroyed(PrintStatusTreeDestroyCause cause, PrintState state) {
    s_last_destroyed_tree = s_tree_number;
    s_last_destroy_cause = cause;
    s_last_destroy_state = state;
    spdlog::debug("[PrintStatusPanel] Print status tree #{} destroyed: {} while {}", s_tree_number,
                  helix::ui::print_status_tree_destroy_cause_name(cause), print_state_name(state));
}

// On a device logging at WARN a repeat creation is the only trace that the
// preview was rebuilt, so print_status_recreation_warns() decides its level.
static void log_tree_created(PrintState state, size_t available_mb) {
    ++s_tree_number;
    if (s_tree_number == 1) {
        spdlog::debug("[PrintStatusPanel] Print status tree #1 created while {} ({}MB available)",
                      print_state_name(state), available_mb);
        return;
    }
    const bool destruction_recorded = s_last_destroyed_tree == s_tree_number - 1;
    const spdlog::level::level_enum level =
        helix::ui::print_status_recreation_warns(state, destruction_recorded, s_last_destroy_cause,
                                                 s_last_destroy_state)
            ? spdlog::level::warn
            : spdlog::level::info;
    if (destruction_recorded) {
        spdlog::log(level,
                    "[PrintStatusPanel] Print status tree #{} created while {} ({}MB available); "
                    "tree #{} was destroyed: {} while {}",
                    s_tree_number, print_state_name(state), available_mb, s_last_destroyed_tree,
                    helix::ui::print_status_tree_destroy_cause_name(s_last_destroy_cause),
                    print_state_name(s_last_destroy_state));
    } else {
        spdlog::log(level,
                    "[PrintStatusPanel] Print status tree #{} created while {} ({}MB available); "
                    "tree #{} has no recorded destruction",
                    s_tree_number, print_state_name(state), available_mb, s_tree_number - 1);
    }
}

using helix::ui::find_required;
using helix::ui::observe;
using helix::ui::observe_print_state;

PrintStatusPanel& get_global_print_status_panel() {
    return helix::lazy_global_with_teardown<PrintStatusPanel>(
        "PrintStatusPanel",
        []() {
            if (s_memory_responder_id != 0) {
                helix::MemoryMonitor::instance().remove_pressure_responder(s_memory_responder_id);
                s_memory_responder_id = 0;
            }
            PrintStatusPanel::destroy_cached_overlay(
                PrintStatusTreeDestroyCause::PanelRegistryTeardown);
        },
        get_printer_state(), nullptr);
}

// Drop the cached widget tree if we can, to reclaim ~400-800KB.
// Safe to call from any thread — hops to UI thread via queue_update and
// bails out if the overlay is currently visible. No-op when there's no
// cached tree (e.g. print status was never opened this session).
static void try_reclaim_cached_print_status() {
    helix::ui::queue_update("ui_panel_print_status::try_reclaim_cached_print_status", []() {
        lv_obj_t* tree = PrintStatusPanel::get_cached_overlay();
        if (!tree) {
            return;
        }
        if (helix::nav::is_in_stack(tree)) {
            spdlog::debug(
                "[PrintStatusPanel] Cached tree is currently visible, skipping memory reclaim");
            return;
        }
        spdlog::warn("[PrintStatusPanel] Pressure response: destroying cached overlay tree");
        // The next push_overlay() recreates the tree.
        PrintStatusPanel::destroy_cached_overlay(PrintStatusTreeDestroyCause::MemoryReclaim);
    });
}

namespace {

// Whether a close keeps the print status tree: keeps_closed_ui_trees(), and never
// while memory is low, which gives the tree back on every platform.
bool keep_trees_at_close(const helix::MemoryInfo& mem) {
    return mem.keeps_closed_ui_trees() && !mem.is_low_memory();
}

// Both stand in for a lower layer: print start navigation asks for the screen, and
// the completion alert asks whether the user is already watching it.
const helix::UiRequestRegistration s_open_print_status_registration{
    helix::UiRequestKind::OpenPrintStatus, [](const helix::UiRequest&) {
        lv_obj_t* cached = PrintStatusPanel::get_cached_overlay();
        if (cached && helix::nav::is_in_stack(cached)) {
            spdlog::debug("[PrintStartNav] Print status already on stack — skip auto-nav");
            return;
        }
        PrintStatusPanel::push_overlay(lv_screen_active());
    }};

const bool s_print_status_shown_query_installed =
    (helix::set_print_status_shown_query(
         []() { return helix::nav::is_in_stack(get_global_print_status_panel().get_panel()); }),
     true);
} // namespace

PrintStatusPanel::PrintStatusPanel(PrinterState& printer_state, IMoonrakerAPI* api)
    : printer_state_(printer_state), api_(api),
      preview_(get_name(), printer_state, lifecycle_,
               {[this](bool show) { show_gcode_viewer(show); },
                [this]() {
                    recompute_scoped_runout();
                    exclude_mode_.refresh_render_badges();
                },
                [this]() { return is_active_; }}),
      progress_text_(printer_state, lifecycle_),
      layout_fitter_(get_name(),
                     {&arrangement_subject_, &strip_stacked_subject_, &checklist_compact_subject_,
                      &uw_preview_w_subject_, &uw_printer_w_subject_, &uw_readouts_w_subject_,
                      &uw_actions_w_subject_, &lane_tray_subject_, &lane_tray_h_subject_,
                      &printer_tile_h_subject_, &uw_tune_w_subject_, &tune_h_subject_,
                      &print_controls_enabled_subject_, &tune_build_subject_},
                     {[this]() -> lv_obj_t* { return overlay_root_; },
                      [this]() { return subjects_initialized_; },
                      [this]() {
                          get_print_tune_overlay().prepare_inline(api_, printer_state_,
                                                                  parent_screen_);
                      },
                      [this](bool built) { on_tune_build_changed(built); }}),
      tiles_(printer_state, {[this]() -> lv_obj_t* { return overlay_root_; },
                             [this]() { return lifecycle_.state() != PrintState::Preparing; },
                             [this]() { return lifecycle_.speed_percent(); },
                             [this]() { return lifecycle_.flow_percent(); },
                             [this]() { return std::string(progress_text_.speed_text()); }}) {
    preview_.set_api(api);
    // Pre-init local subject used by observer callback below (fires immediately on subscribe)
    exclude_objects_available_subject_.init_int(0);

    // Death signal for every PrinterState-owned subject observed below. This panel
    // is a process-lifetime singleton (get_global_print_status_panel()), so it
    // routinely outlives a PrinterState::deinit_subjects() cycle — printer
    // switching in production, per-fixture teardown in tests. Without the token
    // each guard keeps a pointer to an observer node that reset()
    // already freed, and the next reset() calls lv_observer_delete() on freed
    // memory: SIGSEGV at lv_observer.c:584 dereferencing observer->subject.
    // Subjects owned by this panel or by other singletons take no token here.
    const SubjectLifetime ps_subjects = printer_state_.get_subjects_lifetime();

    temp_observers_.setup_sync(
        this, printer_state_, [](PrintStatusPanel* self, int) { self->on_temperature_changed(); },
        [](PrintStatusPanel* self, int) { self->on_temperature_changed(); },
        [](PrintStatusPanel* self, int) { self->on_temperature_changed(); },
        [](PrintStatusPanel* self, int) { self->on_temperature_changed(); });

    active_tool_observer_ = observe<int>(
        helix::ToolState::instance().get_active_tool_subject(), this,
        [](PrintStatusPanel* self, int) { self->on_temperature_changed(); },
        helix::ToolState::instance().get_subjects_lifetime());

    // Chamber chip: observe chamber temp, the effective setpoint and the
    // control mode — a set that lands without the temperature moving (M141
    // parking ≤40°C targets on the cooling fan) still changes the chip.
    chamber_temp_observer_ = observe<int>(
        printer_state_.temperature_state().get_chamber_temp_subject(), this,
        [](PrintStatusPanel* self, int) { self->tiles_.request_heater_update(); }, ps_subjects);
    chamber_target_observer_ = observe<int>(
        printer_state_.temperature_state().get_chamber_effective_target_subject(), this,
        [](PrintStatusPanel* self, int) { self->tiles_.request_heater_update(); }, ps_subjects);
    chamber_mode_observer_ = observe<int>(
        printer_state_.temperature_state().get_chamber_mode_subject(), this,
        [](PrintStatusPanel* self, int) { self->tiles_.request_heater_update(); }, ps_subjects);

    print_progress_observer_ = observe<int>(
        printer_state_.print_state().get_print_progress_subject(), this,
        [](PrintStatusPanel* self, int progress) { self->on_print_progress_changed(progress); },
        ps_subjects);
    print_state_observer_ = observe_print_state<PrintStatusPanel>(
        // RAW_PRINT_STATE_OK: the panel's lifecycle_ adopts the published
        // PrintState; this observer feeds it the wire transition that
        // derive_print_state() needs alongside the live phase.
        printer_state_.print_state().get_print_state_enum_subject(), this,
        [](PrintStatusPanel* self, PrintJobState state) { self->on_print_state_changed(state); },
        ps_subjects);
    // The print's identity can change without the reported filename changing -
    // an override installed at commit, or released when a job is abandoned - so
    // the filename observer below is not enough on its own. ActivePrintMediaManager
    // observes this same epoch on its own; nothing here drives it, so the panel
    // and the manager cannot drift apart (prestonbrown/helixscreen#1339).
    print_identity_observer_ = observe<int>(
        printer_state_.print_state().get_print_identity_epoch_subject(), this,
        [](PrintStatusPanel* self, int /*epoch*/) {
            // No marker clearing here on purpose. decide_preview_action() already
            // compares BOTH markers against the new identity and reloads whichever
            // is stale; clearing by hand duplicates that, and clearing only the
            // thumbnail marker leaves the viewer holding the previous print's
            // geometry.
            self->preview_.ensure_current();
        },
        ps_subjects);

    print_filename_observer_ = observe<const char*>(
        printer_state_.print_state().get_print_filename_subject(), this,
        [](PrintStatusPanel* self, const char* filename) {
            self->on_print_filename_changed(filename);
        },
        ps_subjects);

    speed_factor_observer_ = observe<int>(
        printer_state_.motion_state().get_speed_factor_subject(), this,
        [](PrintStatusPanel* self, int speed) { self->on_speed_factor_changed(speed); },
        ps_subjects);
    flow_factor_observer_ = observe<int>(
        printer_state_.motion_state().get_flow_factor_subject(), this,
        [](PrintStatusPanel* self, int flow) { self->on_flow_factor_changed(flow); }, ps_subjects);
    // The speed/flow chip shows the live toolhead and extruder velocities.
    live_velocity_observer_ = observe<int>(
        printer_state_.motion_state().get_live_velocity_subject(), this,
        [](PrintStatusPanel* self, int) { self->update_speed_flow_text(); }, ps_subjects);
    max_accel_observer_ = observe<int>(
        printer_state_.motion_state().get_max_accel_subject(), this,
        [](PrintStatusPanel* self, int) { self->update_speed_flow_text(); }, ps_subjects);
    extruder_velocity_observer_ = observe<int>(
        printer_state_.motion_state().get_live_extruder_velocity_subject(), this,
        [](PrintStatusPanel* self, int) { self->update_speed_flow_text(); }, ps_subjects);
    gcode_z_offset_observer_ = observe<int>(
        printer_state_.motion_state().get_gcode_z_offset_subject(), this,
        [](PrintStatusPanel* self, int microns) { self->on_gcode_z_offset_changed(microns); },
        ps_subjects);

    print_layer_observer_ = observe<int>(
        printer_state_.print_state().get_print_layer_current_subject(), this,
        [](PrintStatusPanel* self, int layer) { self->on_print_layer_changed(layer); },
        ps_subjects);

    // Re-render layer text when Z position changes (Z updates more frequently than layer count)
    z_position_observer_ = observe<int>(
        printer_state_.motion_state().get_gcode_position_z_subject(), this,
        [](PrintStatusPanel* self, int) {
            int layer = lv_subject_get_int(
                self->printer_state_.print_state().get_print_layer_current_subject());
            self->on_print_layer_changed(layer);
        },
        ps_subjects);

    // Subscribe to wall-clock elapsed time (total_duration includes prep time)
    print_duration_observer_ = observe<int>(
        printer_state_.print_state().get_print_elapsed_subject(), this,
        [](PrintStatusPanel* self, int seconds) { self->on_print_duration_changed(seconds); },
        ps_subjects);
    print_time_left_observer_ = observe<int>(
        printer_state_.print_state().get_print_time_left_subject(), this,
        [](PrintStatusPanel* self, int seconds) { self->on_print_time_left_changed(seconds); },
        ps_subjects);

    print_start_phase_observer_ = observe<int>(
        printer_state_.print_state().get_print_start_phase_subject(), this,
        [](PrintStatusPanel* self, int phase) { self->on_print_start_phase_changed(phase); },
        ps_subjects);
    print_start_progress_observer_ = observe<int>(
        printer_state_.print_state().get_print_start_progress_subject(), this,
        [](PrintStatusPanel* self, int progress) {
            self->on_print_start_progress_changed(progress);
        },
        ps_subjects);
    preprint_remaining_observer_ = observe<int>(
        printer_state_.print_state().get_preprint_remaining_subject(), this,
        [](PrintStatusPanel* self, int seconds) { self->on_preprint_remaining_changed(seconds); },
        ps_subjects);
    preprint_elapsed_observer_ = observe<int>(
        printer_state_.print_state().get_preprint_elapsed_subject(), this,
        [](PrintStatusPanel* self, int seconds) { self->on_preprint_elapsed_changed(seconds); },
        ps_subjects);

    // The objects button needs [exclude_object] and a multi-object print;
    // either can arrive first.
    const auto refresh_available = [](PrintStatusPanel* self, int) {
        self->refresh_exclude_objects_available();
    };
    exclude_objects_observer_ =
        observe<int>(printer_state_.excluded_objects_state().get_defined_objects_version_subject(),
                     this, refresh_available, ps_subjects);
    exclude_object_capability_observer_ = observe<int>(
        printer_state_.capabilities_state().subject(helix::Capability::HasExcludeObject), this,
        refresh_available, ps_subjects);

    excluded_objects_version_observer_ = observe<int>(
        printer_state_.excluded_objects_state().get_excluded_objects_version_subject(), this,
        [](PrintStatusPanel* self, int) { self->update_objects_text(); }, ps_subjects);

    // The viewer's tool colors come from the filament colors (a Spoolman spool or
    // an AMS lane): re-apply them when the current color changes.
    ams_color_observer_ = observe<int>(
        AmsState::instance().get_current_color_subject(), this,
        [](PrintStatusPanel* self, int /*color_rgb*/) { self->preview_.apply_tool_colors(); },
        AmsState::instance().get_subjects_lifetime());

    tool_map_version_observer_ = observe<int>(
        AmsState::instance().get_tool_map_version_subject(), this,
        [](PrintStatusPanel* self, int /*version*/) { self->preview_.apply_tool_colors(); },
        AmsState::instance().get_subjects_lifetime());

    // Subscribe to the shared print thumbnail path. ActivePrintMediaManager is
    // its sole writer; this panel only reads it.
    // Use Dispatch::Immediate: the handler only hands the path to the preview
    // controller, which records it and sets the idle thumbnail (no observer
    // lifecycle changes), and set_print_thumbnail is always called from the UI
    // thread via queue_update.
    print_thumbnail_path_observer_ = ui::observe<const char*>(
        printer_state_.print_state().get_print_thumbnail_path_subject(), this,
        [](PrintStatusPanel* self, const char* path) {
            self->preview_.on_thumbnail_published(path);
        },
        ps_subjects, ui::Dispatch::Immediate);

#if defined(HELIX_PLATFORM_ESP32)
    // ESP32 has no disk thumbnail cache, so print_thumbnail_path carries the
    // no-thumbnail placeholder instead of a fetched file, and the image
    // arrives as a PSRAM buffer. Observe the generation counter
    // ActivePrintMediaManager bumps when it installs one. observe<int>
    // for the same reason as the path observer above: the handler only does
    // lv_image_set_src plus a shared_ptr swap (no observer lifecycle changes, no
    // widget destruction), and the setter always runs on the UI thread — so the
    // extra deferral would only add a frame and a stale-read window.
    print_psram_thumb_observer_ = ui::observe<int>(
        printer_state_.print_state().get_print_psram_thumb_gen_subject(), this,
        [](PrintStatusPanel* self, int /*gen*/) { self->preview_.apply_psram_thumbnail(); },
        ps_subjects, ui::Dispatch::Immediate);
#endif

    print_has_thumbnail_observer_ = observe<int>(
        printer_state_.print_state().get_print_has_thumbnail_subject(), this,
        [](PrintStatusPanel* self, int /*has*/) {
            if (self->is_active_) {
                self->apply_gcode_viewer_pause();
            }
        },
        ps_subjects);

    spdlog::debug("[{}] Subscribed to PrinterState subjects", get_name());

    gcode_render_mode_observer_ = observe<int>(
        DisplaySettingsManager::instance().subject_gcode_render_mode(), this,
        [](PrintStatusPanel* self, int mode) {
            // A command-line mode or HELIX_GCODE_MODE outranks the saved setting, so a
            // settings change (including the one the subject fires at startup with the
            // persisted value) must not reach the viewer while either is set.
            const auto* rt_config = get_runtime_config();
            const auto decision = helix::gcode_viewer::decide_preview_mode(
                rt_config ? rt_config->gcode_render_mode : -1,
                std::getenv("HELIX_GCODE_MODE") != nullptr, mode);
            if (decision.source == helix::gcode_viewer::PreviewModeSource::CommandLine ||
                decision.source == helix::gcode_viewer::PreviewModeSource::Environment) {
                spdlog::debug("[{}] Ignoring settings render mode {} - pinned above settings",
                              self->get_name(), mode);
                return;
            }
            spdlog::debug("[{}] G-code render mode changed from settings: {}", self->get_name(),
                          mode);
            if (self->gcode_viewer_ && self->is_active_) {
                // Apply the new render mode (skip "Thumbnail Only" mode = 3)
                if (mode == 3) {
                    self->show_gcode_viewer(false);
                } else {
                    auto render_mode = static_cast<GcodeViewerRenderMode>(mode);
                    helix::ui::gcode_viewer_set_render_mode(self->gcode_viewer_, render_mode);
                    // Update viewer mode subject to trigger XML visibility bindings
                    if (helix::ui::gcode_viewer_has_content(self->gcode_viewer_)) {
                        self->show_gcode_viewer(true);
                    }
                }
            }
        },
        DisplaySettingsManager::instance().get_subjects_lifetime());
    spdlog::debug("[{}] G-code render mode observer registered", get_name());

    // End-overlay visibility: derive three show_* bool subjects from print_outcome
    // and end_overlay_dismissed_. XML binds each overlay's hidden flag to a single
    // subject, avoiding the L042 two-observer race that made the error overlay
    // pop at startup when end_overlay_dismissed==0 unhide-raced the outcome check.
    print_outcome_observer_ = observe<int>(
        printer_state_.print_state().get_print_outcome_subject(), this,
        [](PrintStatusPanel* self, int) { self->recompute_end_overlay_visibility(); }, ps_subjects);
    recompute_end_overlay_visibility();

    runout_handler_ = std::make_unique<helix::ui::FilamentRunoutHandler>(api_);
    runout_handler_->set_wake([] {
        if (auto* dm = DisplayManager::instance())
            dm->wake_display();
    });
    spdlog::debug("[{}] Created filament runout handler", get_name());
}

PrintStatusPanel::~PrintStatusPanel() {
    // The widget tree can outlive this panel: StaticPanelRegistry::destroy_all()
    // runs before lv_deinit(), and destroy_overlay_ui()'s deletion is deferred.
    // Uninstall the delete hook while the object is still valid, or the tree's
    // eventual teardown would call on_root_deleted() on freed memory. A null
    // delete_hook_root_ means the tree already died (the hook fired) or the
    // explicit teardown path removed it — nothing left to uninstall.
    uninstall_root_delete_hook(delete_hook_root_, on_root_deleted, this);
    disarm_viewer_callbacks();

#if HELIX_HAS_CAMERA
    // The camera image can outlive this panel with the tree; clear it before
    // the stream frees the frame it shows.
    camera_view_.stop({preview_camera_image_});
#endif

    deinit_subjects();

    // Expire all outstanding async callback tokens before destroying resources
    lifetime_.invalidate();

    preview_.cancel_pending_load();
    cancel_preparing_show_timer();

    // ObserverGuard handles observer cleanup automatically
    resize_registered_ = false;

    preview_.discard_file();

    // CRITICAL: Check if LVGL is still initialized before calling LVGL functions.
    // During static destruction, LVGL may already be torn down.
    if (lv_is_initialized()) {
        // Note: lv_anim_delete() is NOT called here for bar widgets because
        // LVGL bar animations use var=&bar->cur_value_anim (internal struct),
        // not the bar object pointer. Passing the bar pointer misses the
        // animation entirely. lv_bar_destructor() handles cancellation
        // correctly using the internal pointers when lv_obj_delete() runs.

        // Deinit exclude manager before LVGL teardown
        if (exclude_manager_) {
            exclude_manager_->deinit();
        }
        // Modal subclasses (FilamentRunoutHandler's runout_modal_, etc.) use RAII cleanup
        // Their destructors will call hide() automatically
    }
}

// PANELBASE IMPLEMENTATION

void PrintStatusPanel::init_subjects() {
    if (subjects_initialized_) {
        spdlog::warn("[{}] init_subjects() called twice - ignoring", get_name());
        return;
    }

    // Display filename is handled by ActivePrintMediaManager via print_display_filename
    progress_text_.init_subjects(subjects_);
    UI_MANAGED_SUBJECT_STRING(objects_text_subject_, objects_text_buf_, "", "print_objects_text",
                              subjects_);
    // View toggle icon: starts as cube (progress view), flips to layers on complete view.
    // Populated lazily at first update (icon_cube const resolves only after globals load).
    UI_MANAGED_SUBJECT_STRING(view_toggle_icon_subject_, view_toggle_icon_buf_, "",
                              "view_toggle_icon", subjects_);
    light_timelapse_controls_.init_subjects();
    light_timelapse_controls_.set_api(api_);
    light_timelapse_controls_.set_printer_state(printer_state_);
    set_global_light_timelapse_controls(&light_timelapse_controls_);
    layer_pause_controls_.init_subjects(printer_state_);
    layer_pause_controls_.set_api(api_);

    UI_MANAGED_SUBJECT_INT(preparing_visible_subject_, 0, "preparing_visible", subjects_);
    UI_MANAGED_SUBJECT_INT(preparing_progress_subject_, 0, "preparing_progress", subjects_);

    // Viewer mode subject (0=thumbnail, 1=3D gcode viewer, 2=2D gcode viewer)
    UI_MANAGED_SUBJECT_INT(gcode_viewer_mode_subject_, 0, "gcode_viewer_mode", subjects_);
    // 1 while the viewer draws in 2D although 3D was asked for (memory budget,
    // GPU fallback); hides the 3D-only reset-view button.
    UI_MANAGED_SUBJECT_INT(preview_drawn_2d_subject_, 0, "print_preview_drawn_2d", subjects_);
    UI_MANAGED_SUBJECT_INT(exclude_map_active_subject_, 0, "exclude_map_active", subjects_);
    UI_MANAGED_SUBJECT_INT(camera_available_subject_, 0, "print_status_camera_available",
                           subjects_);
    UI_MANAGED_SUBJECT_INT(paused_row_count_subject_, 0, "print_more_paused_rows", subjects_);
    UI_MANAGED_SUBJECT_INT(paused_filament_subjects_[0], 0, "print_more_load_shown", subjects_);
    UI_MANAGED_SUBJECT_INT(paused_filament_subjects_[1], 0, "print_more_unload_shown", subjects_);
    UI_MANAGED_SUBJECT_INT(paused_filament_subjects_[2], 0, "print_more_purge_shown", subjects_);
    UI_MANAGED_SUBJECT_INT(paused_macro_subjects_[0], 0, "print_more_macro_1_shown", subjects_);
    UI_MANAGED_SUBJECT_INT(paused_macro_subjects_[1], 0, "print_more_macro_2_shown", subjects_);
    UI_MANAGED_SUBJECT_STRING_N(paused_name_subjects_[0], paused_name_bufs_[0].data(),
                                paused_name_bufs_[0].size(), "", "print_more_macro_1_name",
                                subjects_);
    UI_MANAGED_SUBJECT_STRING_N(paused_name_subjects_[1], paused_name_bufs_[1].data(),
                                paused_name_bufs_[1].size(), "", "print_more_macro_2_name",
                                subjects_);
    UI_MANAGED_SUBJECT_INT(camera_showing_subject_, 0, "print_status_camera_showing", subjects_);
    UI_MANAGED_SUBJECT_INT(camera_has_frame_subject_, 0, "print_status_camera_has_frame",
                           subjects_);
    UI_MANAGED_SUBJECT_INT(camera_switch_shown_subject_, 0, "print_status_camera_switch_shown",
                           subjects_);
    UI_MANAGED_SUBJECT_STRING_N(camera_name_subject_, camera_name_buf_.data(),
                                camera_name_buf_.size(), "", "print_status_camera_name", subjects_);
    UI_MANAGED_SUBJECT_INT(end_overlay_dismissed_subject_, 0, "end_overlay_dismissed", subjects_);

    UI_MANAGED_SUBJECT_INT(arrangement_subject_, 0, "ps_arrangement", subjects_);
    UI_MANAGED_SUBJECT_INT(strip_stacked_subject_, 0, "ps_strip_stacked", subjects_);
    UI_MANAGED_SUBJECT_INT(checklist_compact_subject_, 0, "ps_checklist_compact", subjects_);
    UI_MANAGED_SUBJECT_INT(uw_preview_w_subject_, 0, "ps_uw_preview_w", subjects_);
    UI_MANAGED_SUBJECT_INT(uw_printer_w_subject_, 0, "ps_uw_printer_w", subjects_);
    UI_MANAGED_SUBJECT_INT(uw_readouts_w_subject_, 0, "ps_uw_readouts_w", subjects_);
    UI_MANAGED_SUBJECT_INT(uw_actions_w_subject_, 0, "ps_uw_actions_w", subjects_);
    UI_MANAGED_SUBJECT_INT(lane_tray_subject_, 0, "ps_lane_tray", subjects_);
    UI_MANAGED_SUBJECT_INT(lane_tray_h_subject_, 0, "ps_lane_tray_h", subjects_);
    UI_MANAGED_SUBJECT_INT(printer_tile_h_subject_, lv_pct(100), "ps_printer_tile_h", subjects_);
    UI_MANAGED_SUBJECT_INT(uw_tune_w_subject_, 0, "ps_uw_tune_w", subjects_);
    UI_MANAGED_SUBJECT_INT(tune_h_subject_, 0, "ps_tune_h", subjects_);
    UI_MANAGED_SUBJECT_INT(tune_build_subject_, 0, "ps_tune_build", subjects_);
    tiles_.init_subjects(subjects_);

    // The camera subjects follow every input of their rule.
    {
        const auto camera_inputs_changed = [](PrintStatusPanel* self, int /*v*/) {
            self->update_preview_camera();
        };
        auto& caps = printer_state_.capabilities_state();
        camera_webcam_observer_ = observe<int>(caps.subject(helix::Capability::HasWebcam), this,
                                               camera_inputs_changed, caps.get_subjects_lifetime());
        camera_count_observer_ =
            observe<int>(caps.subject(helix::Capability::WebcamListGeneration), this,
                         camera_inputs_changed, caps.get_subjects_lifetime());
        camera_remote_observer_ =
            observe<int>(printer_state_.network_state().get_moonraker_is_remote_subject(), this,
                         camera_inputs_changed, printer_state_.get_subjects_lifetime());
        auto& display_settings = DisplaySettingsManager::instance();
        camera_choice_observer_ =
            observe<int>(display_settings.subject_print_status_show_camera(), this,
                         camera_inputs_changed, display_settings.get_subjects_lifetime());
        camera_exclude_map_observer_ = observe<int>(&exclude_map_active_subject_, this,
                                                    camera_inputs_changed, get_subjects_lifetime());
    }

    // Fan classification refresh: on discovery (structural, fans_version) and on
    // runtime part-fan reassignment as fans start/stop (primary_fans_version, #1124).
    {
        auto token = lifetime_.token();
        fans_version_observer_ = observe<int>(
            printer_state_.fan_state().get_fans_version_subject(), this,
            [token](PrintStatusPanel* self, int /*v*/) {
                if (token.expired())
                    return;
                self->bind_fan_observers();
            },
            printer_state_.get_subjects_lifetime());
    }
    {
        auto token = lifetime_.token();
        primary_fans_version_observer_ = observe<int>(
            printer_state_.fan_state().get_primary_fans_version_subject(), this,
            [token](PrintStatusPanel* self, int /*v*/) {
                if (token.expired())
                    return;
                self->bind_fan_observers();
            },
            printer_state_.get_subjects_lifetime());
    }

    // A new tier brings new fonts and tokens, so the arrangement and every
    // chip width change with it.
    {
        lv_subject_t* bp = lv_xml_get_subject(nullptr, helix::kBreakpointSubjectName);
        if (bp) {
            auto token = lifetime_.token();
            breakpoint_observer_ = observe<int>(
                bp, this,
                [token](PrintStatusPanel* self, int) {
                    if (token.expired())
                        return;
                    self->relayout();
                },
                subject_never_freed());
        }
    }

    // The strip's Up next row shows only with jobs queued, and the strip's
    // height counts it.
    if (JobQueueState* queue = get_job_queue_state()) {
        lv_subject_t* queued = lv_xml_get_subject(nullptr, "job_queue_count");
        if (queued) {
            auto token = lifetime_.token();
            job_queue_count_observer_ = observe<int>(
                queued, this,
                [token](PrintStatusPanel* self, int) {
                    if (token.expired())
                        return;
                    self->relayout();
                },
                queue->get_subjects_lifetime());
        }
    }

    // The lane tray shows, and takes its room, while the printer has a
    // filament system or several heads.
    {
        lv_subject_t* gate = lv_xml_get_subject(nullptr, "has_filament_system_or_multi_tool");
        if (gate) {
            auto token = lifetime_.token();
            lane_tray_gate_observer_ = observe<int>(
                gate, this,
                [token](PrintStatusPanel* self, int) {
                    if (token.expired())
                        return;
                    self->relayout();
                },
                helix::ui::TargetTool::instance().get_subjects_lifetime());
        }
        // Whether the tray has lanes to draw follows the filament system's
        // lanes. Most slot changes leave that alone, and the fitter publishes
        // only what moved; the tiles follow their own size change.
        auto& ams = AmsState::instance();
        if (ams.are_subjects_initialized()) {
            auto token = lifetime_.token();
            lane_tray_slots_observer_ = observe<int>(
                ams.get_slots_version_subject(), this,
                [token](PrintStatusPanel* self, int) {
                    if (token.expired())
                        return;
                    self->layout_fitter_.recompute();
                },
                ams.get_subjects_lifetime());
        }
        // A checklist that gains a step needs a row more of the job tile.
        if (lv_subject_t* steps = lv_xml_get_subject(nullptr, "ps_step_count")) {
            auto token = lifetime_.token();
            lane_tray_steps_observer_ = observe<int>(
                steps, this,
                [token](PrintStatusPanel* self, int) {
                    if (token.expired())
                        return;
                    self->layout_fitter_.recompute();
                },
                get_subjects_lifetime());
        }
    }

    // Print-scoped runout badge: the badge VALUE is AMS lane truth
    // (filament_exist via is_present), so it must refresh on BOTH triggers:
    //   1. the motion-sensor runout subject (a sensor edge), and
    //   2. AMS lane-presence changes (slots_version, bumped whenever slot data
    //      mutates) — so a lane emptying mid-print without a motion-sensor edge
    //      still refreshes the badge.
    // The gcode-load / state-change paths also call recompute directly so a
    // newly-parsed file refreshes the badge even if neither subject moved.
    {
        lv_subject_t* s = FilamentSensorManager::instance().get_runout_detected_subject();
        if (s) {
            auto token = lifetime_.token();
            scoped_runout_observer_ = observe<int>(
                s, this,
                [token](PrintStatusPanel* self, int) {
                    if (token.expired())
                        return;
                    self->recompute_scoped_runout();
                },
                FilamentSensorManager::instance().subjects_lifetime());
        }
    }
    {
        lv_subject_t* s = AmsState::instance().get_slots_version_subject();
        if (s) {
            auto token = lifetime_.token();
            scoped_runout_slots_observer_ = observe<int>(
                s, this,
                [token](PrintStatusPanel* self, int) {
                    if (token.expired())
                        return;
                    self->recompute_scoped_runout();
                    // Slot data changed: a lane's color may have. The two
                    // observers above only cover the ACTIVE lane's color and an
                    // explicit tool→slot remap, so a NON-active lane's color
                    // reaches the live preview only from here.
                    // PrintSelectDetailView refreshes its preview from this
                    // subject too; without this observer the file browser's
                    // preview follows a lane's new color and the print-status
                    // preview does not.
                    self->preview_.apply_tool_colors();
                },
                AmsState::instance().get_subjects_lifetime());
        }
    }

    end_overlay_dismissed_observer_ = observe<int>(
        &end_overlay_dismissed_subject_, this,
        [](PrintStatusPanel* self, int) { self->recompute_end_overlay_visibility(); },
        get_subjects_lifetime());

    // Derived show flags, computed in recompute_end_overlay_visibility() from
    // print_outcome + end_overlay_dismissed. Each overlay's hidden flag binds
    // to one of them, never to a pair of XML bind_flag observers: those race
    // (issue L042).
    UI_MANAGED_SUBJECT_INT(show_complete_overlay_subject_, 0, "show_complete_overlay", subjects_);
    UI_MANAGED_SUBJECT_INT(show_cancelled_overlay_subject_, 0, "show_cancelled_overlay", subjects_);
    UI_MANAGED_SUBJECT_INT(show_error_overlay_subject_, 0, "show_error_overlay", subjects_);

    // Pause overlay subjects + observer on print_stop_reason. The state-based
    // visibility (show_paused_overlay) is driven from on_print_state_changed(),
    // which already runs on every PrintJobState transition. The reason text,
    // however, can arrive while the printer remains in PAUSED (a later
    // print_stats.message, or an error read back from gcode_store), so we also
    // recompute on reason change.
    UI_MANAGED_SUBJECT_INT(show_paused_overlay_subject_, 0, "show_paused_overlay", subjects_);
    UI_MANAGED_SUBJECT_STRING(print_pause_reason_subject_, print_pause_reason_buf_, "",
                              "print_pause_reason", subjects_);
    UI_MANAGED_SUBJECT_INT(print_pause_reason_visible_subject_, 0, "print_pause_reason_visible",
                           subjects_);
    print_stop_reason_observer_ = observe<const char*>(
        printer_state_.print_state().get_print_stop_reason_subject(), this,
        [](PrintStatusPanel* self, const char*) { self->recompute_paused_overlay_visibility(); },
        printer_state_.get_subjects_lifetime());

    // Re-evaluate the paused overlay whenever the shared controller's pending
    // action flips (optimistic Pausing/Resuming) — decoupled from our own
    // print_state_enum observer to avoid an ordering race between the two.
    // The paused More rows follow the lifecycle, the printer's macros and its
    // filament system; a Resume in flight reaches them through
    // recompute_paused_overlay_visibility().
    paused_lifecycle_observer_ = observe<int>(
        printer_state_.print_state().get_print_lifecycle_subject(), this,
        [](PrintStatusPanel* self, int) { self->refresh_paused_more(); },
        printer_state_.print_state().get_static_subjects_lifetime());
    paused_macros_observer_ = observe<int>(
        StandardMacros::instance().get_macros_version_subject(), this,
        [](PrintStatusPanel* self, int) { self->refresh_paused_more(); },
        StandardMacros::instance().get_subjects_lifetime());
    if (auto& ams = AmsState::instance(); ams.are_subjects_initialized()) {
        paused_ams_observer_ = observe<int>(
            ams.get_ams_type_subject(), this,
            [](PrintStatusPanel* self, int) { self->refresh_paused_more(); },
            ams.get_subjects_lifetime());
    }
    pending_action_observer_ = observe<int>(
        helix::ui::PrintControlButtons::instance().pending_action_subject(), this,
        [](PrintStatusPanel* self, int) { self->recompute_paused_overlay_visibility(); },
        helix::ui::PrintControlButtons::instance().get_subjects_lifetime());

    // Button enable states driven declaratively from XML (see update_button_states).
    UI_MANAGED_SUBJECT_INT(print_controls_enabled_subject_, 0, "print_controls_enabled", subjects_);
    // The inline Tune section takes room only while a print runs.
    {
        auto token = lifetime_.token();
        tune_controls_observer_ = observe<int>(
            &print_controls_enabled_subject_, this,
            [token](PrintStatusPanel* self, int) {
                if (token.expired())
                    return;
                self->layout_fitter_.recompute();
            },
            get_subjects_lifetime());
    }

    // Exclude objects availability (0=hidden, 1=visible - shown when >= 2 objects defined).
    // The constructor initializes it, for an observer there that writes it on subscribe;
    // a deinit_subjects() since then has reset it.
    if (!exclude_objects_available_subject_.is_live()) {
        exclude_objects_available_subject_.init_int(0);
    }
    helix::xml::register_subject_in_current_scope("exclude_objects_available",
                                                  &exclude_objects_available_subject_);
    subjects_.register_subject(&exclude_objects_available_subject_, "exclude_objects_available");
    HELIX_SUBJECT_DEBUG_REGISTER(&exclude_objects_available_subject_, "exclude_objects_available",
                                 LV_SUBJECT_TYPE_INT);

    // Register XML event callbacks for print status panel buttons
    // (the tune overlay registers its own subjects and callbacks when it is shown
    // or the inline Tune section is built: PrintTuneOverlay::prepare_inline())
    // (light and timelapse callbacks are registered by light_timelapse_controls_.init_subjects())
    register_xml_callbacks({
        {"on_print_status_tune",
         [](lv_event_t*) { get_global_print_status_panel().handle_tune_button(); }},
        {"on_print_status_more",
         [](lv_event_t* e) {
             get_global_print_status_panel().handle_more_clicked(
                 static_cast<lv_obj_t*>(lv_event_get_current_target(e)));
         }},
        {"on_print_status_open_camera",
         [](lv_event_t*) {
             get_global_print_status_panel().handle_more_action(
                 helix::ui::PrintStatusMoreMenu::kActionCamera);
         }},
        {"on_print_status_timelapse",
         [](lv_event_t*) {
             get_global_print_status_panel().handle_more_action(
                 helix::ui::PrintStatusMoreMenu::kActionTimelapse);
         }},
        {"on_print_status_files",
         [](lv_event_t*) { get_global_print_status_panel().handle_files_click(); }},
        {"on_print_status_reprint",
         [](lv_event_t*) { get_global_print_status_panel().handle_reprint_button(); }},
        {"on_temp_card_clicked",
         [](lv_event_t*) { get_global_print_status_panel().handle_temp_card_click(); }},
        {"on_print_status_objects",
         [](lv_event_t*) { get_global_print_status_panel().handle_objects_toggle(); }},
        {"on_view_toggle",
         [](lv_event_t*) { get_global_print_status_panel().handle_view_toggle(); }},
        {"on_print_status_camera_toggle",
         [](lv_event_t*) { get_global_print_status_panel().handle_camera_toggle(); }},
        {"on_print_status_camera_tap",
         [](lv_event_t*) { get_global_print_status_panel().open_camera_fullscreen(); }},
        {"on_print_status_camera_switch",
         [](lv_event_t* e) {
             get_global_print_status_panel().handle_camera_switch(
                 static_cast<lv_obj_t*>(lv_event_get_current_target(e)));
         }},
        {"on_print_status_dismiss_overlay",
         [](lv_event_t*) {
             // recompute_end_overlay_visibility() then zeroes the show_* subjects
             // that each end overlay's hidden flag binds to.
             lv_subject_set_int(&get_global_print_status_panel().end_overlay_dismissed_subject_, 1);
             spdlog::debug("[PrintStatusPanel] Dismissed print end overlay");
         }},
        {"on_print_status_fans_clicked",
         [](lv_event_t*) { get_global_print_status_panel().handle_fans_click(); }},
    });

    helix::ui::PrintStatusMoreMenu::register_callbacks();

    subjects_initialized_ = true;
    update_preview_camera();

    // Initial sync of the paused overlay. The observers above fire on attach
    // too, but deferred, so that lands after init_subjects() returns: a
    // mid-print attach where the state is already PAUSED gets its badge now.
    recompute_paused_overlay_visibility();

    // Sync initial state from PrinterState (in case app opens while print in progress).
    // The constructor's progress, layer and state observers fire once on attach,
    // deferred; a fire that lands before init_subjects() updates nothing past the
    // handlers' subjects_initialized_ guard.
    int initial_progress =
        lv_subject_get_int(printer_state_.print_state().get_print_progress_subject());
    int initial_layer =
        lv_subject_get_int(printer_state_.print_state().get_print_layer_current_subject());
    int initial_total_layers =
        lv_subject_get_int(printer_state_.print_state().get_print_layer_total_subject());
    if (initial_progress > 0 || initial_layer > 0 || initial_total_layers > 0) {
        lifecycle_.on_progress_changed(initial_progress);
        lifecycle_.on_layer_changed(initial_layer, initial_total_layers,
                                    printer_state_.print_state().has_real_layer_data());
        update_all_displays();
        spdlog::debug("[{}] Synced initial print state: progress={}%, layer={}/{}", get_name(),
                      initial_progress, initial_layer, initial_total_layers);
    }

    // Sync initial preparation state from PrinterState (in case panel opens mid-preparation)
    int initial_phase =
        lv_subject_get_int(printer_state_.print_state().get_print_start_phase_subject());
    if (initial_phase != 0) {
        on_print_start_phase_changed(initial_phase);
        int prog =
            lv_subject_get_int(printer_state_.print_state().get_print_start_progress_subject());
        on_print_start_progress_changed(prog);
        spdlog::debug("[{}] Synced initial preparation state: phase={}, progress={}%", get_name(),
                      initial_phase, prog);
    }

    // Self-register cleanup — ensures deinit runs before lv_deinit(). It reaches the
    // global only if one exists: building it here, inside destroy_all(), would leave a
    // panel with live observers behind the teardown.
    StaticPanelRegistry::instance().register_destroy("PrintStatusPanelSubjects", []() {
        if (auto* panel = helix::lazy_global_if_exists<PrintStatusPanel>())
            panel->deinit_subjects();
    });

    spdlog::debug("[{}] Subjects initialized", get_name());
}

void PrintStatusPanel::deinit_subjects() {
    if (!subjects_initialized_)
        return;

    // Tune overlay singleton handles its own cleanup via StaticPanelRegistry

    set_global_light_timelapse_controls(nullptr);
    light_timelapse_controls_.deinit_subjects();
    layer_pause_controls_.deinit_subjects();

    // Reset observers on local subjects BEFORE deinit frees them.
    // subjects_.deinit_all() calls reset() which frees observer
    // structs — any ObserverGuard still holding a pointer would crash
    // in its destructor trying to lv_observer_delete() on freed memory.
    end_overlay_dismissed_observer_.reset();
    print_stop_reason_observer_.reset();
    camera_webcam_observer_.reset();
    camera_count_observer_.reset();
    camera_remote_observer_.reset();
    camera_choice_observer_.reset();
    camera_exclude_map_observer_.reset();

    // Fan observers — lifetimes BEFORE observer guards per [L084]
    fans_version_observer_.reset();
    primary_fans_version_observer_.reset();
    breakpoint_observer_.reset();
    lane_tray_gate_observer_.reset();
    lane_tray_slots_observer_.reset();
    lane_tray_steps_observer_.reset();
    scoped_runout_observer_.reset();
    scoped_runout_slots_observer_.reset();
    part_speed_lifetime_.reset();
    part_speed_observer_.reset();
    hotend_speed_lifetime_.reset();
    hotend_speed_observer_.reset();
    aux_speed_lifetime_.reset();
    aux_speed_observer_.reset();

    temp_observers_.clear();
    tiles_.deinit();
    subjects_.deinit_all();

    subjects_initialized_ = false;
    spdlog::debug("[PrintStatusPanel] Subjects deinitialized");
}

lv_obj_t* PrintStatusPanel::create(lv_obj_t* parent) {
    parent_screen_ = parent;

    // A rebuild replaces a tree that is still alive; the tiles' placement data
    // points into it and has to go before the successor exists.
    tiles_.on_tree_destroyed();

    overlay_root_ = helix::ui::create_xml_hidden(parent, xml_component());
    if (!overlay_root_) {
        spdlog::error("[{}] Failed to create overlay from XML", get_name());
        return nullptr;
    }

    // The hook still on a previous root means that tree is alive and this
    // create() replaces it. Logged once nothing below can fail.
    const bool replaces_previous_tree = delete_hook_root_ != nullptr;

    // create() can be reached with the hook still on a previous root whose
    // deletion safe_delete_subtree() has deferred. Left installed, that late
    // event would fire into a panel whose
    // uninstall paths only know delete_hook_root_ — which by then names the
    // successor — so nothing could ever take it off, and a shutdown before the
    // async tick would reach a freed `this`. Take it off first, the way
    // PanelWidget::install_delete_hook() does.
    uninstall_root_delete_hook(delete_hook_root_, on_root_deleted, this);

    // The panel/navigation layer owns this tree; a raw lv_obj_delete() gives
    // the panel no other notice, and the queued observe<int> handlers
    // would run against the freed child pointers on the next drain.
    // DECLARATIVE_OK: LV_EVENT_DELETE cleanup has no declarative equivalent.
    lv_obj_add_event_cb(overlay_root_, on_root_deleted, LV_EVENT_DELETE, this);
    // The chips read through the readout hold; when the last viewer leaves they read again.
    helix::ui::temperature::on_viewer_leaves(
        overlay_root_,
        [](void* self) { static_cast<PrintStatusPanel*>(self)->tiles_.request_update(); }, this);
    delete_hook_root_ = overlay_root_;

    spdlog::debug("[{}] Setting up panel...", get_name());

    // Width comes from NavigationManager::push_overlay() — this panel declares
    // is_destination() so it renders full width from every entry point (#1178).
    // Use standard overlay panel setup for header/content/back button
    ui_overlay_panel_setup_standard(overlay_root_, parent_screen_, "overlay_header",
                                    "overlay_content");

    lv_obj_t* overlay_content = find_required(overlay_root_, "overlay_content", get_name());
    lv_obj_t* thumbnail_section = find_required(overlay_content, "thumbnail_section", get_name());
    if (!thumbnail_section) {
        // Half built and unregistered: a root left set would be pushed by the next open.
        uninstall_root_delete_hook(delete_hook_root_, on_root_deleted, this);
        helix::ui::safe_delete_deferred(overlay_root_);
        return nullptr;
    }

    if (replaces_previous_tree && s_last_destroyed_tree != s_tree_number) {
        log_tree_destroyed(PrintStatusTreeDestroyCause::ReplacedByRebuild,
                           printer_state_.print_state().get_print_lifecycle());
    }
    const helix::MemoryInfo tree_mem = memory_info_source_();
    log_tree_created(printer_state_.print_state().get_print_lifecycle(), tree_mem.available_mb());
#if defined(HELIX_PLATFORM_ESP32)
    // Same [heap:<stage>] shape as the firmware's boot milestones, so a boot log
    // shows what building this tree on top of home cost.
    spdlog::info("[heap:print-status-up] psram free={}KB", tree_mem.available_kb);
#endif

    gcode_viewer_ = lv_obj_find_by_name(thumbnail_section, "print_gcode_viewer");
    print_thumbnail_ = lv_obj_find_by_name(thumbnail_section, "print_thumbnail");
    gradient_background_ = lv_obj_find_by_name(thumbnail_section, "gradient_background");
    preview_camera_image_ = lv_obj_find_by_name(thumbnail_section, "preview_camera_image");

    preview_.attach_widgets(print_thumbnail_, gcode_viewer_,
                            lv_obj_find_by_name(overlay_content, "ps_checklist_thumbnail"));

    if (gcode_viewer_) {
        spdlog::debug("[{}]   ✓ G-code viewer widget found", get_name());

        helix::ui::apply_preview_render_mode(gcode_viewer_, get_name());
        helix::ui::gcode_viewer_set_render_path_callback(
            gcode_viewer_,
            [](lv_obj_t* /*viewer*/, void* user_data, bool drawn_3d) {
                auto* self = static_cast<PrintStatusPanel*>(user_data);
                lv_subject_set_int(&self->preview_drawn_2d_subject_, drawn_3d ? 0 : 1);
            },
            this);

        if (exclude_manager_) {
            exclude_manager_->set_gcode_viewer(gcode_viewer_);
        } else {
            exclude_manager_ = std::make_unique<helix::ui::PrintExcludeObjectManager>(
                api_, printer_state_, gcode_viewer_);
            exclude_manager_->init();
            spdlog::debug("[{}]   ✓ Created and initialized exclude object manager", get_name());
        }

        // The strip is a flex sibling BELOW the preview here, so this measures no
        // overlap and the render stays centred. Wired anyway so a layout change
        // is picked up without touching this file.
        helix::ui::set_preview_bottom_occluder(
            gcode_viewer_,
            helix::ui::find_required(thumbnail_section, "metadata_clip", get_name()));

        // Memory-pressure responder calls helix::ui::gcode_viewer_clear_all_active().
        // Flip our mode subject back to thumbnail (0) so the user sees the
        // slicer preview rather than a transparent rectangle.
        helix::ui::gcode_viewer_set_clear_callback(
            gcode_viewer_,
            [](lv_obj_t*, void* ud) {
                auto* panel = static_cast<PrintStatusPanel*>(ud);
                panel->show_gcode_viewer(false);
                panel->lifecycle_.set_gcode_loaded(false);
                panel->preview_.forget_gcode();
                // The home tile drops back to the thumbnail in the same turn.
                helix::ui::ActivePrintRender::instance().refresh();
            },
            this);
    } else {
        spdlog::error("[{}]   ✗ G-code viewer widget NOT FOUND", get_name());
    }
    if (print_thumbnail_) {
        spdlog::debug("[{}]   ✓ Print thumbnail widget found", get_name());
    }
    if (gradient_background_) {
        spdlog::debug("[{}]   ✓ Gradient background widget found", get_name());
    }

    lv_obj_update_layout(overlay_root_);

    if (auto* dm = DisplayManager::instance()) {
        dm->register_resize_callback(on_resize_static);

        // Force-redraw the gcode viewer on display wake. LVGL's image cache is
        // invalidated when the framebuffer is unblanked, leaving the 3D
        // renderer's cached-blit path with stale references — the canvas can
        // come back blank even though the underlying draw_buf data is intact.
        // Issuing a full re-render here paints from scratch.
        auto token = lifetime_.token();
        dm->register_sleep_callback([this, token](bool sleeping) {
            if (token.expired() || sleeping)
                return;
            if (gcode_viewer_ && !helix::ui::gcode_viewer_is_paused(gcode_viewer_)) {
                helix::ui::gcode_viewer_force_redraw(gcode_viewer_);
            }
        });
    }
    resize_registered_ = true;

    // Store button references for potential state queries (not event wiring - that's in XML)
    btn_tune_ = helix::ui::find_required(overlay_content, "btn_tune", get_name());
    btn_cancel_ = helix::ui::find_required(overlay_content, "btn_cancel", get_name());

    success_badge_ = helix::ui::find_required(overlay_content, "success_badge", get_name());
    if (success_badge_) {
        spdlog::debug("[{}]   ✓ Success badge", get_name());
    }

    cancel_badge_ = helix::ui::find_required(overlay_content, "cancel_badge", get_name());
    if (cancel_badge_) {
        spdlog::debug("[{}]   ✓ Cancel badge", get_name());
    }

    error_badge_ = helix::ui::find_required(overlay_content, "error_badge", get_name());
    if (error_badge_) {
        spdlog::debug("[{}]   ✓ Error badge", get_name());
    }

    progress_bar_ = find_required(overlay_content, "print_progress", get_name());
    if (progress_bar_) {
        lv_bar_set_range(progress_bar_, 0, 100);
        // WORKAROUND: LVGL bar has a bug where setting value=0 when cur_value=0
        // causes early return without proper layout update, showing full bar.
        // Force update by setting to 1 first, then 0.
        lv_bar_set_value(progress_bar_, 1, LV_ANIM_OFF);
        lv_bar_set_value(progress_bar_, 0, LV_ANIM_OFF);
        // Scheduled-pause ticks (prestonbrown/helixscreen#1509); the fill
        // itself stays on the XML bind_value to print_progress_display.
        helix::ui::attach_bar_pause_markers(progress_bar_, printer_state_);
        spdlog::debug("[{}]   ✓ Progress bar", get_name());
    }

    preparing_progress_bar_ =
        helix::ui::find_required(overlay_content, "preparing_progress_bar", get_name());
    if (preparing_progress_bar_) {
        lv_bar_set_range(preparing_progress_bar_, 0, 100);
        lv_bar_set_value(preparing_progress_bar_, 0, LV_ANIM_OFF);
        spdlog::debug("[{}]   ✓ Preparing progress bar", get_name());
    }

    // AMS current tool indicator (auto-hides when no AMS or no tool active)
    lv_obj_t* ams_indicator =
        helix::ui::find_required(overlay_content, "ams_current_tool_indicator", get_name());
    if (ams_indicator) {
        ui_ams_current_tool_setup(ams_indicator);
        spdlog::debug("[{}]   ✓ AMS current tool indicator", get_name());
    }

    // Check if --gcode-file was specified on command line for this panel
    const auto* config = get_runtime_config();
    if (config->gcode_test_file && gcode_viewer_) {
        // Check file size and memory safety before loading
        // Use 2D streaming check since that's the mode used on memory-constrained devices
        if (tio::open_file(config->gcode_test_file, "rb")) {
            size_t file_size =
                static_cast<size_t>(tio::file_size(config->gcode_test_file).value_or(0));
            if (helix::is_gcode_2d_streaming_safe(file_size)) {
                spdlog::info("[{}] Loading G-code file from command line: {}", get_name(),
                             config->gcode_test_file);
                preview_.load_file(config->gcode_test_file,
                                   printer_state_.print_state().get_effective_print_filename());
            } else {
                spdlog::warn("[{}] G-code file too large for 2D streaming: {} ({} bytes) - using "
                             "thumbnail only",
                             get_name(), config->gcode_test_file, file_size);
            }
        }
    }

    // Restore the thumbnail if a print was already in progress before the panel was
    // displayed (e.g. one started from Mainsail while on the Home panel).
    preview_.restore_cached_thumbnail();

    // Hide initially - NavigationManager will show when pushed
    lv_obj_set_hidden(overlay_root_, true);

    // Seed view toggle icon now that globals.xml has been loaded (init_subjects
    // runs too early to resolve #icon_cube). The subject drives the XML
    // bind_text on btn_view_toggle_icon, so this is the initial render state.
    if (const char* icon = lv_xml_get_const(nullptr, "icon_cube")) {
        lv_subject_set_string(&view_toggle_icon_subject_, icon);
    }

    // Initial fan classification (may rebind later when fans_version updates)
    bind_fan_observers();

    // The arrangement and the callout layout follow the content box's size.
    // DECLARATIVE_OK: SIZE_CHANGED has no XML binding equivalent.
    lv_obj_add_event_cb(overlay_content, on_content_size_changed, LV_EVENT_SIZE_CHANGED, this);
    // The chips are placed in the printer tile's own box, which also changes
    // when the strip grows or shrinks under a content box that does not.
    if (lv_obj_t* area = lv_obj_find_by_name(overlay_root_, "ps_printer_area")) {
        // DECLARATIVE_OK: SIZE_CHANGED has no XML binding equivalent.
        lv_obj_add_event_cb(area, on_printer_area_size_changed, LV_EVENT_SIZE_CHANGED, this);
    }

    // Thermal tint for the heater chip icons. The binder owns its own
    // observers, so this needs no hook into on_temperature_changed().
    nozzle_icon_binder_.bind_required(lv_obj_find_by_name(overlay_root_, "ps_chip_nozzle"),
                                      printer_state_, helix::HeaterType::Nozzle);
    bed_icon_binder_.bind_required(lv_obj_find_by_name(overlay_root_, "ps_chip_bed"),
                                   printer_state_, helix::HeaterType::Bed);
    chamber_icon_binder_.bind_required(lv_obj_find_by_name(overlay_root_, "ps_chip_chamber"),
                                       printer_state_, helix::HeaterType::Chamber);

    // The first arrangement is measured from on_activate(): overlay_root_ is
    // HIDDEN until then, and a hidden subtree lays out at 0 width.

    spdlog::debug("[{}] Setup complete!", get_name());
    return overlay_root_;
}

void PrintStatusPanel::on_activate() {
    // Cluster:pstat-async-delete (#906) — fine-grained crumbs through every
    // step of on_activate so the next production crash names which step left
    // the corruption rolling. Pair with the larger breadcrumb ring so these
    // survive the pre-crash tick storm.
    crash_handler::breadcrumb::note("pstat_act", "enter");
    OverlayBase::on_activate(); // Sets visible_ = true
    is_active_ = true;
    refresh_paused_more(); // The picked macros may have changed in Settings

    // RAW_PRINT_STATE_OK: pairs with the scoped-runout guard's reason below.
    int state_enum =
        lv_subject_get_int(printer_state_.print_state().get_print_state_enum_subject());
    spdlog::debug("[{}] on_activate() print_state_enum={}", get_name(), state_enum);

    // Reconcile the preview against the current print state. It reads the ACTUAL
    // widget state, so a blank or recreated widget always reloads: re-entry
    // after destroy-on-close or a memory-reclaim cycle is self-healing.
    crash_handler::breadcrumb::note("pstat_act", "ensure_preview");
    preview_.ensure_current();

    // Sync button enabled/visibility state with current print state and outcome.
    // XML bindings may have been lost during overlay lifecycle transitions (#546).
    crash_handler::breadcrumb::note("pstat_act", "btn_states");
    update_button_states();

    // Re-apply the render-mode ladder before showing the viewer. The settings observer
    // only fires while the panel is active, so a setting changed while it was hidden
    // lands here.
    bool thumbnail_only = !helix::ui::apply_preview_render_mode(gcode_viewer_, get_name());

    // Restore G-code viewer state based on current print conditions.
    // Thumbnail Only mode forces the viewer off regardless of gcode state.
    bool gcode_present = gcode_viewer_ && helix::ui::gcode_viewer_has_content(gcode_viewer_);
    bool show_viewer = !thumbnail_only && lifecycle_.want_viewer() && gcode_present;
    crash_handler::breadcrumb::note("pstat_act", show_viewer ? "viewer_on" : "viewer_off");
    show_gcode_viewer(show_viewer);
    update_preview_camera();

    // Sync gcode viewer to current print layer (may have advanced while panel was hidden)
    if (gcode_present && !lv_obj_is_hidden(gcode_viewer_)) {
        int current_layer =
            lv_subject_get_int(printer_state_.print_state().get_print_layer_current_subject());
        int total_layers =
            lv_subject_get_int(printer_state_.print_state().get_print_layer_total_subject());
        int viewer_max_layer = helix::ui::gcode_viewer_get_max_layer(gcode_viewer_);
        int viewer_layer = current_layer;
        if (total_layers > 0 && viewer_max_layer > 0) {
            viewer_layer = (current_layer * viewer_max_layer) / total_layers;
        }
        helix::ui::gcode_viewer_set_print_progress(gcode_viewer_, viewer_layer);
    }
    // Re-resolve which fan owns each chip: classify_primary_fans() is
    // runtime-adaptive (#1124), so the names can be stale, not just the values
    // (#1181).
    bind_fan_observers();
    sync_inline_tune();
    // The tiles stood still while hidden; this draws them current in the first frame.
    tiles_.set_showing(helix::ui::PrintStatusTiles::Showing::Yes);

    // This is the earliest point where overlay_root_ is visible, so LVGL
    // computes real sizes. Deferred so layout has a tick to settle.
    {
        auto token = lifetime_.token();
        token.defer("PrintStatusPanel::on_activate_relayout", [this]() { relayout(); });
    }

    open_pending_exclude_map();

    crash_handler::breadcrumb::note("pstat_act", "exit");
}

void PrintStatusPanel::on_deactivating(DeactivateReason reason) {
    is_active_ = false;
    exclude_map_requested_ = false;
    spdlog::debug("[{}] on_deactivating()", get_name());
    sync_inline_tune();
    // A keypad over this panel deactivates it and leaves it in view.
    tiles_.set_showing(reason == DeactivateReason::NavigateAway
                           ? helix::ui::PrintStatusTiles::Showing::InView
                           : helix::ui::PrintStatusTiles::Showing::No);

    // The panel is no longer visible: drop the queued G-code load, unless its
    // 2D render feeds the home tile while hidden.
    if (!preview_.load_while_hidden()) {
        preview_.cancel_pending_load();
    }

    // Note: bar animation cancellation is handled by lv_bar_destructor()
    // when widgets are deleted. Manual lv_anim_delete(bar_ptr) uses the wrong
    // var pointer (bar animations use &bar->cur_value_anim internally).

#if HELIX_HAS_CAMERA
    helix::ui::hide_camera_switch_menu();
#endif
    // Overlays get no cleanup() until shutdown, so the camera stops here.
    stop_preview_camera();

    if (gcode_viewer_) {
        helix::ui::gcode_viewer_set_paused(gcode_viewer_, true);

        // Release heavy renderer state when leaving the panel after a print has
        // reached a terminal state. Gating on system-wide available
        // memory (< 64MB) would be wrong: that threshold is "kernel about to OOM," not "we're
        // using too much," so devices with abundant free RAM but heavy process
        // RSS would hold the ParsedGCodeFile + GPU geometry indefinitely after
        // a print ended (telemetry: pi32 held 632MB for 1+ hour post-print).
        // The user has navigated away, the print is over — drop the heavy
        // state. Issue #618's smoothness gain only applies while the print is
        // still active (handled by the state guard below).
        auto state = lifecycle_.state();
        if (state != PrintState::Printing && state != PrintState::Paused &&
            state != PrintState::Preparing) {
            release_viewer_geometry();
            spdlog::debug("[{}] Cleared gcode viewer on deactivate (terminal state)", get_name());
        }
    }

    // Hide runout guidance modal if panel is deactivated (e.g., navbar navigation).
    // The screensaver keeps it: the pause it guides through is still waiting,
    // and the handler shows it only once per pause.
    if (runout_handler_ && reason != DeactivateReason::Suspended) {
        runout_handler_->hide_modal();
    }

    more_menu_.set_action_callback(nullptr);
    more_menu_.hide();
}

void PrintStatusPanel::cleanup() {
    preview_.cancel_pending_load();
    cancel_preparing_show_timer();

    OverlayBase::cleanup(); // Sets cleanup_called_ = true
}

void PrintStatusPanel::on_ui_destroyed() {
    exclude_map_requested_ = false;
    spdlog::debug("[{}] on_ui_destroyed() - nulling widget pointers", get_name());

    // The tree is only detached here (the actual deletion is deferred), so the
    // delete hook is still installed on it. Remove it now: the panel can be
    // destroyed before the deferred delete executes, and that late event must
    // not reach a freed `this`. overlay_root_ is already null —
    // safe_delete_deferred() cleared it — hence the dedicated hook copy.
    uninstall_root_delete_hook(delete_hook_root_, on_root_deleted, this);

    // Drops the queued and in-flight G-code load, the viewer reference and both
    // markers, so the next open reloads everything. A rebuilt tree adopts the
    // parsed file instead.
    if (rebuilding_tree()) {
        preview_.park_for_new_tree();
    }
    preview_.on_tree_destroyed();

    // Note: LVGL animations are already cancelled by lv_obj_delete() in the base
    // class destroy_overlay_ui() call, so no need to cancel them here.

    exclude_mode_.hide();

    // The exclude manager outlives the tree, so an exclusion in its undo window
    // is still sent; forget_cached_widgets() below detaches it from the viewer.

    tiles_.on_tree_destroyed();
    more_menu_.set_action_callback(nullptr);
    more_menu_.hide();

    // Null all child widget pointers (the tree's actual deletion is deferred by
    // the base class, but every pointer below is dead from here on)
    forget_cached_widgets();

    // Heater icon animators — at this point the widget tree is only hidden
    // and reparented to the top layer (destroy_overlay_ui() defers the actual
    // deletion to the next tick, see overlay_base.h), so the icons are still
    // valid and the binders are still bound. Unbind explicitly here rather
    // than relying on the eventual deferred LV_EVENT_DELETE.
    nozzle_icon_binder_.unbind();
    bed_icon_binder_.unbind();
    chamber_icon_binder_.unbind();

    // Reset widget-dependent state. The kept-tree job watch goes with the tree
    // it watched for.
    kept_tree_job_observer_.reset();
    resize_registered_ = false;
    is_active_ = false;
    lifecycle_.set_gcode_loaded(false);
    complete_view_mode_ = false;
}

void PrintStatusPanel::on_root_deleted(lv_event_t* e) {
    auto* self = static_cast<PrintStatusPanel*>(lv_event_get_user_data(e));
    if (!self) {
        return;
    }
    auto* dying = static_cast<lv_obj_t*>(lv_event_get_current_target(e));

    // Only the tree the hook was installed for matters. OverlayBase::rebuild()
    // deletes a replaced root after create() already pointed the panel at the
    // successor, so that event can land while the successor's pointers are
    // live — clearing them then would blank a live tree. (Compared against
    // delete_hook_root_, not overlay_root_: the explicit teardown path has
    // already cleared the latter by the time this deferred event fires.)
    if (dying != self->delete_hook_root_) {
        return;
    }

    self->forget_cached_widgets();
    self->tiles_.on_tree_destroyed();
    self->delete_hook_root_ = nullptr;
    log_tree_destroyed(PrintStatusTreeDestroyCause::WidgetTreeDeleted,
                       self->printer_state_.print_state().get_print_lifecycle());
}

void PrintStatusPanel::disarm_viewer_callbacks() {
    // The callback carries `this`; the viewer can outlive this panel. The
    // WidgetRef is null once the viewer is gone.
    if (gcode_viewer_) {
        helix::ui::gcode_viewer_set_render_path_callback(gcode_viewer_, nullptr, nullptr);
    }
}

void PrintStatusPanel::forget_cached_widgets() {
    disarm_viewer_callbacks();
    preview_.detach_widgets();
    if (exclude_manager_) {
        exclude_manager_->detach_gcode_viewer();
    }
    overlay_root_ = nullptr;
    progress_bar_ = nullptr;
    preparing_progress_bar_ = nullptr;
    stop_preview_camera();
    gcode_viewer_ = nullptr;
    print_thumbnail_ = nullptr;
    gradient_background_ = nullptr;
    preview_camera_image_ = nullptr;
    btn_tune_ = nullptr;
    btn_cancel_ = nullptr;
    success_badge_ = nullptr;
    cancel_badge_ = nullptr;
    error_badge_ = nullptr;
}

lv_obj_t* PrintStatusPanel::get_cached_overlay() {
    const auto* panel = helix::lazy_global_if_exists<PrintStatusPanel>();
    return panel ? panel->overlay_root_.get() : nullptr;
}

helix::MemoryInfo (*PrintStatusPanel::memory_info_source_)() = helix::get_system_memory_info;

void PrintStatusPanel::destroy_cached_overlay(PrintStatusTreeDestroyCause cause) {
    auto* panel = helix::lazy_global_if_exists<PrintStatusPanel>();
    if (!panel || !panel->overlay_root_) {
        return;
    }
    panel->destroy_overlay_ui();
    // destroy_overlay_ui() nulls the root only when it destroyed a tree.
    if (!panel->overlay_root_) {
        log_tree_destroyed(cause, panel->printer_state_.print_state().get_print_lifecycle());
    }
}

void PrintStatusPanel::on_overlay_closed() {
    auto* existing = helix::lazy_global_if_exists<PrintStatusPanel>();
    if (!existing || !existing->overlay_root_) {
        return;
    }
    PrintStatusPanel& panel = *existing;
    // A close callback runs late: when the slide-out completes, or on the next
    // tick for a navbar or connection-loss close. The tree can be back on screen
    // by then, where this close no longer applies, and a slide-out completion
    // consumes whichever callback the re-push registered.
    if (helix::nav::is_in_stack(panel.overlay_root_)) {
        helix::nav::on_close(panel.overlay_root_, on_overlay_closed);
        return;
    }

    const PrintState lifecycle = panel.printer_state_.print_state().get_print_lifecycle();
    const helix::MemoryInfo mem = memory_info_source_();
    if (helix::ui::print_status_destroy_on_close(keep_trees_at_close(mem), lifecycle)) {
        destroy_cached_overlay(PrintStatusTreeDestroyCause::OverlayClose);
        return;
    }
    spdlog::debug(
        "[PrintStatusPanel] Print status tree #{} kept on close while {} ({}MB available)",
        s_tree_number, print_state_name(lifecycle), mem.available_mb());

    // A navbar close skips on_deactivate() for this persistent overlay. Left
    // active while hidden, the viewer keeps rendering, its 2D catch-up stalls,
    // and the stall watchdog reports a failed preview load on another screen.
    if (panel.is_active_) {
        panel.on_deactivate(DeactivateReason::NavigateAway);
    }

    // Nothing else gives a low-memory host this tree's memory back once the job
    // ends while it is hidden.
    panel.kept_tree_job_observer_ = observe<int>(
        panel.printer_state_.print_state().get_job_holds_machine_subject(), &panel,
        [](PrintStatusPanel* /*self*/, int holds) {
            if (holds == 0) {
                release_kept_tree_after_job();
            }
        },
        panel.printer_state_.get_subjects_lifetime());
}

void PrintStatusPanel::release_kept_tree_after_job() {
    // Queued the way try_reclaim_cached_print_status() is, and checked again
    // when it lands: the tree can be opened or a new print started in between.
    // Unlike that reclaim it honours the close-time decision, so a host with
    // memory to spare keeps the tree.
    helix::ui::queue_update("PrintStatusPanel::release_kept_tree_after_job", []() {
        auto* existing = helix::lazy_global_if_exists<PrintStatusPanel>();
        if (!existing || !existing->overlay_root_) {
            return;
        }
        PrintStatusPanel& panel = *existing;
        // push_overlay() disarms the watch before its own queued push lands, so
        // a disarmed watch covers a push still on its way to the stack.
        if (!panel.kept_tree_job_observer_) {
            return;
        }
        if (helix::nav::is_in_stack(panel.overlay_root_)) {
            return;
        }
        const PrintState lifecycle = panel.printer_state_.print_state().get_print_lifecycle();
        if (job_holds_machine(lifecycle)) {
            return;
        }
        if (helix::ui::print_status_destroy_on_close(keep_trees_at_close(memory_info_source_()),
                                                     lifecycle)) {
            destroy_cached_overlay(PrintStatusTreeDestroyCause::JobEndedWhileHidden);
            return;
        }
        if (panel.gcode_viewer_ && helix::ui::gcode_viewer_has_content(panel.gcode_viewer_)) {
            spdlog::debug("[PrintStatusPanel] Job ended while hidden: releasing the kept tree's "
                          "G-code geometry");
            panel.release_viewer_geometry();
        }
    });
}

void PrintStatusPanel::release_viewer_geometry() {
    if (!gcode_viewer_) {
        return;
    }
    helix::ui::gcode_viewer_clear(gcode_viewer_);
    lifecycle_.set_gcode_loaded(false);
    preview_.forget_gcode();
}

bool PrintStatusPanel::push_overlay(lv_obj_t* parent_screen) {
    if (!parent_screen) {
        spdlog::error("[PrintStatusPanel] push_overlay: null parent_screen");
        return false;
    }
    // A request belongs to the push that made it: any other push is not asking for the map.
    auto& panel = get_global_print_status_panel();
    panel.exclude_map_requested_ = false;

    // Lazy-create the widget tree if it was destroyed or never created. A rebuild
    // reassigns overlay_root_ to its successor, so this does not build a second tree.
    if (!panel.overlay_root_) {
        if (!panel.are_subjects_initialized()) {
            panel.init_subjects();
        }

        if (!panel.create(parent_screen)) {
            spdlog::error("[PrintStatusPanel] Failed to create print status overlay from XML");
            return false;
        }

        // Register with NavigationManager for lifecycle callbacks (persistent
        // so the registration survives navbar panel switches while cached)
        helix::nav::register_overlay(panel.overlay_root_, &panel, true);

        // Register the pressure responder once. A close keeps the tree whenever
        // memory is plentiful or a job holds the machine; this is what drops a
        // hidden tree once memory actually runs short. No-op while the overlay
        // is in the navigation stack.
        if (s_memory_responder_id == 0) {
            s_memory_responder_id = helix::MemoryMonitor::instance().add_pressure_responder(
                [](helix::MemoryPressureLevel level) {
                    // This runs on the monitor thread, so the tree is read only in
                    // the queued update.
                    if (level < helix::MemoryPressureLevel::warning) {
                        return;
                    }
                    try_reclaim_cached_print_status();
                });
        }
    }

    // The tree is being shown, so a job ending is no longer a reason to drop it.
    // Disarmed here, not when the queued push lands, so a release already
    // queued finds the watch gone.
    panel.kept_tree_job_observer_.reset();

    // Whether a close destroys the tree is decided when the close happens: the
    // print and available memory both move while the overlay is open.
    // NavigationManager consumes the callback when it fires, and a tree that
    // close kept comes back through here without being re-created, so it is
    // registered on every push.
    helix::nav::on_close(panel.overlay_root_, on_overlay_closed);

    helix::nav::push_overlay(panel.overlay_root_);
    return true;
}

bool PrintStatusPanel::push_overlay_with_exclude_map(lv_obj_t* parent_screen) {
    if (!push_overlay(parent_screen))
        return false;
    // Armed after the push, which disarms any earlier request. A push that lands
    // synchronously has already activated the panel; a queued one activates it later.
    auto& panel = get_global_print_status_panel();
    panel.exclude_map_requested_ = true;
    panel.open_pending_exclude_map();
    return true;
}

// PRIVATE HELPERS

void PrintStatusPanel::show_gcode_viewer(bool show) {
    // Update viewer mode subject - XML bindings handle visibility reactively
    // Mode 0 = thumbnail (gradient + thumbnail visible, gcode viewer hidden)
    // Mode 1 = 3D gcode viewer (gcode over the gradient, thumbnail hidden, rotate icon shown)
    // Mode 2 = 2D gcode viewer (gcode over the gradient, thumbnail + rotate icon hidden)
    int mode = 0; // Default: thumbnail
    if (show) {
        bool is_2d = gcode_viewer_ && helix::ui::gcode_viewer_is_using_2d_mode(gcode_viewer_);
        mode = is_2d ? 2 : 1;
    }
    lv_subject_set_int(&gcode_viewer_mode_subject_, mode);

    // When falling back to thumbnail mode, ensure the image source is applied.
    // During async gcode reload the gradient covers the area - the user should
    // at least see the cached thumbnail underneath.
    if (mode == 0) {
        preview_.reapply_thumbnail_if_blank();
    }

    // An inactive panel's viewer was paused by on_deactivating() and stays so:
    // a load landing while hidden must not start drawing an unseen viewer.
    if (is_active_) {
        apply_gcode_viewer_pause();
    }

    spdlog::trace("[{}] G-code viewer mode: {} ({})", get_name(), mode,
                  mode == 0 ? "thumbnail" : (mode == 1 ? "3D" : "2D"));

    if (print_thumbnail_) {
        bool thumb_hidden = lv_obj_is_hidden(print_thumbnail_);
        const void* img_src = lv_image_get_src(print_thumbnail_);
        spdlog::trace("[{}]   -> thumbnail: hidden={}, has_src={}", get_name(), thumb_hidden,
                      img_src != nullptr);
    }
    if (gcode_viewer_) {
        bool viewer_hidden = lv_obj_is_hidden(gcode_viewer_);
        spdlog::trace("[{}]   -> gcode_viewer: hidden={}", get_name(), viewer_hidden);
    }
    if (gradient_background_) {
        bool grad_hidden = lv_obj_is_hidden(gradient_background_);
        spdlog::trace("[{}]   -> gradient: hidden={}", get_name(), grad_hidden);
    }
}

void PrintStatusPanel::apply_gcode_viewer_pause() {
    if (!gcode_viewer_) {
        return;
    }
    const bool viewer_layer = lv_subject_get_int(&gcode_viewer_mode_subject_) != 0;
    const bool camera_covers = lv_subject_get_int(&camera_showing_subject_) != 0;
    // The checklist is opaque for a file with a thumbnail but clips its corners, so
    // LVGL never treats it as covering what lies beneath: without the pause, every
    // redraw of the checklist renders the viewer under it too. A file without one
    // shows its toolpath through the list (#2057).
    const bool checklist_covers =
        lv_subject_get_int(&preparing_visible_subject_) != 0 &&
        lv_subject_get_int(printer_state_.print_state().get_print_has_thumbnail_subject()) != 0;
    helix::ui::gcode_viewer_set_paused(gcode_viewer_,
                                       !viewer_layer || camera_covers || checklist_covers);
}

void PrintStatusPanel::set_preparing_visible(bool visible) {
    const bool changed = (lv_subject_get_int(&preparing_visible_subject_) != 0) != visible;
    lv_subject_set_int(&preparing_visible_subject_, visible ? 1 : 0);
    // The lane tray leaves the job tile the checklist's height while it shows.
    if (changed) {
        layout_fitter_.recompute();
    }
    // An inactive panel's viewer was paused by on_deactivating() and stays so.
    if (is_active_) {
        apply_gcode_viewer_pause();
    }
}

void PrintStatusPanel::update_preview_camera() {
    if (!subjects_initialized_) {
        return;
    }
    const auto is_set = [](lv_subject_t* s) { return s && lv_subject_get_int(s) != 0; };
#if HELIX_HAS_CAMERA
    constexpr bool kCameraBuild = true;
#else
    constexpr bool kCameraBuild = false;
#endif
    const bool available =
        kCameraBuild &&
        is_set(printer_state_.capabilities_state().subject(helix::Capability::HasWebcam)) &&
        (is_set(printer_state_.network_state().get_moonraker_is_remote_subject()) ||
         is_set(lv_xml_get_subject(nullptr, "platform_print_camera"))) &&
        is_set(lv_xml_get_subject(nullptr, "platform_extras_available"));
    const bool showing = available &&
                         DisplaySettingsManager::instance().get_print_status_show_camera() &&
                         lv_subject_get_int(&exclude_map_active_subject_) == 0;
    if (lv_subject_get_int(&camera_available_subject_) != static_cast<int>(available)) {
        lv_subject_set_int(&camera_available_subject_, available ? 1 : 0);
    }
    if (lv_subject_get_int(&camera_showing_subject_) != static_cast<int>(showing)) {
        lv_subject_set_int(&camera_showing_subject_, showing ? 1 : 0);
    }

    // An inactive panel's viewer was paused by on_deactivating() and stays so.
    if (is_active_) {
        apply_gcode_viewer_pause();
    }
    if (showing && is_active_ && !display_asleep_) {
#if HELIX_HAS_CAMERA
        if (camera_view_.has_stream() &&
            camera_view_.feed_changed(helix::camera_views::print_screen_camera())) {
            stop_preview_camera();
        }
#endif
        start_preview_camera();
    } else {
        stop_preview_camera();
    }
    update_camera_switch();
}

void PrintStatusPanel::start_preview_camera() {
#if HELIX_HAS_CAMERA
    if (!preview_camera_image_ || camera_view_.is_running()) {
        return;
    }
    const bool started = camera_view_.start(
        helix::camera_views::print_screen_camera(), {preview_camera_image_},
        [this](lv_draw_buf_t* frame) {
            if (!preview_camera_image_) {
                return;
            }
            lv_image_set_src(preview_camera_image_, frame);
            const int live = camera_view_.is_feed_down() ? 0 : 1;
            if (lv_subject_get_int(&camera_has_frame_subject_) != live) {
                lv_subject_set_int(&camera_has_frame_subject_, live);
            }
        },
        [this](const std::string& status) {
            spdlog::debug("[{}] Preview camera: {}", get_name(), status);
            if (camera_view_.is_feed_down()) {
                lv_subject_set_int(&camera_has_frame_subject_, 0);
            }
        });
    if (!started) {
        return;
    }
    camera_view_.on_display_sleep([this](bool sleeping) {
        display_asleep_ = sleeping;
        update_preview_camera();
    });
#endif
}

void PrintStatusPanel::stop_preview_camera() {
#if HELIX_HAS_CAMERA
    camera_view_.stop({preview_camera_image_});
#endif
    if (subjects_initialized_ && lv_subject_get_int(&camera_has_frame_subject_) != 0) {
        lv_subject_set_int(&camera_has_frame_subject_, 0);
    }
}

void PrintStatusPanel::update_camera_switch() {
#if HELIX_HAS_CAMERA
    if (!subjects_initialized_) {
        return;
    }
    const std::string name = camera_view_.has_stream() ? camera_view_.feed().name : std::string();
    lv_subject_set_string(&camera_name_subject_, name.c_str());
    const bool offer =
        camera_view_.has_stream() &&
        helix::webcam::next_camera(printer_state_.capabilities_state().get_webcams(), name).kind !=
            helix::webcam::CameraStep::Kind::None;
    lv_subject_set_int(&camera_switch_shown_subject_, offer ? 1 : 0);
#endif
}

void PrintStatusPanel::handle_camera_switch(lv_obj_t* button) {
#if HELIX_HAS_CAMERA
    helix::ui::switch_camera(camera_view_.feed().name, button,
                             [this](const std::string& name) { show_camera(name); });
#else
    (void)button;
#endif
}

void PrintStatusPanel::show_camera(const std::string& name) {
    helix::camera_views::set_print_screen_camera(name);
    // The old picture goes with its stream; "Connecting Camera..." stands in.
    stop_preview_camera();
    update_preview_camera();
}

void PrintStatusPanel::open_camera_fullscreen() {
#if HELIX_HAS_CAMERA
    // The view joins the card's stream before the card leaves it.
    helix::CameraFullscreen::open(helix::camera_views::print_screen_camera(),
                                  [this](const std::string& name) { show_camera(name); });
#endif
}

void PrintStatusPanel::handle_camera_toggle() {
    auto& settings = DisplaySettingsManager::instance();
    settings.set_print_status_show_camera(!settings.get_print_status_show_camera());
    update_preview_camera();
}

void PrintStatusPanel::show_exclude_map_view() {
    if (!exclude_manager_) {
        return;
    }
    lv_obj_t* overlay_content =
        helix::ui::find_required(overlay_root_, "overlay_content", get_name());
    if (!overlay_content) {
        return;
    }
    helix::ui::ExcludeModeTargets targets;
    targets.card = helix::ui::find_required(overlay_content, "thumbnail_section", get_name());
    // The list covers the printer tile: beside the job tile, or below it when stacked.
    targets.columns = helix::ui::find_required(overlay_content, "ps_tiles", get_name());
    targets.controls_name = "ps_printer_tile";
    targets.stacked = lv_subject_get_int(&arrangement_subject_) ==
                      static_cast<int>(helix::PrintStatusArrangement::Stacked);
    targets.gcode_viewer = gcode_viewer_;
    targets.map_active = &exclude_map_active_subject_;
    targets.thumbnail_mode = lv_subject_get_int(&gcode_viewer_mode_subject_) == 0;
    targets.bed = helix::bed_dimensions(api_, &printer_state_);
    exclude_mode_.show(targets, &printer_state_.excluded_objects_state(),
                       helix::ui::ExcludeTapMode::ExcludeOnly, [this](const std::string& name) {
                           if (exclude_manager_) {
                               exclude_manager_->request_exclude(name);
                           }
                       });
}

void PrintStatusPanel::hide_exclude_map_view() {
    exclude_mode_.hide();
}

void PrintStatusPanel::open_pending_exclude_map() {
    if (!exclude_map_requested_ || !is_active_) {
        return;
    }
    exclude_map_requested_ = false;
    if (!exclude_mode_.is_open()) {
        show_exclude_map_view();
    }
}

void PrintStatusPanel::update_all_displays() {
    if (!subjects_initialized_) {
        return;
    }

    progress_text_.refresh_layer();

    progress_text_.refresh_filament_used();

    // Time displays - Preparing: preprint observers own these.
    // Complete: on_print_state_changed sets frozen final values, don't overwrite.
    if (lifecycle_.state() != PrintState::Preparing && lifecycle_.state() != PrintState::Complete) {
        // elapsed_seconds is wall-clock time from Moonraker total_duration (includes prep)
        progress_text_.show_elapsed(lifecycle_.elapsed_seconds());

        progress_text_.show_remaining(lifecycle_.remaining_seconds());
    }

    update_speed_flow_text();

    // Pause/Resume button icon + label are owned by PrintControlButtons.
}

// INSTANCE HANDLERS

void PrintStatusPanel::handle_temp_card_click() {
    spdlog::debug("[{}] Temp card clicked - opening temperature graph", get_name());
    get_global_temp_graph_overlay().open(TempGraphOverlay::Mode::GraphOnly, parent_screen_);
}

void PrintStatusPanel::handle_tune_button() {
    spdlog::info("[{}] Tune button clicked - opening tuning panel", get_name());

    // Use singleton - handles lazy init, subject registration, slider sync, and nav push
    get_print_tune_overlay().show(parent_screen_, api_, printer_state_);
}

std::string PrintStatusPanel::reprint_filename() const {
    return reprint_target().file;
}

helix::gcode::ReprintTarget PrintStatusPanel::reprint_target() const {
    // print_stats names the copy that ran, which for a print this app
    // rewrote is a temp file deleted when the print ends. An identity this
    // session recorded at commit names the original exactly; without one, the
    // report places the original only when it encodes the whole path.
    return helix::gcode::reprint_target(printer_state_.print_state().get_print_identity_override(),
                                        current_print_filename_);
}

void PrintStatusPanel::handle_reprint_button() {
    // Startup grace period: reject phantom clicks during early boot
    auto elapsed = std::chrono::steady_clock::now() - app_constants::startup::kProcessStartTime;
    if (elapsed < app_constants::startup::kPrintStartGracePeriod) {
        auto secs = std::chrono::duration_cast<std::chrono::seconds>(elapsed).count();
        spdlog::warn("[{}] Rejected reprint during startup grace period ({}s < {}s)", get_name(),
                     secs, app_constants::startup::kPrintStartGracePeriod.count());
        return;
    }

    const helix::gcode::ReprintTarget target = reprint_target();
    const std::string& filename = target.file;
    spdlog::info("[{}] Reprint button clicked - reprinting: {}{}", get_name(), filename,
                 target.archive_plate > 0 ? fmt::format(" (plate {})", target.archive_plate)
                                          : std::string());

    if (filename.empty() && !current_print_filename_.empty()) {
        // A same-named file elsewhere is not necessarily the one that printed.
        spdlog::warn("[{}] Not reprinting '{}': original file location unknown", get_name(),
                     current_print_filename_);
        NOTIFY_WARNING(lv_tr("Original file location unknown"));
        return;
    }
    if (filename.empty()) {
        spdlog::warn("[{}] No filename to reprint", get_name());
        NOTIFY_WARNING(lv_tr("No file to reprint"));
        return;
    }

    if (!api_) {
        spdlog::error("[{}] Cannot reprint: API not available", get_name());
        NOTIFY_ERROR(lv_tr("Cannot reprint: not connected to printer"));
        return;
    }

    ui_set_button_enabled(btn_cancel_, false);

    helix::usage::count(helix::usage::Action::ReprintFromStatus);
    reprint_through(print_start_controller_for(printer_state_, api_), target);
}

void PrintStatusPanel::reprint_through(helix::ui::PrintStartController& controller,
                                       const helix::gcode::ReprintTarget& target) {
    // The controller owns the pre-print step (the U1's used heads, without which
    // its firmware neither feeds nor unloads a head) and the preparing window;
    // this panel only supplies tools_used and re-enables its own button on
    // failure.
    auto tok = lifetime_.token();
    {
        controller.initiate_reprint(
            target.file, /*path=*/"", get_tools_used(),
            // on_started: nothing. The PrinterState observer flips the button to Cancel
            // mode when Moonraker confirms Printing.
            []() {},
            // on_error: re-enable THIS panel's button. Guard with this panel's lifetime
            // token because the controller guards ITSELF, not this status panel (which
            // can be popped mid-flight). The controller already emits the error toast.
            [this, tok]() mutable {
                tok.defer("PrintStatusPanel::reprint_reenable",
                          [this]() { ui_set_button_enabled(btn_cancel_, true); });
            },
            target.archive_plate);
    }
}

void PrintStatusPanel::handle_files_click() {
    spdlog::info("[{}] Files clicked - opening print select during active print", get_name());

    // The navbar-tap decision, queued because this runs inside an LVGL event
    // callback. The switch clears the overlay stack while print status's
    // persistent registration skips on_deactivate(), so the panel keeps
    // collecting data for its next push from the Home print tile. Starting a
    // print there stays blocked by print_select_can_print, same rule as the
    // history reprint path (prestonbrown/helixscreen#1395).
    NavigationManager::instance().request_panel(PanelId::PrintSelect,
                                                NavigationManager::SwitchDispatch::Queued);
}

std::set<int> PrintStatusPanel::get_tools_used() const {
    if (!gcode_viewer_) {
        return {};
    }
    // Mode-independent: a direct read of ParsedGCodeFile answers empty for every
    // STREAMED file, which is every file on a memory-constrained printer, and
    // would silently disable both consumers here: the print-scoped runout badge
    // and the Snapmaker reprint's used-extruders preamble.
    return helix::ui::gcode_viewer_get_tools_used(gcode_viewer_);
}

void PrintStatusPanel::recompute_scoped_runout() {
    if (!subjects_initialized_) {
        return;
    }
    auto& fsm = FilamentSensorManager::instance();

    // Print-end / no-active-print: force the badge hidden. When a print ends and
    // the parsed file is dropped, get_tools_used() empties → compute returns -1;
    // but also clear explicitly here so a terminal transition reliably hides the
    // badge even if tools_used hasn't cleared yet.
    // RAW_PRINT_STATE_OK: the badge is scoped to the tools the RUNNING file
    // uses. During a preparing window get_tools_used() still describes the
    // previous job, so widening this would scope the badge to the wrong file
    // instead of hiding it — which is why print_scopes_runout_badge() is
    // narrower than PrintLifecycleState::is_active().
    auto state = printer_state_.print_state().get_print_job_state();
    if (!helix::print_scopes_runout_badge(state)) {
        fsm.set_scoped_runout(-1);
        return;
    }

    // The viewer's parsed file can lag a print switch until ensure_current()
    // reloads it: a load's completion only advances the displayed G-code file to name
    // the print it was actually for (PrintPreviewController::on_viewer_loaded), so a mismatch
    // here means the geometry in the viewer belongs to a different print. Reading
    // get_tools_used() in that window would scope the badge to the wrong print's
    // tools, so treat it the same as no file loaded yet.
    if (preview_.gcode_displayed_file() !=
        printer_state_.print_state().get_effective_print_filename()) {
        fsm.set_scoped_runout(-1);
        return;
    }

    // Scope the runout badge to the tools the active print uses, with AMS lane
    // truth. Resolve tool→slot using the SAME mapping the print actually uses —
    // the applied firmware tool map (backend->get_tool_mapping(), index=tool,
    // value=slot) — so the badge agrees with the pre-print warning even on
    // backends that remap HelixScreen-side (AFC). On U1 the firmware map is
    // identity → reduces to the default head; an empty map falls back to the
    // firmware default inside FilamentSensorManager.
    std::map<int, int> applied_remap;
    if (auto* backend = AmsState::instance().get_backend()) {
        const auto mapping = backend->get_tool_mapping();
        for (int tool = 0; tool < static_cast<int>(mapping.size()); ++tool) {
            if (mapping[tool] >= 0) {
                applied_remap[tool] = mapping[tool];
            }
        }
    }
    int value = fsm.compute_scoped_runout_value(get_tools_used(), applied_remap);
    fsm.set_scoped_runout(value);
}

void PrintStatusPanel::handle_resize() {
    spdlog::debug("[{}] Handling resize event", get_name());

    if (gcode_viewer_ && !lv_obj_is_hidden(gcode_viewer_)) {
        lv_obj_update_layout(gcode_viewer_);
        helix::ui::gcode_viewer_reset_camera(gcode_viewer_);
        spdlog::debug("[{}] Reset gcode viewer camera after resize", get_name());
    }
}

// EVENT HANDLERS

void PrintStatusPanel::handle_fans_click() {
    spdlog::debug("[{}] Fans clicked — opening fan control overlay", get_name());

    helix::open_fan_control_overlay(parent_screen_);
}

// Toggle the unified exclude panel (map+side-list in thumbnail mode,
// shrunk-viewer + side-list in 3D/2D mode).
void PrintStatusPanel::handle_objects_toggle() {
    if (exclude_mode_.is_open()) {
        hide_exclude_map_view();
    } else {
        show_exclude_map_view();
    }
}

void PrintStatusPanel::handle_view_toggle() {
    complete_view_mode_ = !complete_view_mode_;

    if (complete_view_mode_) {
        // Complete view: show all layers solid (no ghost)
        if (gcode_viewer_) {
            helix::ui::gcode_viewer_set_print_progress(gcode_viewer_, -1);
        }
    } else {
        // Progress view: restore current layer with ghost
        if (gcode_viewer_) {
            int current_layer =
                lv_subject_get_int(printer_state_.print_state().get_print_layer_current_subject());
            int total_layers =
                lv_subject_get_int(printer_state_.print_state().get_print_layer_total_subject());
            int viewer_max_layer = helix::ui::gcode_viewer_get_max_layer(gcode_viewer_);
            int viewer_layer = current_layer;
            if (total_layers > 0 && viewer_max_layer > 0) {
                viewer_layer = (current_layer * viewer_max_layer) / total_layers;
            }
            helix::ui::gcode_viewer_set_print_progress(gcode_viewer_, viewer_layer);
        }
    }

    const char* icon_text =
        lv_xml_get_const(nullptr, complete_view_mode_ ? "icon_layers" : "icon_cube");
    if (icon_text) {
        lv_subject_set_string(&view_toggle_icon_subject_, icon_text);
    }

    spdlog::debug("[PrintStatusPanel] View toggle: {}",
                  complete_view_mode_ ? "complete" : "progress");
}

void PrintStatusPanel::on_resize_static() {
    // Use global instance for resize callback (registered without user_data)
    if (auto* panel = helix::lazy_global_if_exists<PrintStatusPanel>()) {
        panel->handle_resize();
    }
}

// OBSERVER INSTANCE METHODS

void PrintStatusPanel::on_temperature_changed() {
    int nz_cur =
        lv_subject_get_int(printer_state_.temperature_state().get_active_extruder_temp_subject());
    int nz_tgt =
        lv_subject_get_int(printer_state_.temperature_state().get_active_extruder_target_subject());
    int bed_cur = lv_subject_get_int(printer_state_.temperature_state().get_bed_temp_subject());
    int bed_tgt = lv_subject_get_int(printer_state_.temperature_state().get_bed_target_subject());
    lifecycle_.on_temperature_changed(nz_cur, nz_tgt, bed_cur, bed_tgt);

    if (!subjects_initialized_)
        return;

    // Only the heater chips: temperature observers fire frequently during heating
    // (4 subjects x ~1Hz each), and no other chip reads a temperature.
    tiles_.request_heater_update();

    spdlog::trace("[{}] Temperatures updated: nozzle {}/{}°C, bed {}/{}°C", get_name(),
                  lifecycle_.nozzle_current(), lifecycle_.nozzle_target(), lifecycle_.bed_current(),
                  lifecycle_.bed_target());
}

void PrintStatusPanel::recompute_end_overlay_visibility() {
    if (!subjects_initialized_)
        return;
    int outcome = lv_subject_get_int(printer_state_.print_state().get_print_outcome_subject());
    bool dismissed = lv_subject_get_int(&end_overlay_dismissed_subject_) != 0;
    int complete = (!dismissed && outcome == static_cast<int>(PrintOutcome::COMPLETE)) ? 1 : 0;
    int cancelled = (!dismissed && outcome == static_cast<int>(PrintOutcome::CANCELLED)) ? 1 : 0;
    int error = (!dismissed && outcome == static_cast<int>(PrintOutcome::ERROR)) ? 1 : 0;
    lv_subject_set_int(&show_complete_overlay_subject_, complete);
    lv_subject_set_int(&show_cancelled_overlay_subject_, cancelled);
    lv_subject_set_int(&show_error_overlay_subject_, error);
}

void PrintStatusPanel::bind_fan_observers() {
    // Reset paired lifetime+observer members. Per [L084], lifetime BEFORE observer.
    part_speed_lifetime_.reset();
    part_speed_observer_.reset();
    hotend_speed_lifetime_.reset();
    hotend_speed_observer_.reset();
    aux_speed_lifetime_.reset();
    aux_speed_observer_.reset();

    auto primary = printer_state_.fan_state().classify_primary_fans();
    part_fan_name_ = primary.part;
    hotend_fan_name_ = primary.hotend;
    aux_fan_name_ = primary.aux;

    rebind_single_fan(part_speed_observer_, part_speed_lifetime_, part_fan_name_);
    rebind_single_fan(hotend_speed_observer_, hotend_speed_lifetime_, hotend_fan_name_);
    rebind_single_fan(aux_speed_observer_, aux_speed_lifetime_, aux_fan_name_);
    tiles_.set_fans(part_fan_name_, hotend_fan_name_, aux_fan_name_);

    spdlog::debug("[{}] Bound fans: part='{}' hotend='{}' aux='{}'", get_name(), part_fan_name_,
                  hotend_fan_name_, aux_fan_name_);
}

void PrintStatusPanel::rebind_single_fan(ObserverGuard& guard, SubjectLifetime& lt,
                                         const std::string& object_name) {
    if (object_name.empty()) {
        return;
    }
    lv_subject_t* subj = printer_state_.fan_state().get_fan_speed_subject(object_name, lt);
    if (!subj) {
        spdlog::warn("[{}] Fan '{}' subject not available", get_name(), object_name);
        return;
    }

    // The tiles decide whether anyone sees them: a deactivated panel can be in view.
    guard = helix::ui::observe<int>(
        subj, this, [](PrintStatusPanel* self, int) { self->tiles_.request_value_update(); }, lt);
}

lv_obj_t* PrintStatusPanel::tune_section() const {
    if (!overlay_root_) {
        return nullptr;
    }
    if (lv_obj_t* column = lv_obj_find_by_name(overlay_root_, "ps_uw_tune")) {
        return column;
    }
    return lv_obj_find_by_name(overlay_root_, "ps_tune");
}

void PrintStatusPanel::sync_inline_tune() {
    // Never builds the tune overlay: only a built section needs it, and this
    // also runs during shutdown, after it is gone.
    auto* tune = helix::lazy_global_if_exists<PrintTuneOverlay>();
    if (!tune) {
        return;
    }
    lv_obj_t* section = tune_section();
    if (section && is_active_) {
        tune->activate_inline(section);
    } else {
        tune->deactivate_inline();
    }
}

void PrintStatusPanel::on_tune_build_changed(bool built) {
    if (built && overlay_root_) {
        // The stacked section takes its content height: the tiles give it room again whenever
        // that changes.
        if (lv_obj_t* section = tune_section()) {
            // DECLARATIVE_OK: SIZE_CHANGED has no XML binding equivalent.
            lv_obj_add_event_cb(section, on_tune_size_changed, LV_EVENT_SIZE_CHANGED, this);
        }
        // The stacked section is shown only once measured: lay it out now.
        lv_obj_update_layout(overlay_root_);
        layout_fitter_.recompute();
    }
    sync_inline_tune();
}

void PrintStatusPanel::on_tune_size_changed(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PrintStatusPanel] on_tune_size_changed");
    auto* self = static_cast<PrintStatusPanel*>(lv_event_get_user_data(e));
    if (self) {
        auto token = self->lifetime_.token();
        token.defer("PrintStatusPanel::tune_size_changed",
                    [self]() { self->layout_fitter_.recompute(); });
    }
    LVGL_SAFE_EVENT_CB_END();
}

void PrintStatusPanel::relayout() {
    layout_fitter_.recompute();
    tiles_.request_update();
}

void PrintStatusPanel::on_printer_area_size_changed(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PrintStatusPanel] on_printer_area_size_changed");
    auto* self = static_cast<PrintStatusPanel*>(lv_event_get_user_data(e));
    if (self) {
        auto token = self->lifetime_.token();
        token.defer("PrintStatusPanel::area_size_changed",
                    [self]() { self->tiles_.request_update(); });
    }
    LVGL_SAFE_EVENT_CB_END();
}

// SIZE_CHANGED on overlay_content: the arrangement and chips follow the box.
void PrintStatusPanel::on_content_size_changed(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PrintStatusPanel] on_content_size_changed");
    auto* self = static_cast<PrintStatusPanel*>(lv_event_get_user_data(e));
    if (self) {
        auto token = self->lifetime_.token();
        token.defer("PrintStatusPanel::size_changed_relayout", [self]() { self->relayout(); });
    }
    LVGL_SAFE_EVENT_CB_END();
}

void PrintStatusPanel::refresh_paused_more() {
    if (!subjects_initialized_) {
        return;
    }
    const helix::PausedMoreRows rows = helix::ui::PrintStatusMoreMenu::current_paused_rows();
    // The card was placed and sized for the rows it opened with, so a pause that
    // starts or ends under it closes it.
    const bool was_paused = lv_subject_get_int(&paused_row_count_subject_) > 0;
    if (was_paused != (rows.count() > 0)) {
        more_menu_.hide();
    }
    for (size_t i = 0; i < rows.filament.size(); ++i) {
        lv_subject_set_int(&paused_filament_subjects_[i], rows.filament[i] ? 1 : 0);
    }
    for (size_t i = 0; i < rows.macros.size(); ++i) {
        const std::string& macro = rows.macros[i];
        lv_subject_set_string(
            &paused_name_subjects_[i],
            macro.empty() ? "" : helix::get_display_name(macro, helix::DeviceType::MACRO).c_str());
        lv_subject_set_int(&paused_macro_subjects_[i], macro.empty() ? 0 : 1);
    }
    lv_subject_set_int(&paused_row_count_subject_, rows.count());
}

void PrintStatusPanel::handle_more_clicked(lv_obj_t* anchor) {
    if (!anchor || more_menu_.is_visible()) {
        return;
    }
    refresh_paused_more();
    more_menu_.set_action_callback(
        [this](int action, int /*item*/) { handle_more_action(action); });
    more_menu_.show_below_widget(lv_obj_get_screen(anchor), anchor);
}

void PrintStatusPanel::handle_more_action(int action) {
    switch (action) {
    case helix::ui::PrintStatusMoreMenu::kActionCamera:
        open_camera_fullscreen();
        break;
    case helix::ui::PrintStatusMoreMenu::kActionTimelapse:
        light_timelapse_controls_.handle_timelapse_button();
        break;
    case helix::ui::PrintStatusMoreMenu::kActionLight:
        light_timelapse_controls_.handle_light_button();
        break;
    case helix::ui::PrintStatusMoreMenu::kActionLoad:
    case helix::ui::PrintStatusMoreMenu::kActionUnload:
    case helix::ui::PrintStatusMoreMenu::kActionPurge:
    case helix::ui::PrintStatusMoreMenu::kActionMacro1:
    case helix::ui::PrintStatusMoreMenu::kActionMacro2:
        run_paused_action(action);
        break;
    default:
        break;
    }
}

void PrintStatusPanel::run_paused_action(int action) {
    using Menu = helix::ui::PrintStatusMoreMenu;
    const helix::PausedMoreRows rows = Menu::current_paused_rows();
    // Asked again when the macro is about to go out: a dialog or a preheat can
    // outlast the pause.
    const auto still_offered = [](std::function<bool(const helix::PausedMoreRows&)> row) {
        return [row = std::move(row)]() {
            const bool ok = row(Menu::current_paused_rows());
            if (!ok) {
                NOTIFY_WARNING(lv_tr("Not run: the print is no longer paused"));
            }
            return ok;
        };
    };
    if (action >= Menu::kActionMacro1) {
        const auto i = static_cast<size_t>(action - Menu::kActionMacro1);
        const std::string macro = rows.macros[i];
        if (!macro.empty()) {
            helix::run_home_macro(api_, {macro, true, lv_obj_get_screen(overlay_root_),
                                         "PausedMore", still_offered([i, macro](const auto& now) {
                                             return now.macros[i] == macro;
                                         })});
        }
        return;
    }
    const auto i = static_cast<size_t>(action - Menu::kActionLoad);
    if (!rows.filament[i]) {
        return;
    }
    constexpr StandardMacroSlot kSlots[] = {StandardMacroSlot::LoadFilament,
                                            StandardMacroSlot::UnloadFilament,
                                            StandardMacroSlot::Purge};
    get_global_filament_panel().run_for_host(
        kSlots[i], overlay_root_, [i]() { return Menu::current_paused_rows().filament[i]; });
}

void PrintStatusPanel::recompute_paused_overlay_visibility() {
    if (!subjects_initialized_)
        return;
    refresh_paused_more();

    auto pending = static_cast<helix::ui::PendingAction>(
        lv_subject_get_int(helix::ui::PrintControlButtons::instance().pending_action_subject()));

    // RAW_PRINT_STATE_OK: a value question - is the printer reporting paused? -
    // driving the optimistic Pause/Resume overlay. (PAUSED outranks a live phase
    // in derive_print_state(), so the lifecycle would answer identically; the
    // wire is simply the more direct statement of what is being asked.)
    // RAW_PRINT_STATE_OK: see the optimistic-overlay note below.
    auto state = printer_state_.print_state().get_print_job_state();
    // RAW_PRINT_STATE_OK: is the printer REPORTING paused - the optimistic
    // Pause/Resume overlay tracks the printer, not our intent.
    bool paused = (state == PrintJobState::PAUSED);

    // Optimistic overlay state while a Pause/Resume RPC is in flight: show the
    // overlay during a Pausing request even though Klipper still reports
    // PRINTING; hide it as soon as Resuming starts even though Klipper still
    // reports PAUSED. Reason label swaps to a transitional message so the user
    // sees their tap acknowledged without waiting ~20s for Moonraker to
    // confirm.
    bool effective_paused = paused;
    if (pending == helix::ui::PendingAction::Pausing) {
        effective_paused = true;
    } else if (pending == helix::ui::PendingAction::Resuming) {
        effective_paused = false;
    }
    lv_subject_set_int(&show_paused_overlay_subject_, effective_paused ? 1 : 0);

    // Reason resolution. Pending action takes precedence so the user always
    // sees feedback. A confirmed runout is authored copy naming the affected
    // lane, not Klipper's print_stats.message — some backends spell that with
    // a 0-based extruder name (e.g. "e0_filament") we do not control. Only a
    // pause cause we cannot positively identify as a runout falls back to the
    // stop reason: the firmware's message, or the error that paused it. Otherwise leave blank →
    // reason label stays hidden.
    std::string reason;
    if (pending == helix::ui::PendingAction::Pausing) {
        reason = lv_tr("Pausing...");
    } else if (pending == helix::ui::PendingAction::Resuming) {
        reason = lv_tr("Resuming...");
    } else if (paused) {
        const std::optional<int> runout_lane =
            helix::non_filament_pause::explained()
                ? std::nullopt
                : FilamentSensorManager::instance().real_runout_lane();
        if (runout_lane.has_value()) {
            // Name the lane that ran out, which a pause on an idle head's
            // runout leaves different from the current one.
            AmsBackend* backend = AmsState::instance().get_backend();
            const int named = *runout_lane >= 0 ? *runout_lane
                              : backend         ? backend->get_current_slot()
                                                : -1;
            std::string lane = backend ? helix::ui::lane_label(helix::ui::active_lane_noun(), named)
                                       : std::string();
            reason = lane.empty() ? std::string(lv_tr("Filament Runout"))
                                  : std::string(lv_tr("Filament Runout")) + " (" + lane + ")";
        } else {
            reason =
                lv_subject_get_string(printer_state_.print_state().get_print_stop_reason_subject());
        }
    }
    lv_subject_set_string(&print_pause_reason_subject_, reason.c_str());
    lv_subject_set_int(&print_pause_reason_visible_subject_, reason.empty() ? 0 : 1);
}

void PrintStatusPanel::on_print_progress_changed(int progress) {
    if (!lifecycle_.on_progress_changed(progress)) {
        spdlog::trace("[{}] Ignoring progress update ({}) - guarded by lifecycle", get_name(),
                      progress);
        return;
    }

    // Guard: subjects may not be initialized if called from constructor's observer setup
    if (!subjects_initialized_) {
        return;
    }

    // Update progress bar with an animation if animations are enabled
    // This complements the subject binding with animated transitions
    if (progress_bar_) {
        lv_anim_enable_t anim_enable =
            DisplaySettingsManager::instance().get_animations_enabled() ? LV_ANIM_ON : LV_ANIM_OFF;
        lv_bar_set_value(progress_bar_, lifecycle_.progress(), anim_enable);
    }

    progress_text_.refresh_filament_used();

    spdlog::trace("[{}] Progress updated: {}%", get_name(), lifecycle_.progress());
}

void PrintStatusPanel::apply_new_print_resets(bool reset_progress_bar,
                                              bool clear_excluded_objects) {
    if (reset_progress_bar) {
        if (progress_bar_) {
            lv_bar_set_value(progress_bar_, 0, LV_ANIM_OFF);
        }
        complete_view_mode_ = false;
        // Reset toggle icon to default (progress view)
        if (const char* icon = lv_xml_get_const(nullptr, "icon_cube")) {
            lv_subject_set_string(&view_toggle_icon_subject_, icon);
        }
        // Clear any prior end-overlay dismissal so the next outcome surfaces.
        lv_subject_set_int(&end_overlay_dismissed_subject_, 0);
        spdlog::debug("[{}] Reset progress bar and view toggle for new print", get_name());
    }

    if (clear_excluded_objects && exclude_manager_) {
        exclude_manager_->clear_excluded_objects();
        spdlog::debug("[{}] Cleared excluded objects for new print", get_name());
    }
}

void PrintStatusPanel::on_print_state_changed(PrintJobState job_state) {
    spdlog::debug("[{}] on_print_state_changed() job_state={} current_state={}", get_name(),
                  static_cast<int>(job_state), static_cast<int>(lifecycle_.state()));

    auto outcome = static_cast<PrintOutcome>(
        lv_subject_get_int(printer_state_.print_state().get_print_outcome_subject()));

    // Delegate state mapping and transition logic to lifecycle. The live phase
    // goes in too: without it this derives Printing (or Complete) while the
    // published print_lifecycle correctly says Preparing, and the two disagree
    // for the whole pre-print window.
    const int start_phase =
        lv_subject_get_int(printer_state_.print_state().get_print_start_phase_subject());
    auto result = lifecycle_.on_job_state_changed(job_state, outcome, start_phase);
    if (!result.state_changed) {
        return;
    }

    // Refresh the print-scoped runout badge on every meaningful state
    // transition. When a print ends and the viewer's parsed file is dropped,
    // get_tools_used() empties → scoped value -1 → badge hides.
    recompute_scoped_runout();

    // Note: Badge/Reprint button visibility is handled via the print_outcome subject,
    // which persists the terminal state (Complete/Cancelled/Error) until a new print starts.
    // The print_state_enum subject always reflects the true Moonraker state.

    // Terminal→Idle: Moonraker sends STANDBY after Complete/Cancelled/Error.
    // Clean up tracking data but keep the display frozen — the user should see
    // the final print state until a new print starts.
    bool from_terminal_to_idle = result.print_ended && (result.old_state == PrintState::Complete ||
                                                        result.old_state == PrintState::Cancelled ||
                                                        result.old_state == PrintState::Error);

    if (result.print_ended) {
        // Note: Shared subjects (print_thumbnail_path, print_display_filename)
        // are cleared by ActivePrintMediaManager when print_filename_ becomes empty
        preview_.on_print_ended();
    }

    if (from_terminal_to_idle) {
        // Terminal→Idle: Moonraker sends zeroed subjects (progress=0, layer=0) in the
        // same batch as STANDBY. The XML subject bindings update widgets directly,
        // bypassing lifecycle guards. Re-freeze the display values to counteract this.
        if (subjects_initialized_) {
            // Re-freeze progress bar (XML bind_value="print_progress_display" set it to 0)
            if (progress_bar_) {
                lv_bar_set_value(progress_bar_, lifecycle_.progress(), LV_ANIM_OFF);
            }

            // Re-freeze gcode viewer layer. The viewer has its own observer on
            // print_layer_current_subject that already zeroed the display before
            // the lifecycle guard kicked in; push the frozen mapped layer back.
            // Deferred via queue_update for the same reason as the live update
            // path below — observer callbacks can fire mid-render.
            if (gcode_viewer_) {
                int viewer_max_layer = helix::ui::gcode_viewer_get_max_layer(gcode_viewer_);
                int viewer_layer = lifecycle_.map_current_layer_to_viewer(viewer_max_layer);
                helix::ui::queue_widget_update(gcode_viewer_.get(), [viewer_layer](lv_obj_t* live) {
                    helix::ui::gcode_viewer_set_print_progress(live, viewer_layer);
                });
            }
        }
        // Don't call update_all_displays() or show_gcode_viewer() — keep display frozen
        spdlog::debug("[{}] Print state changed: {} -> {} (display frozen)", get_name(),
                      print_job_state_to_string(job_state), static_cast<int>(result.new_state));
    } else {
        update_all_displays();
        update_button_states();
        preview_.release_if_viewer_disabled();
        show_gcode_viewer(result.should_show_viewer && helix::ui::preview_viewer_enabled());
        spdlog::debug("[{}] Print state changed: {} -> {}", get_name(),
                      print_job_state_to_string(job_state), static_cast<int>(result.new_state));
    }

    if (runout_handler_) {
        runout_handler_->on_print_state_changed(result.old_state, result.new_state);
    }

    // Update the "Print Paused" overlay any time the job state moves —
    // covers PRINTING→PAUSED, PAUSED→PRINTING, PAUSED→CANCELLED, mid-print attach.
    recompute_paused_overlay_visibility();

    if (result.should_reset_progress_bar || result.should_clear_excluded_objects) {
        apply_new_print_resets(result.should_reset_progress_bar,
                               result.should_clear_excluded_objects);
    }

    // Transition remaining display from preprint observer back to Moonraker's time_left
    if (result.new_state == PrintState::Printing) {
        progress_text_.show_remaining(lifecycle_.remaining_seconds());
    }

    // Freeze display values on Complete (lifecycle already froze the state values)
    if (result.should_freeze_complete) {
        if (progress_bar_) {
            lv_bar_set_value(progress_bar_, 100, LV_ANIM_OFF);
        }

        if (lifecycle_.total_layers() > 0) {
            progress_text_.refresh_layer();
        }

        progress_text_.show_elapsed(lifecycle_.elapsed_seconds());
        progress_text_.show_remaining(0);

        animate_print_complete();

        spdlog::debug("[{}] Print complete! Final progress: {}%, layer: {}/{}, elapsed: {}s",
                      get_name(), lifecycle_.progress(), lifecycle_.current_layer(),
                      lifecycle_.total_layers(), lifecycle_.elapsed_seconds());
    }

    if (result.should_animate_error) {
        animate_print_error();
        spdlog::info("[{}] Print failed at progress: {}%", get_name(), lifecycle_.progress());
    }

    if (result.should_animate_cancelled) {
        animate_print_cancelled();
        spdlog::debug("[{}] Print cancelled at progress: {}%", get_name(), lifecycle_.progress());
    }
}

void PrintStatusPanel::on_print_filename_changed(const char* filename) {
    bool has_filename = filename && filename[0] != '\0';

    // Guard: preserve final values when in Complete state and filename is empty
    // Moonraker sends empty filename when transitioning to Standby, but we want
    // to keep showing the completed print's filename. However, if a NEW print
    // starts (non-empty filename), we should accept it even if current_state_
    // hasn't been updated yet (race condition between state and filename observers)
    if (lifecycle_.state() == PrintState::Complete && !has_filename) {
        spdlog::trace("[{}] Ignoring empty filename update in Complete state", get_name());
        return;
    }

    if (has_filename) {
        std::string raw_filename = filename;

        // Call set_filename() which is idempotent (won't reload if effective filename unchanged)
        // Only log when filename actually changes to avoid log spam
        if (raw_filename != current_print_filename_) {
            spdlog::debug("[{}] Filename changed: {}", get_name(), raw_filename);
        }
        set_filename(filename);
    }
}

void PrintStatusPanel::on_speed_factor_changed(int speed) {
    lifecycle_.on_speed_changed(speed);
    update_speed_flow_text();
    spdlog::trace("[{}] Speed factor updated: {}%", get_name(), speed);
}

void PrintStatusPanel::on_flow_factor_changed(int flow) {
    lifecycle_.on_flow_changed(flow);
    update_speed_flow_text();
    spdlog::trace("[{}] Flow factor updated: {}%", get_name(), flow);
}

void PrintStatusPanel::update_speed_flow_text() {
    if (!subjects_initialized_) {
        return;
    }
    progress_text_.refresh_speed_flow();
    tiles_.request_value_update();
}

void PrintStatusPanel::on_gcode_z_offset_changed(int /* microns */) {
    // Delegate to tune overlay singleton. Resolve the value rather than forwarding
    // the raw live offset: ZMOD zeroes that outside a print, and handing the
    // overlay a phantom zero would make its next baby-step adjust from the wrong
    // base.
    get_print_tune_overlay().update_z_offset_display(
        helix::zoffset::displayed_z_offset_microns(printer_state_));
}

void PrintStatusPanel::on_print_layer_changed(int current_layer) {
    int total_layers =
        lv_subject_get_int(printer_state_.print_state().get_print_layer_total_subject());
    bool has_real_data = printer_state_.print_state().has_real_layer_data();
    if (!lifecycle_.on_layer_changed(current_layer, total_layers, has_real_data)) {
        spdlog::trace("[{}] Ignoring layer update ({}) - guarded by lifecycle", get_name(),
                      current_layer);
        return;
    }

    // Guard: subjects may not be initialized if called from constructor's observer setup
    if (!subjects_initialized_) {
        return;
    }

    progress_text_.refresh_layer();

    if (is_active_ && gcode_viewer_ && !lv_obj_is_hidden(gcode_viewer_) && !complete_view_mode_) {
        // Map from Moonraker layer count (e.g., 240) to viewer layer count (e.g., 2912)
        // The slicer metadata and parsed G-code often have different layer counts
        int viewer_max_layer = helix::ui::gcode_viewer_get_max_layer(gcode_viewer_);
        int viewer_layer = lifecycle_.map_current_layer_to_viewer(viewer_max_layer);

        // CRITICAL: Defer to avoid lv_obj_invalidate() during render phase
        // Observer callbacks can fire during lv_timer_handler() which may be mid-render
        helix::ui::queue_widget_update(gcode_viewer_.get(), [viewer_layer](lv_obj_t* live) {
            helix::ui::gcode_viewer_set_print_progress(live, viewer_layer);
        });

        spdlog::trace("[{}] G-code viewer ghost layer updated to {} (Moonraker: {}/{})", get_name(),
                      viewer_layer, current_layer, lifecycle_.total_layers());
    }
}

void PrintStatusPanel::on_print_duration_changed(int seconds) {
    auto outcome = static_cast<PrintOutcome>(
        lv_subject_get_int(printer_state_.print_state().get_print_outcome_subject()));
    if (!lifecycle_.on_duration_changed(seconds, outcome)) {
        spdlog::trace("[{}] Ignoring duration update ({}) - guarded by lifecycle", get_name(),
                      seconds);
        return;
    }

    // Guard: subjects may not be initialized if called from constructor's observer setup
    if (!subjects_initialized_) {
        return;
    }

    // total_duration from Moonraker already includes prep time (wall-clock elapsed)
    progress_text_.show_elapsed(lifecycle_.elapsed_seconds());
    spdlog::trace("[{}] Elapsed updated: {}s (wall-clock from Moonraker)", get_name(), seconds);
}

void PrintStatusPanel::on_print_time_left_changed(int seconds) {
    auto outcome = static_cast<PrintOutcome>(
        lv_subject_get_int(printer_state_.print_state().get_print_outcome_subject()));
    if (!lifecycle_.on_time_left_changed(seconds, outcome)) {
        spdlog::trace("[{}] Ignoring time_left update ({}) - guarded by lifecycle", get_name(),
                      seconds);
        return;
    }

    // Guard: subjects may not be initialized if called from constructor's observer setup
    if (!subjects_initialized_) {
        return;
    }

    progress_text_.show_time_left(lifecycle_.remaining_seconds());
}

void PrintStatusPanel::cancel_preparing_show_timer() {
    if (preparing_show_timer_) {
        helix::ui::lv_timer_cancel_safe(preparing_show_timer_);
        preparing_show_timer_ = nullptr;
    }
}

void PrintStatusPanel::on_print_start_phase_changed(int phase) {
    // Phase 0 = IDLE (not preparing), non-zero = preparing
    bool preparing = (phase != 0);

    // Guard: subjects may not be initialized if called from constructor's observer setup
    if (!subjects_initialized_) {
        return;
    }

    // Delegate state transition to lifecycle. RAW_PRINT_STATE_OK: the panel's
    // PrintLifecycleState derives its own PrintState from (wire, phase) via
    // derive_print_state(), so this feeds it the wire half deliberately.
    auto current_job_state = printer_state_.print_state().get_print_job_state();
    bool state_changed = lifecycle_.on_start_phase_changed(phase, current_job_state);

    // Update preparing visibility, debounced on the way UP only. Hiding is
    // immediate: once preparation is over the overlay must go at once.
    if (!preparing) {
        cancel_preparing_show_timer();
        set_preparing_visible(false);
    } else if (lv_subject_get_int(&preparing_visible_subject_) == 0 && !preparing_show_timer_) {
        preparing_show_timer_ = lv_timer_create(
            [](lv_timer_t* t) {
                auto* self = static_cast<PrintStatusPanel*>(lv_timer_get_user_data(t));
                self->preparing_show_timer_ = nullptr;
                lv_timer_delete(t);
                // Re-check: preparation may have ended while we waited.
                if (lv_subject_get_int(
                        self->printer_state_.print_state().get_print_start_phase_subject()) != 0) {
                    self->set_preparing_visible(true);
                }
            },
            kPreparingShowDelayMs, this);
        lv_timer_set_repeat_count(preparing_show_timer_, 1);
    }

    if (preparing && !was_preparing_) {
        // Tune/Timelapse enablement follows PrintState, so it has to be
        // republished on the way IN to Preparing as well as on the way out.
        // Without this it only happened to be right because a normal start
        // navigates, and on_activate() republishes; Reprint leaves the panel
        // already active, so Tune stayed greyed for the whole window.
        update_button_states();

        // Idle→Preparing edge ONLY. The pre-print phase number changes many
        // times during one preparation, so these one-time resets must not
        // re-run on every sub-phase or the progress bar / elapsed flicker back
        // to zero repeatedly. The message and progress observers keep the
        // display live for the remainder of preparation.
        //
        // Preserve the thumbnail — it was loaded for the current print by the
        // filename observer or ActivePrintMediaManager. The preparing phase
        // fires concurrently with thumbnail loading, so clearing here would
        // race and discard a valid thumbnail. Stale thumbnails from a previous
        // print are cleared by the print_ended path in on_print_state_changed.
        if (progress_bar_) {
            lv_bar_set_value(progress_bar_, 0, LV_ANIM_OFF);
        }
        progress_text_.clear_layer();

        // Initialize elapsed display to 0m (preprint observer will update it)
        progress_text_.show_elapsed(0);

        // Show predicted total as initial remaining estimate (preprint observer refines it)
        auto& temps = printer_state_.temperature_state();
        const int predicted = helix::StartEstimator{}.seconds(
            printer_state_,
            helix::temperature_rules::deci_to_degrees_f(
                lv_subject_get_int(temps.get_active_extruder_target_subject())),
            helix::temperature_rules::deci_to_degrees_f(
                lv_subject_get_int(temps.get_bed_target_subject())));
        progress_text_.show_remaining(printer_state_.print_state().get_expected_print_time() +
                                      predicted);
    } else if (!preparing && state_changed) {
        // Preparation complete - lifecycle restored state from current job state

        // The per-job resets have to fire HERE for a print started in-app. The
        // panel is already Preparing before Moonraker reports printing, so
        // on_job_state_changed() derives Preparing == current, reports
        // state_changed=false and returns early: its should_reset_progress_bar /
        // should_clear_excluded_objects never become true. Exiting Preparing is
        // the only edge that sees the new print at all.
        //
        // Without this, print B opened in print A's completion view (a dismissed
        // end overlay stays dismissed, complete_view_mode_ survives a cached
        // panel) and carried print A's excluded objects. Externally started
        // prints were unaffected, because those go Idle -> Printing.
        if (lifecycle_.state() == PrintState::Printing) {
            apply_new_print_resets(/*reset_progress_bar=*/true,
                                   /*clear_excluded_objects=*/true);
        }

        update_all_displays();
        update_button_states();

        // Reconcile the preview now that the print is no longer preparing. The
        // viewer may need the deferred gcode load kicked and the thumbnail
        // confirmed. ensure_current() reads the real widget state and
        // reloads only what is missing.
        preview_.ensure_current();

        spdlog::debug("[{}] Restored state to {} after preparation complete", get_name(),
                      static_cast<int>(lifecycle_.state()));
    }
    was_preparing_ = preparing;
    // A phase switch can change which chips glow and, at the pre-print to
    // printing edge, the callout mode.
    tiles_.refresh_checklist();
    tiles_.request_update();
    spdlog::debug("[{}] Print start phase changed: {} (visible={})", get_name(), phase, preparing);
}

void PrintStatusPanel::on_print_start_progress_changed(int progress) {
    // Guard: subjects may not be initialized if called from constructor's observer setup
    if (!subjects_initialized_) {
        return;
    }

    lv_subject_set_int(&preparing_progress_subject_, progress);
    tiles_.refresh_checklist();

    if (preparing_progress_bar_) {
        lv_anim_enable_t anim_enable =
            DisplaySettingsManager::instance().get_animations_enabled() ? LV_ANIM_ON : LV_ANIM_OFF;
        lv_bar_set_value(preparing_progress_bar_, progress, anim_enable);
    }
    spdlog::trace("[{}] Print start progress: {}%", get_name(), progress);
}

void PrintStatusPanel::on_preprint_remaining_changed(int seconds) {
    // Guard: subjects may not be initialized if called from constructor's observer setup
    if (!subjects_initialized_) {
        return;
    }

    // The whole job's printing time, never print_time_left: while preparing,
    // print_time_left already carries the pre-print remaining, so adding
    // `seconds` to it would count the prep twice and step on every status frame.
    const int print_time = printer_state_.print_state().get_expected_print_time();
    lifecycle_.on_preprint_remaining_changed(seconds, print_time);

    if (lifecycle_.state() != PrintState::Preparing) {
        return;
    }

    const int total_remaining = print_time + seconds;
    progress_text_.show_remaining(total_remaining);
    spdlog::trace("[{}] Preprint remaining: {}s preprint + {}s print = {}s", get_name(), seconds,
                  print_time, total_remaining);
}

void PrintStatusPanel::on_preprint_elapsed_changed(int seconds) {
    // Guard: subjects may not be initialized if called from constructor's observer setup
    if (!subjects_initialized_) {
        return;
    }

    lifecycle_.on_preprint_elapsed_changed(seconds);

    if (lifecycle_.state() != PrintState::Preparing) {
        return;
    }

    // The collector's per-phase elapsed time moves with this tick and fires
    // no subject of its own.
    tiles_.refresh_checklist();

    progress_text_.show_elapsed(lifecycle_.preprint_elapsed_seconds());
}

void PrintStatusPanel::refresh_exclude_objects_available() {
    // Klipper reports defined objects only from the G-code file it is
    // printing, so a print is never a 3MF.
    const int available = helix::ui::pre_start_exclude_available(
                              helix::ui::printer_has_exclude_object(&printer_state_), false,
                              printer_state_.excluded_objects_state().get_defined_objects().size())
                              ? 1
                              : 0;
    lv_subject_set_int(&exclude_objects_available_subject_, available);
    update_objects_text();
}

void PrintStatusPanel::update_objects_text() {
    if (!subjects_initialized_)
        return;
    auto& defined = printer_state_.excluded_objects_state().get_defined_objects();
    auto& excluded = printer_state_.excluded_objects_state().get_excluded_objects();
    int total = static_cast<int>(defined.size());
    int active = std::max(0, total - static_cast<int>(excluded.size()));
    if (total >= 2) {
        char buf[sizeof(objects_text_buf_)];
        std::snprintf(buf, sizeof(buf), "%d/%d", active, total);
        lv_subject_set_string(&objects_text_subject_, buf);
    } else {
        lv_subject_set_string(&objects_text_subject_, "");
    }
}

void PrintStatusPanel::update_button_states() {
    // Drive button enable via subjects; XML `bind_state_if_eq ... state="disabled"
    // ref_value="0"` toggles LV_STATE_DISABLED, and ui_button dims on disabled.
    auto state = lifecycle_.state();
    bool controls_enabled = PrintLifecycleState::is_active(state);

    // The pause/resume and stop button enable states are owned by
    // PrintControlButtons; this panel only drives the timelapse/tune gate.
    lv_subject_set_int(&print_controls_enabled_subject_, controls_enabled ? 1 : 0);

    // Cancel/Reprint visibility is driven entirely by the print_outcome subject
    // via bind_flag_if_eq / bind_flag_if_not_eq on the <ui_button> elements.

    spdlog::debug("[{}] Button states updated: controls={} (state={})", get_name(),
                  controls_enabled ? "enabled" : "disabled", static_cast<int>(state));
}

void PrintStatusPanel::animate_badge_pop_in(lv_obj_t* badge, const char* label) {
    if (!badge) {
        return;
    }

    constexpr int32_t kScaleFinal = 256; // 100% scale

    if (!DisplaySettingsManager::instance().get_animations_enabled()) {
        lv_obj_set_style_transform_scale(badge, kScaleFinal, LV_PART_MAIN);
        lv_obj_set_style_opa(badge, LV_OPA_COVER, LV_PART_MAIN);
        spdlog::debug("[{}] Animations disabled - showing {} badge instantly", get_name(), label);
        return;
    }

    // Pop-in animation: quick scale-up with overshoot, then settle
    constexpr int32_t kPopDurationMs = 300;
    constexpr int32_t kSettleDurationMs = 150;
    constexpr int32_t kScaleStart = 128;     // 50% scale (128/256)
    constexpr int32_t kScaleOvershoot = 282; // ~110% scale

    lv_obj_set_style_transform_scale(badge, kScaleStart, LV_PART_MAIN);
    lv_obj_set_style_opa(badge, LV_OPA_TRANSP, LV_PART_MAIN);

    // Stage 1: Scale up with overshoot + fade in
    lv_anim_t scale_anim;
    lv_anim_init(&scale_anim);
    lv_anim_set_var(&scale_anim, badge);
    lv_anim_set_values(&scale_anim, kScaleStart, kScaleOvershoot);
    lv_anim_set_duration(&scale_anim, kPopDurationMs);
    lv_anim_set_path_cb(&scale_anim, lv_anim_path_overshoot);
    lv_anim_set_exec_cb(&scale_anim, [](void* obj, int32_t value) {
        lv_obj_set_style_transform_scale(static_cast<lv_obj_t*>(obj), value, LV_PART_MAIN);
    });
    lv_anim_start(&scale_anim);

    lv_anim_t fade_anim;
    lv_anim_init(&fade_anim);
    lv_anim_set_var(&fade_anim, badge);
    lv_anim_set_values(&fade_anim, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_duration(&fade_anim, kPopDurationMs);
    lv_anim_set_path_cb(&fade_anim, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&fade_anim, [](void* obj, int32_t value) {
        lv_obj_set_style_opa(static_cast<lv_obj_t*>(obj), static_cast<lv_opa_t>(value),
                             LV_PART_MAIN);
    });
    lv_anim_start(&fade_anim);

    // Stage 2: Settle from overshoot to final size (delayed start)
    lv_anim_t settle_anim;
    lv_anim_init(&settle_anim);
    lv_anim_set_var(&settle_anim, badge);
    lv_anim_set_values(&settle_anim, kScaleOvershoot, kScaleFinal);
    lv_anim_set_duration(&settle_anim, kSettleDurationMs);
    lv_anim_set_delay(&settle_anim, kPopDurationMs);
    lv_anim_set_path_cb(&settle_anim, lv_anim_path_ease_in_out);
    lv_anim_set_exec_cb(&settle_anim, [](void* obj, int32_t value) {
        lv_obj_set_style_transform_scale(static_cast<lv_obj_t*>(obj), value, LV_PART_MAIN);
    });
    lv_anim_start(&settle_anim);

    spdlog::debug("[{}] {} badge animation started", get_name(), label);
}

void PrintStatusPanel::animate_print_complete() {
    animate_badge_pop_in(success_badge_, "complete");
}

void PrintStatusPanel::animate_print_cancelled() {
    animate_badge_pop_in(cancel_badge_, "cancelled");
}

void PrintStatusPanel::animate_print_error() {
    animate_badge_pop_in(error_badge_, "error");
}

// Tune panel handlers delegated to PrintTuneOverlay singleton:
// See get_print_tune_overlay() and handle_*() methods in ui_print_tune_overlay.cpp
// XML callbacks are registered by ui_print_tune_overlay.cpp when the overlay is
// shown or Print Status builds its inline Tune section (prepare_inline())

// PUBLIC API

void PrintStatusPanel::set_temp_control_panel(TemperatureService* temp_panel) {
    temp_control_panel_ = temp_panel;
    spdlog::trace("[{}] TemperatureService reference set", get_name());
}

void PrintStatusPanel::set_filename(const char* filename) {
    // Store the actual filename (may be a temp file path)
    current_print_filename_ = filename ? filename : "";

    // The identity of the running print - including retiring an override that
    // stopped describing it, and resolving a rewritten temp path - is decided by
    // PrinterPrintState before print_filename_ is ever published. The panel
    // only reconciles its local resources (G-code viewer, thumbnail) against it
    // (prestonbrown/helixscreen#1339).
    preview_.on_filename_changed();
}
