// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_exclude_mode_controller.h"
#include "ui_filament_mapping_card.h"
#include "ui_observer_guard.h"
#include "ui_plugin_items_menu.h"
#include "ui_pre_print_options_renderer.h"
#include "ui_print_preparation_manager.h"

#include "ams_remap.h"
#include "gcode_footer_summary.h"
#include "gcode_preview_fetcher.h"
#include "moonraker_types.h"
#include "overlay_base.h"
#include "preflight_validator.h"
#include "print_file_data.h" // For FileHistoryStatus
#include "print_start_inputs.h"
#include "printer_excluded_objects_state.h"
#include "queued_job_options.h"
#include "subject_managed_panel.h"
#include "tools_used_cache.h"

#include <functional>
#include <lvgl.h>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>

// Forward declarations
namespace helix {
class IMoonrakerAPI;
}
class PrintSelectDetailViewTestAccess; // NAMESPACE_OK: test seam befriended below, defined in the
                                       // unit test
namespace helix {
class PrinterState;
}

namespace helix::ui {

/**
 * @file ui_print_select_detail_view.h
 * @brief Detail view overlay manager for print selection panel
 *
 * Handles the file detail overlay that appears when a file is selected,
 * including:
 * - Creating and positioning the detail view widget
 * - Showing/hiding with nav system integration
 * - Delete confirmation modal management
 * - Filament type dropdown synchronization
 *
 * ## Usage:
 * @code
 * PrintSelectDetailView detail_view;
 * detail_view.create(parent_screen);
 * detail_view.set_prep_manager(prep_manager);
 * detail_view.set_on_delete_confirmed([this]() { delete_file(); });
 *
 * // When file selected:
 * detail_view.show(filename, current_path, filament_type);
 *
 * // When back button clicked:
 * detail_view.hide();
 * @endcode
 */

/**
 * @brief Callback when delete is confirmed
 */
using DeleteConfirmedCallback = std::function<void()>;

/**
 * @brief Detail view overlay manager
 *
 * Inherits from OverlayBase for lifecycle management (on_activate/on_deactivate).
 * The NavigationManager calls these hooks automatically when the overlay is
 * pushed/popped from the stack.
 */
class PrintSelectDetailView : public OverlayBase {
  public:
    PrintSelectDetailView() = default;
    ~PrintSelectDetailView() override;

    // Non-copyable, non-movable (owns LVGL widgets with external references)
    PrintSelectDetailView(const PrintSelectDetailView&) = delete;
    PrintSelectDetailView& operator=(const PrintSelectDetailView&) = delete;
    PrintSelectDetailView(PrintSelectDetailView&&) = delete;
    PrintSelectDetailView& operator=(PrintSelectDetailView&&) = delete;

    // === OverlayBase Interface ===

    /**
     * @brief Initialize subjects for pre-print option switches
     *
     * Creates and registers subjects that control switch default states.
     * Skip switches (bed_mesh, qgl, z_tilt, nozzle_clean) default to ON.
     * Add-on switches (timelapse) default to OFF.
     *
     * MUST be called BEFORE create() so bindings can find subjects.
     */
    void init_subjects() override;

    /**
     * @brief Create the detail view widget
     *
     * Creates the print_file_detail XML component and configures it.
     * Must be called before show().
     *
     * @param parent_screen Screen to create detail view on
     * @return Root object of overlay, or nullptr on failure
     */
    lv_obj_t* create(lv_obj_t* parent_screen) override;

    /**
     * @brief Get human-readable overlay name
     * @return "Print File Details"
     */
    const char* get_name() const override {
        return "Print File Details";
    }

    /**
     * @brief Called when overlay becomes visible
     *
     * Resets pre-print subjects to defaults and starts async file scanning.
     */
    void on_activate() override;

    /**
     * @brief Called when overlay is being hidden
     *
     * Closes any open modals, pauses gcode viewer.
     */
    void on_deactivating(DeactivateReason reason) override;

    /**
     * @brief Clean up resources for async-safe destruction
     *
     * Invalidates lifetime tokens so async callbacks bail out.
     * Unregisters from NavigationManager and deinitializes subjects.
     */
    void cleanup() override;

    // === Setup ===

    /**
     * @brief Set dependencies for print preparation
     *
     * @param api IMoonrakerAPI for file operations
     * @param printer_state PrinterState for capability detection
     */
    void set_dependencies(IMoonrakerAPI* api, PrinterState* printer_state);

    /**
     * @brief Wire only the PRINT_START analysis, for before the first open
     *
     * Asks Moonraker nothing else: at panel setup the connection is usually
     * still coming up. set_dependencies() does the rest when a file opens.
     */
    void set_analysis_dependencies(IMoonrakerAPI* api, PrinterState* printer_state);

    /**
     * @brief Set callback for delete confirmation
     */
    void set_on_delete_confirmed(DeleteConfirmedCallback callback) {
        on_delete_confirmed_ = std::move(callback);
    }

    /**
     * @brief Set callback fired when the filament card is tapped.
     *
     * The panel wires this to the one remap opener every entry point shares.
     * The tap is only offered when current_remap_block() answers None, which
     * also drives the chevron and the card's clickable flag.
     */
    void set_on_remap_requested(std::function<void()> callback) {
        on_remap_requested_ = std::move(callback);
    }

    /**
     * @brief Set callback fired when the card's Set up affordance is tapped.
     *
     * Only reachable while current_remap_block() is NeedsPlugin. Wired by the
     * panel to the plugin install modal, so a card that refuses a remap offers
     * the one action that would make it work instead of dead-ending.
     */
    void set_on_plugin_setup_requested(std::function<void()> callback) {
        on_plugin_setup_requested_ = std::move(callback);
    }

    /**
     * @brief Set callback fired from on_deactivating().
     *
     * Every close path funnels through that hook — the back button and
     * backdrop via hide(), but also ESC / go_back() and a navbar switch,
     * which pop the overlay without the owning panel's hide function. The
     * panel wires its back-out bookkeeping (a pending queued start) here so
     * those paths cannot miss it.
     */
    void set_on_dismissed(std::function<void()> callback) {
        on_dismissed_cb_ = std::move(callback);
    }

    /// Set callback fired when a PRINT_START analysis completes, after the view
    /// has rebuilt its option rows from it.
    void set_on_macro_analysis(MacroAnalysisCallback callback) {
        on_macro_analysis_cb_ = std::move(callback);
    }

    /// Set callback fired when file_check_pending() may have changed: the
    /// shown file's scan was asked for or answered, or an option row changed.
    void set_on_print_readiness_changed(std::function<void()> callback) {
        on_print_readiness_changed_cb_ = std::move(callback);
    }

    /// Print waits on the shown file's scan: it is still reading, and an
    /// option as now set needs it (PrintPreparationManager::print_waits_on_scan()).
    [[nodiscard]] bool file_check_pending() const;

    /**
     * @brief Handle a tap on the filament card.
     *
     * Gates on the active backend's remap strategy and, when applicable, fires
     * on_remap_requested_. The view's single tap entry point for the card,
     * reached through FilamentMappingCard::set_on_tap() — the card installs
     * exactly one CLICKED handler of its own, so this must NOT also be wired as
     * a second lv_obj_add_event_cb on the same widget: LVGL would fire both and
     * one tap would open the picker twice.
     */
    void on_color_card_clicked();

    /**
     * @brief Handle a tap on one filament chip.
     *
     * The same gate as on_color_card_clicked(): NeedsPlugin explains, any other
     * block does nothing, and None opens chip @p chip's slot dropdown under
     * @p trigger (FilamentMappingCard::open_slot_picker()), or the full mapping
     * modal where Print would not carry out a stored pick
     * (print_carries_out_chip_pick()).
     */
    void on_chip_clicked(size_t chip, lv_obj_t* trigger);

    /**
     * @brief Why a tap on the filament card cannot open the picker, or None.
     *
     * The single answer behind the chevron, the card's clickable flag, the
     * disabled look, the stated reason and the tap guard, so none of them can
     * describe a different state from the others. An instance method because
     * two of its three terms are per-job: the tools this file uses, and the
     * service-side plugin a rewrite needs.
     *
     * The card is the only way into the picker from this screen, so a chevron
     * that lights on an unavailable backend is a tap the user is invited to
     * make and then refused.
     */
    [[nodiscard]] helix::printer::RemapBlock current_remap_block() const;

    /// The remap gate a card or chip tap passes: false (after opening the help
    /// modal for NeedsPlugin) unless current_remap_block() is None.
    /// @param what "card" or "chip", for the log
    bool remap_tap_allowed(const char* what);

    /// Whether the active backend's Print carries out a pick the chip dropdown
    /// stores (helix::printer::print_carries_out_stored_pick()). When it does not,
    /// a chip tap opens the full mapping modal instead.
    [[nodiscard]] bool print_carries_out_chip_pick() const;

    /**
     * @brief Explain the card's remap state, and offer the fix when there is one.
     *
     * Opened from the card's help icon. The icon is its own clickable object
     * rather than a chip that bubbles to the card, because LVGL refuses
     * PRESSED/PRESSING/CLICKED on anything carrying LV_STATE_DISABLED - a greyed
     * card takes no taps at all, so the explanation has to hang off something
     * that is still enabled.
     */
    void show_remap_help_modal();

    /// Opens the plugin items menu for the file shown, below the more button, with
    /// the print_file context as it stands now (metadata not yet loaded is left out).
    void show_plugin_actions();

    /**
     * @brief Set the visible subject for XML binding
     *
     * The subject should be initialized to 0 (hidden).
     */
    void set_visible_subject(lv_subject_t* subject) {
        visible_subject_ = subject;
    }

    /**
     * @brief The details row's material subject, written with the materials the
     * print uses (helix::used_materials_text over the card's used tools).
     *
     * Republished whenever the used tools or the palette change; left alone when
     * the file names no material, so the caller's text stands.
     */
    void set_material_text_subject(lv_subject_t* subject) {
        material_text_subject_ = subject;
    }

    /// Write the details row's material text now (no-op without a subject).
    void publish_material_text();

    // === Visibility ===

    /**
     * @brief Show the detail view overlay
     *
     * Pushes overlay via nav system and triggers G-code scanning.
     *
     * @param filename Selected filename (for G-code scanning)
     * @param current_path Current directory path
     * @param filament_type Filament type from metadata (for dropdown default)
     * @param filament_colors Optional tool colors for multi-color prints
     * @param filament_materials Optional per-tool materials from metadata
     * @param file_size_bytes File size from Moonraker metadata (for safety checks)
     * @param modified_timestamp File mtime (tools-used cache validation)
     * @param gcode_end_byte Offset where the G-code body ends (Moonraker
     *        metadata); 0 when unknown. Sizes the footer read.
     * @param local_path The file on this host when Moonraker has no copy (a
     *        USB stick); every read then comes from it and none from Moonraker.
     */
    void show(const std::string& filename, const std::string& current_path,
              const std::string& filament_type,
              const std::vector<std::string>& filament_colors = {},
              const std::vector<std::string>& filament_materials = {}, size_t file_size_bytes = 0,
              time_t modified_timestamp = 0, uint64_t gcode_end_byte = 0,
              const std::string& local_path = {});

    /**
     * @brief Hide the detail view overlay
     *
     * Uses nav system to properly hide with backdrop management.
     */
    void hide();

    /// Replaces the shown file's slicer palette: a .3mf's plates each use
    /// their own filaments, and stepping to another plate swaps them.
    void set_file_palette(const std::vector<std::string>& filament_colors,
                          const std::vector<std::string>& filament_materials);

    /// Toggle the preview between slicer-intended colors (true) and actual loaded
    /// AMS slot colors (false). Session-local; the panel's toggle callback calls
    /// this with the switch's checked state.
    void set_prefer_sliced_colors(bool prefer_sliced);

    /**
     * @brief Whether the current file's gcode has finished parsing.
     *
     * Set true in the gcode-viewer load callback AFTER the pre-flight
     * validator has run, so a true return guarantees preflight_result() is
     * fresh for the loaded file. The print-start gate waits on this to close
     * the race where Print is tapped before parse completes.
     */
    [[nodiscard]] bool is_gcode_loaded() const {
        return gcode_loaded_;
    }

    /**
     * @brief Whether pre-flight inputs are ready for the print-start gate.
     *
     * True once EITHER the visual gcode viewer has parsed (full platforms) OR
     * the headless tools_used scan has completed (runs on ALL platforms,
     * including 2D-only where the viewer skips parsing). On either path
     * recompute_preflight() has run, so preflight_result() is fresh.
     *
     * This is the signal the print-start gate must wait on — NOT is_gcode_loaded(),
     * which never becomes true on 2D-only platforms and would hang the print.
     */
    [[nodiscard]] bool is_preflight_ready() const {
        return gcode_loaded_ || headless_scan_done_;
    }

    /**
     * @brief Whether a Print tap can be evaluated now.
     *
     * is_preflight_ready(), and the file scan has answered the printer-stopping
     * command question for this file (or the wait for it timed out). The mapping
     * card keys on is_preflight_ready() alone.
     */
    [[nodiscard]] bool is_print_start_ready() const;

    /**
     * @brief Run @p cb once the gcode parse + pre-flight validation complete.
     *
     * If the gcode is already loaded, @p cb is invoked synchronously (main
     * thread). Otherwise it is stored and fired exactly once from the load
     * callback after preflight_result() is populated. Only one pending
     * callback is tracked; a later call overwrites an earlier pending one.
     * Cleared on show() so a stale attempt from a previous file can't fire.
     */
    void run_when_loaded(std::function<void()> cb);

    /**
     * @brief Run @p cb once a Print tap can be evaluated (is_print_start_ready()).
     *
     * Unlike run_when_loaded() this fires when EITHER the viewer parse OR the
     * headless tools_used scan completes, and the file scan has answered — so it
     * never hangs on 2D-only platforms. If already ready, runs @p cb
     * synchronously. A safety timeout (see kPreflightReadyTimeoutMs) fires
     * @p cb anyway if the answers do not arrive, so a stuck/failed scan can never
     * wedge the print: the print proceeds without those checks rather than never
     * starting.
     */
    void run_when_preflight_ready(std::function<void()> cb);

    // === Pre-start object picks ===

    /// Re-read the file's objects: the scan's list, extended by the full parse
    /// once the viewer has it. Publishes whether the skip button shows.
    void refresh_exclude_objects();

    /// Re-run the fit check over what is known of the shown file and publish
    /// detail_fit_check_severity / detail_fit_check_text.
    void refresh_fit_check();

    /// Ask the plugin for the shown file's analysis, for the fit check.
    void request_fit_record();

    /// Read what the shown file sends (helix::gcode::ToolsSent) when the fit
    /// check's tool verdict waits on it (helix::fit_wants_tools_sent()) and no
    /// plugin record is still to come; once per file version.
    void read_tools_sent_if_wanted();

    /// Print need not wait on what the file sends: read, given up on, timed
    /// out, or not needed for the fit verdict.
    [[nodiscard]] bool tools_sent_settled() const;

    /// Pick or un-pick a defined object (matched upper-case). A name the
    /// printer cannot be sent is refused with a toast.
    void toggle_exclude_pick(const std::string& name);

    /// Picked objects, in defined order; none while the skip option is not offered.
    [[nodiscard]] std::vector<std::string> exclude_picks() const;

    /// Clear every pick; true when any of them was offered.
    bool drop_exclude_picks();

    /// Whether the picks cover every object, which would print nothing.
    [[nodiscard]] bool all_objects_picked() const;

    [[nodiscard]] const helix::PrinterExcludedObjectsState& exclude_objects() const {
        return exclude_objects_;
    }

    /// Keep the picks while the view is hidden for a print start, so a start
    /// that fails comes back to the same file with them intact. The next
    /// show() spends the hold: the same file keeps its picks, another file
    /// clears them.
    void hold_picks_for_start(bool hold) {
        picks_held_for_start_ = hold;
    }
    [[nodiscard]] bool picks_held_for_start() const {
        return picks_held_for_start_;
    }

    /// Open or close exclude mode over the preview: map + list in thumbnail
    /// mode, render badges + list in 2D/3D. Taps toggle picks.
    void toggle_exclude_mode();
    [[nodiscard]] bool is_exclude_mode_open() const {
        return exclude_mode_.is_open();
    }

    // Note: is_visible() inherited from OverlayBase

    // === Delete Confirmation ===

    /**
     * @brief Show delete confirmation dialog
     *
     * @param filename Filename to display in confirmation message
     */
    void show_delete_confirmation(const std::string& filename);

    /**
     * @brief Hide delete confirmation dialog
     */
    void hide_delete_confirmation();

    // === Widget Access ===

    /**
     * @brief Get the detail view widget
     * @note Returns overlay_root_ from OverlayBase
     */
    [[nodiscard]] lv_obj_t* get_widget() const {
        return overlay_root_;
    }

    /**
     * @brief Get the print button (for enable/disable state)
     */
    [[nodiscard]] lv_obj_t* get_print_button() const {
        return print_button_;
    }

    /**
     * @brief Get the print preparation manager
     */
    [[nodiscard]] PrintPreparationManager* get_prep_manager() const {
        return prep_manager_.get();
    }

    /**
     * @brief Current toggle state of every rendered option row (id -> on)
     *
     * The queue path's snapshot of the detail view's option rows: what gets
     * stored with the queued job so it can be re-applied when the job starts.
     */
    [[nodiscard]] std::map<std::string, bool> collect_option_states() const;

    /**
     * @brief Override the NEXT render's initial option-row states
     *
     * The queued-job start path's counterpart of collect_option_states():
     * states are handed back before show() so the rows for that one file open
     * as they were saved, not at default_enabled. Applied in on_activate()
     * right after populate_option_rows() re-initializes the rows, then
     * consumed — a later show starts from defaults again. Each row reads its
     * state through helix::queue::saved_option_state(), the rule a queued start
     * with no file view shares: ids with no row drop, rows the job saved
     * nothing for keep their defaults.
     */
    void seed_option_states(helix::queue::QueuedJobOptions saved);

    /**
     * @brief Get current filament mappings from the mapping card
     */
    [[nodiscard]] std::vector<helix::ToolMapping> get_filament_mappings() const {
        return filament_mapping_card_.get_mappings();
    }

    /**
     * @brief Get per-tool gcode info from the mapping card
     */
    [[nodiscard]] std::vector<helix::GcodeToolInfo> get_filament_tool_info() const {
        return filament_mapping_card_.get_tool_info();
    }

    /**
     * @brief Per-tool gcode info for the tools THIS file actually uses.
     *
     * Single source of truth for "the per-tool color/material of the used
     * tools". Builds the full slicer palette via
     * FilamentMappingCard::build_tool_info(current_filament_colors_,
     * current_filament_materials_) — the same Moonraker-metadata data the color
     * swatches use, populated on ALL platforms — then keeps only the entries
     * whose tool_index is in tools_used_effective() (original tool_index
     * preserved). Decouples preflight/remap from the mapping card INSTANCE's
     * tool_info_, which is empty on the U1/headless path.
     */
    [[nodiscard]] std::vector<helix::GcodeToolInfo> get_used_tool_info() const;

    /**
     * @brief The mapping the print will actually use — display + gate source.
     *
     * Whenever the card is showing it has seeded mappings_ — on every backend,
     * editable or not — and any edit made through the remap picker landed
     * there, so this returns get_mappings() unchanged. When the card is not
     * showing get_mappings() is empty, so we compute the effective mapping via
     * FilamentMapper::effective_mappings() using effective_auto_match(). This
     * is the single helper the chips, the 3D preview and the pre-flight gate
     * consult, so they resolve identically.
     */
    [[nodiscard]] std::vector<helix::ToolMapping> effective_mappings() const;

    /**
     * @brief Whether auto (color+type) matching applies for this backend.
     *
     * Delegates to AmsState::effective_auto_match(), which owns the rule and
     * documents it: non-editable-card backends (U1 / ACE) always auto-match,
     * editable ones honor SettingsManager::get_auto_color_map(). Shared with
     * PrintStatusPanel so the swatches here and the viewer's per-tool colors
     * there resolve to the same lane.
     */
    [[nodiscard]] bool effective_auto_match() const;

    /**
     * @brief Logical tools the parsed gcode body actually uses.
     *
     * Returns ParsedGCodeFile::tools_used_indices from the gcode viewer's
     * parsed file (empty if no file is parsed). Read the same way
     * recompute_preflight() does. Consumed by the print-start gate to build
     * the Snapmaker U1 native print_task_config command sequence.
     */
    [[nodiscard]] std::set<int> get_tools_used() const;

    /**
     * @brief The shown .3mf plate's tools, from the slice summary its palette
     *        was taken from (set_file_palette() or show()).
     *
     * Marks the palette as numbering the file's tools, until the next palette
     * replaces it. A non-empty @p tools settles the used-tool question as a
     * scan of the file would.
     */
    void set_archive_plate_tools(std::set<int> tools);

    /// Whether the shown palette's index is the file's G-code tool number
    /// (print_start::palette_numbers_tools()).
    [[nodiscard]] bool palette_numbers_tools() const;

    /// Per-tool grams the slicer itself recorded, or empty when unknown.
    /// The only per-tool quantity in the pipeline with an unambiguous unit -
    /// the slicer labels the line `[g]`.
    [[nodiscard]] std::vector<double> get_tool_grams() const {
        return headless_tool_grams_;
    }

    /// What the file does, for the file-fits-printer check: the plugin's
    /// analysis when it answered, else this view's head scan, the metadata and
    /// the preview's model box (fit_file_from_sources()).
    [[nodiscard]] helix::FitFile get_fit_file() const;

    /**
     * @brief Effective tool→slot remap the print will actually use.
     *
     * Built from the mapping card's current mappings. Contains ONLY real
     * remaps: an entry tool_index → mapped_slot is included only when
     * mapped_slot >= 0 AND mapped_slot != the head the backend's FirmwareRouting
     * gives that tool. Tools mapped to their identity
     * head are omitted (the firmware default already routes them).
     *
     * On Snapmaker U1 today the mapping card is hidden so get_mappings() is
     * empty and this returns empty (identity / Part A). It becomes non-empty
     * once the U1 remap modal lands (Batch 2) — kept forward-compatible.
     */
    [[nodiscard]] std::map<int, int> get_effective_remap() const;

    /**
     * @brief Push a chosen tool→slot mapping into the card's store.
     *
     * Used by the U1 native-remap flow: the inline card widget is hidden, but
     * its mappings_ store still feeds get_effective_remap() and
     * recompute_preflight(). Storing here makes the chosen map flow to BOTH the
     * pre-flight gate and the print-start SET_PRINT_EXTRUDER_MAP send without a
     * visible card. Fires the card's on_mappings_changed_ → recompute_preflight().
     */
    void set_filament_mappings(std::vector<helix::ToolMapping> mappings);

    /**
     * @brief Get per-tool filament materials from gcode metadata
     *
     * Available even when AMS is not present (unlike get_filament_tool_info
     * which relies on the mapping card).
     */
    [[nodiscard]] const std::vector<std::string>& get_filament_materials() const {
        return current_filament_materials_;
    }

    /**
     * @brief Get available AMS slots from the mapping card
     */
    [[nodiscard]] const std::vector<helix::AvailableSlot>& get_available_slots() const {
        return filament_mapping_card_.get_available_slots();
    }

    /**
     * @brief Get the cached pre-flight validation result for the current file.
     *
     * Computed in try_extract_gcode_colors() after the gcode is parsed, for
     * ALL AMS backends (including those whose mapping card is hidden, e.g.
     * Snapmaker U1 / ACE). Read by the print-start gate and
     * the enriched pre-print modal. Empty (no checks) until a file is parsed.
     */
    [[nodiscard]] const helix::PreflightResult& preflight_result() const {
        return preflight_result_;
    }

    /**
     * @brief Re-run the backend-agnostic pre-flight validator and republish.
     *
     * Rebuilds the per-tool intent (filtered to the precise tools_used set from
     * the parsed gcode), re-reads available slots from AmsState, computes the
     * default mapping, runs PreflightValidator::validate, caches the result into
     * preflight_result_.
     *
     * Called once after parse (from try_extract_gcode_colors()) and again after
     * a native tool→slot remap so the print-start gate reflects the new mapping.
     * No-op until the gcode is loaded (gcode_viewer_ has a parsed file).
     */
    void recompute_preflight();

    /**
     * @brief Open the filament mapping modal (tool→slot reassignment).
     *
     * Thin passthrough to the embedded FilamentMappingCard's modal. Used by the
     * pre-flight gate's "Map Filament…" button for native-routing backends (AFC, Happy
     * Hare, CFS, AD5X-IFS, toolchanger). Applied mappings flow through the card's
     * existing on_mappings_changed path, which recomputes pre-flight.
     */
    void open_filament_mapping_modal();

    /**
     * @brief Get cached file metadata from the most recent async fetch
     *
     * Populated after the metadata fetch completes. Returns nullopt if the
     * user opened the detail view before the fetch finished.
     */
    [[nodiscard]] std::optional<FileMetadata> get_file_metadata() const {
        return cached_file_metadata_;
    }

    /// The shown file's identity, PrintPreparationManager::scan_key(): the key
    /// of its operations scan and of its ToolsUsedCache entry.
    [[nodiscard]] std::string current_file_key() const;

    // === Checkbox Access (for prep manager setup) ===

    [[nodiscard]] lv_obj_t* get_bed_mesh_checkbox() const {
        return bed_mesh_checkbox_;
    }
    [[nodiscard]] lv_obj_t* get_qgl_checkbox() const {
        return qgl_checkbox_;
    }
    [[nodiscard]] lv_obj_t* get_z_tilt_checkbox() const {
        return z_tilt_checkbox_;
    }
    [[nodiscard]] lv_obj_t* get_nozzle_clean_checkbox() const {
        return nozzle_clean_checkbox_;
    }
    [[nodiscard]] lv_obj_t* get_timelapse_checkbox() const {
        return timelapse_checkbox_;
    }

    // === Subject Access ===

    [[nodiscard]] lv_subject_t* get_prep_time_estimate_subject() {
        return &prep_time_estimate_subject_;
    }

    void set_prep_estimate_visible(int visible) {
        lv_subject_set_int(&preprint_estimate_visible_, visible);
    }

    // === Resize Handling ===

    /**
     * @brief Handle resize event - update responsive padding
     *
     * @param parent_screen Parent screen for height calculation
     */
    void handle_resize(lv_obj_t* parent_screen);

    /**
     * @brief Update the print history status display
     *
     * @param status The history status (NEVER_PRINTED, CURRENTLY_PRINTING, COMPLETED, FAILED)
     * @param success_count Number of successful prints (used when status is COMPLETED)
     */
    void update_history_status(FileHistoryStatus status, int success_count);

  protected:
    /**
     * @brief Called after widget tree is destroyed by destroy_overlay_ui()
     *
     * Nulls all child widget pointers so that create() works correctly
     * when re-invoked on next open. Also invalidates lifetime tokens
     * so in-flight async callbacks bail out (they may reference stale
     * widget pointers like gcode_viewer_).
     */
    void on_ui_destroyed() override;

  private:
    friend class ::PrintSelectDetailViewTestAccess;

    /// Keep the file's fetched metadata and re-estimate the prep time, which
    /// heats to the metadata's first-layer temperatures. Metadata fetched for
    /// @p file_key, a current_file_key(), is dropped once another file shows.
    /// @return false when dropped
    bool apply_file_metadata(const std::string& file_key, const FileMetadata& metadata);

    /**
     * @brief LV_EVENT_DELETE hook on the detail root: the only notice this view
     *        gets when the tree is deleted by anything other than
     *        destroy_overlay_ui()
     *
     * Queued observers, timers and load callbacks would otherwise reach the
     * freed children through the cached pointers. Drops them via
     * forget_cached_widgets() and marks the tree dead; the teardown proper
     * waits for reclaim_deleted_tree(), outside LVGL's delete event.
     */
    static void on_root_deleted(lv_event_t* e);

    /**
     * @brief Finish the teardown of a tree on_root_deleted() marked dead
     *
     * Drops the navigation registration and overlay_root_, then runs
     * on_ui_destroyed(), so the next show() re-creates the tree. A no-op while
     * the tree is alive. show(), hide() and cleanup() call it first.
     */
    void reclaim_deleted_tree();

    /// overlay_root_ is set and still names a live tree.
    [[nodiscard]] bool tree_alive() const {
        return overlay_root_ != nullptr && !tree_deleted_;
    }

    /**
     * @brief Drop every cached pointer to a child of the detail tree
     *
     * Idempotent, and touches no LVGL object, so it is safe from inside LVGL's
     * delete event. Called by on_root_deleted() and on_ui_destroyed(). Leaves
     * overlay_root_ alone: reclaim_deleted_tree() needs it to drop the
     * navigation registration keyed on it.
     */
    void forget_cached_widgets();

    /// Take the delete hook off delete_hook_root_, if that widget is still alive.
    void uninstall_root_delete_hook();

    /// The root on_root_deleted() is installed on. Cleared only by the hook firing
    /// or by uninstall_root_delete_hook(), so a replaced root's late delete event
    /// is told apart from the live tree's.
    lv_obj_t* delete_hook_root_ = nullptr;

    /// Set by on_root_deleted(): overlay_root_ names freed memory until
    /// reclaim_deleted_tree() runs.
    bool tree_deleted_ = false;

    // === Dependencies ===
    IMoonrakerAPI* api_ = nullptr;
    PrinterState* printer_state_ = nullptr;
    lv_subject_t* visible_subject_ = nullptr;
    lv_subject_t* material_text_subject_ = nullptr; ///< see set_material_text_subject()

    /// The card's used-tools filter, then the details row that follows it.
    void set_card_used_tools(std::optional<std::set<int>> used);

    // === Widget References ===
    // Note: overlay_root_ inherited from OverlayBase holds the main widget
    lv_obj_t* parent_screen_ = nullptr;
    lv_obj_t* confirmation_dialog_widget_ = nullptr;
    lv_obj_t* print_button_ = nullptr;
    lv_obj_t* gcode_viewer_ = nullptr;

    // Pre-print option checkboxes
    lv_obj_t* bed_mesh_checkbox_ = nullptr;
    lv_obj_t* qgl_checkbox_ = nullptr;
    lv_obj_t* z_tilt_checkbox_ = nullptr;
    lv_obj_t* nozzle_clean_checkbox_ = nullptr;
    lv_obj_t* purge_line_checkbox_ = nullptr;
    lv_obj_t* timelapse_checkbox_ = nullptr;

    // History status display
    lv_obj_t* history_status_row_ = nullptr;
    lv_obj_t* history_status_icon_ = nullptr;
    lv_obj_t* history_status_label_ = nullptr;

    // G-code viewer visibility mode (0=thumbnail, 1=3D, 2=2D)
    lv_subject_t detail_gcode_viewer_mode_{};
    // 1 while the viewer draws 2D although 3D was asked for
    lv_subject_t detail_preview_drawn_2d_{};
    // G-code loading indicator (0=hidden, 1=visible)
    lv_subject_t detail_gcode_loading_{};

    /// Indexing progress 0-100; 0 = nothing to show (spinner). Driven by
    /// progress_timer_ polling the viewer while detail_gcode_loading_ is 1.
    lv_subject_t detail_gcode_progress_{};
    lv_subject_t detail_gcode_progress_text_{};
    char detail_gcode_progress_text_buf_[64]{};

    /// Polls the viewer's load progress onto the subjects above. Raw lv_timer_t,
    /// so it MUST be cancelled from both cleanup paths and the destructor —
    /// StaticPanelRegistry::destroy_all() runs before lv_deinit(), and a timer
    /// left armed on a freed `this` is #1173. cancel_progress_timer() is the one
    /// shared stop; it uses lv_timer_cancel_safe().
    lv_timer_t* progress_timer_ = nullptr;
    void start_progress_timer();
    void cancel_progress_timer();
    /// Timer body: reads the viewer's load progress onto the subjects and
    /// stops itself once loading is over.
    void poll_load_progress();
    // 1 = the gcode viewer has rendered its first real frame. The thumbnail
    // (which sits on top of the viewer in z-order) stays visible until this
    // flips, covering the gray viewer during the load-to-render gap.
    lv_subject_t detail_viewer_first_frame_{};

    /// Whether the viewer widget is hidden, per preview_viewer_hidden(). Bound
    /// by print_file_detail.xml; kept in step by refresh_viewer_visibility().
    lv_subject_t detail_viewer_hidden_{};

    /// Recompute detail_viewer_hidden from the render mode and first-frame
    /// state. Call after either changes - they are written from several places
    /// and the rule must not be restated at any of them.
    void refresh_viewer_visibility();
    // 1 = show slicer-intended colors instead of loaded AMS slot colors.
    // View-local, resets to 0 (actual) on every show().
    lv_subject_t detail_prefer_sliced_colors_{};
    // 1 = the options scroll area has content below its visible bottom edge.
    // Drives the bottom fade cue's visibility binding in print_file_detail.xml;
    // updated by update_options_more_below() from the scroll area's
    // scroll/size/layout events and after the option rows are populated.
    lv_subject_t detail_options_more_below_{};
    // 0 = mapping/swatch chips not authoritative yet (XML shows skeletons),
    // 1 = authoritative chip state rendered. Mirrors is_preflight_ready() —
    // the same readiness the print-start gate waits on. Flips 0→1 at show()
    // on a tools-used cache hit, else when the headless scan or the viewer
    // parse completes; back to 0 in on_deactivate(). Published ONLY via
    // publish_mapping_ready().
    lv_subject_t detail_mapping_ready_{};
    /// The file's objects with the pending picks as its excluded set. Private
    /// to this view: init_subjects(false) keeps it off the XML registry.
    helix::PrinterExcludedObjectsState exclude_objects_;
    /// Exclude mode over this view's preview.
    helix::ui::ExcludeModeController exclude_mode_;
    ObserverGuard exclude_picks_observer_;
    ObserverGuard exclude_capability_observer_;
    /// See hold_picks_for_start().
    bool picks_held_for_start_ = false;
    /// True when the view deactivated for a print start, so on_ui_destroyed()
    /// leaves the downloaded gcode_temp copy on disk for PrintStatus to reuse.
    bool preserve_temp_gcode_for_print_ = false;
    /// 1 when the skip button shows (pre_start_exclude_available()).
    lv_subject_t detail_exclude_available_{};
    lv_subject_t detail_exclude_pick_count_{};
    lv_subject_t detail_exclude_pick_count_text_{};
    char detail_exclude_pick_count_text_buf_[8]{};
    /// Push the pick count and the viewer's faded set from the picks.
    void publish_exclude_picks();
    helix::gcode::PreviewCacheLease temp_gcode_lease_; // Retained downloaded gcode file path
    bool gcode_loaded_ = false; // Whether gcode file has been loaded into viewer
    /// The file whose G-code the viewer was last given; its parse belongs to it.
    std::string viewer_file_;
    // Pending print-attempt (or other) callback registered via run_when_loaded()
    // while a parse was still in flight. Fired once from the load callback after
    // preflight_result_ is fresh, then cleared. Reset on show().
    std::function<void()> on_loaded_cb_;

    // --- Shared gcode download (ONE file + ONE download per open) ---
    // The headless tools scan and the viewer preview share a single canonical
    // file (canonical_gcode_path()) and a single in-flight transfer; the fetcher
    // fans the result out to every caller waiting on it (main thread).
    helix::ui::GcodePreviewFetcher gcode_fetcher_{"DetailView"};

    // Absolute path of Moonraker's `gcodes` root, but ONLY when Moonraker runs
    // on this machine — "" whenever the file must come over HTTP. Resolved once
    // per view (server.files.roots), because on the printer itself the file we
    // were copying was already on local disk: a 13 MB G-code took 26 s to stream
    // flash -> loopback -> flash before anything could be parsed out of it.
    std::string local_gcodes_root_;
    // Set once the resolve has been ATTEMPTED, so a printer with no
    // server.files.roots (older forks) is asked once, not on every open.
    bool local_gcodes_root_resolved_ = false;

    // --- Headless tools_used scan (works on ALL platforms incl. 2D-only) ---
    // The visual gcode viewer does NOT parse on 2D-only platforms (Snapmaker U1,
    // AD5M, small screens), so tools_used and the pre-flight "ready" signal must
    // come from a separate, memory-safe streaming scan. Kicked off in
    // on_activate(); completion sets headless_scan_done_ and runs
    // recompute_preflight() so the gate has a fresh result even when the viewer
    // never parsed. See kick_off_headless_tools_scan().
    std::optional<std::set<int>> headless_tools_used_; // result of the streaming scan
    bool palette_from_archive_ = false; // set_archive_plate_tools() named this palette's tools

    /// Per-tool grams from the G-code footer's `filament used [g]` line, when a
    /// footer read answered. Slot-aligned with tool index; empty when the scan
    /// fell back to the Tn parse (which counts tools but not grams) or never
    /// ran. Deliberately NOT cached alongside tools_used: an absent vector must
    /// read as "no opinion", and a stale one would price the wrong file.
    std::vector<double> headless_tool_grams_;

    /// True once the "what colors does this file print in" question has an
    /// ANSWER — including the answer "nothing knows". Metadata carrying a
    /// palette settles it at show(); otherwise the footer read settles it when
    /// it lands or definitively cannot, and a viewer load settles it too.
    ///
    /// Distinct from "a palette exists" on purpose: a file whose colors nothing
    /// can supply must still resolve, or detail_mapping_ready never flips and
    /// the chips sit on the skeleton forever. Gating the latch on this is what
    /// stops a tools-used cache hit from publishing chips built out of neutral
    /// stand-ins as though they were the file's own colors.
    bool palette_settled_ = false;
    bool headless_scan_done_ = false; // scan finished (success/empty/fail/timeout)
    // True ONLY where the scan actually SETTLED: apply_scan_result(),
    // the show() cache-hit seed, or the no-API early-out. Deliberately NOT
    // set by the preflight safety timeout, which flips headless_scan_done_
    // while a download/scan may still be in flight. Gates oversize-reject
    // removal of the canonical gcode file — removing it under a still-running
    // scan would make the scanner see "no file" ≡ "no tools" and persist an
    // authoritative-empty tools set (the Finding-1 poison).
    bool headless_scan_settled_ = false;
    /// The wait for the file scan's printer-stopping command answer timed out.
    bool printer_stop_wait_timed_out_ = false;
    // Pending callback registered via run_when_preflight_ready() while neither the
    // viewer parse nor the headless scan had completed. Fired once when readiness
    // arrives (or on the safety timeout), then cleared. Reset on show().
    std::function<void()> on_preflight_ready_cb_;
    lv_timer_t* preflight_ready_timeout_timer_ = nullptr; // safety fallback; never wedge a print

    // Safety fallback: if neither the viewer parse nor the headless scan reports
    // readiness within this window, fire the deferred print attempt anyway
    // (graceful degradation — print without Part A's optimization, never hang).
    static constexpr uint32_t kPreflightReadyTimeoutMs = 8000;

    // Pre-print option toggle state lives in `option_rows_renderer_` (one
    // heap-allocated subject per option) — the legacy fixed six subjects
    // (preprint_bed_mesh_, preprint_qgl_, etc.) were retired in Phase 3.5.
    lv_subject_t filament_mapping_visible_{}; // 1 = filament card visible (AMS+tools)
    // 1 = tapping the filament card opens the remap picker. Drives BOTH the
    // chevron that advertises the tap and the card's own clickable flag, so a
    // card that cues a tap and a card that answers one can never disagree.
    // Published with filament_mapping_visible_ by publish_card_visibility().
    lv_subject_t color_card_remappable_{};
    // The rest of the card's remap story, published from the same place. One
    // RemapBlock decides all four, so the greyed card, its stated reason and the
    // affordance that fixes it cannot describe different states.
    // 1 = the one case where the card would otherwise lie: a job this printer
    // could remap, refused only because the plugin is absent. Drives the
    // disabled look AND the Set up affordance, because they are one condition.
    lv_subject_t color_card_remap_needs_setup_{};
    // 1 = the card carries something worth explaining, so show the help icon.
    // Covers both the refusal and the "this will misfile your history" advisory;
    // the copy is chosen when the icon is tapped, not when it is published.
    lv_subject_t color_card_remap_help_visible_{};
    // The fit check's verdict for the shown file: 0 none, 1 notes only,
    // 2 warnings, 3 a block, and one line per finding.
    lv_subject_t detail_fit_severity_{};
    lv_subject_t detail_fit_text_{};
    char detail_fit_text_buf_[512]{};
    // The plugin's analysis of the shown file, as the fit check reads it.
    std::optional<helix::FitFile> fit_record_;
    // No plugin record is still to come for the shown file: none was asked
    // for, or its answer landed.
    bool fit_record_settled_ = false;
    // What the shown file sends, from this view's read or the tools-used
    // cache; unset when nothing read it.
    std::optional<helix::gcode::ToolsSent> tools_sent_;
    // The file version that read was started for: one attempt per version.
    std::optional<std::pair<std::string, FileVersion>> tools_sent_attempt_;
    // The read is in flight.
    bool tools_sent_pending_ = false;
    // The Print readiness timeout gave up waiting on it.
    bool tools_sent_wait_timed_out_ = false;
    /// 1 while an enabled plugin declares a print_file menu item: the button row
    /// becomes Delete, more, Print as square icon buttons. Set on every show().
    lv_subject_t print_detail_has_plugin_items_{};
    helix::ui::PluginItemsMenu plugin_items_menu_;
    // Whether a job rewrite can run, in the tri-state the pre-print option rows
    // that need one bind their visibility to: 1 yes, 0 no, -1 not known yet.
    // Published by publish_rewrite_availability().
    lv_subject_t gcode_rewrite_available_{};
    // Cached backend-agnostic pre-flight validation result for the current file.
    // Computed in try_extract_gcode_colors() once the gcode is parsed (works
    // even when the mapping card is hidden, e.g. Snapmaker U1 / ACE). Read by the
    // print-start gate and the enriched pre-print modal. Empty until a file parses.
    helix::PreflightResult preflight_result_{};
    lv_subject_t prep_time_estimate_subject_{}; // formatted prep time string for bind_text
    lv_subject_t preprint_estimate_visible_{};  // 1 while the estimate line has text
    char prep_time_estimate_buf_[64]{};         // buffer backing the string subject
    SubjectManager subjects_;                   // RAII manager for subject cleanup
    // Note: subjects_initialized_ inherited from OverlayBase

    // Live re-color when AMS slot colors/presence change while this view is open.
    // Observes the STATIC AmsState::slots_version subject — no SubjectLifetime
    // token (singleton, not a per-slot dynamic subject).
    ObserverGuard slots_version_observer_;
    ObserverGuard tool_map_version_observer_; ///< printer tool-table moves (same lifetime)
    ObserverGuard external_spool_observer_;   ///< the loaded chips' spool (same lifetime)
    ObserverGuard auto_color_map_observer_;   ///< auto-color-map setting flips
    // The plugin probe completes after first paint and the Moonraker version
    // lands with discovery, so both arrive after the card has already published.
    // Without these the card would sit in its Probing look for the session.
    ObserverGuard plugin_installed_observer_;
    ObserverGuard moonraker_degraded_observer_;

    // Print preparation manager (owns it)
    std::unique_ptr<PrintPreparationManager> prep_manager_;

    // The one filament card: renders the chips and owns the mapping state.
    FilamentMappingCard filament_mapping_card_;

    // Dynamically-built option toggle rows for the active printer's
    // PrePrintOptionSet. Populated in on_activate() and rebuilt when the
    // printer type changes. Owns per-option state subjects.
    PrePrintOptionsRenderer option_rows_renderer_;
    lv_obj_t* pre_print_options_container_ = nullptr;
    // The scroll area wrapping the four option cards; owns the scroll cue's
    // data (see detail_options_more_below_) and half of the portrait preview
    // measurement (see fit_portrait_preview()). The card is the other half of
    // that measurement; both are children of overlay_root_ and die with it.
    // fit_pending_ dedupes the deferred fit (one queued run at a time); it is
    // cleared when the run fires and on every teardown path, where a queued
    // run dies with its token.
    lv_obj_t* options_scroll_ = nullptr;
    lv_obj_t* detail_card_ = nullptr;
    bool fit_pending_ = false;
    /// Printer type and option ids the rows were last built for.
    std::string last_rendered_rows_;

    // States handed over by seed_option_states(), applied over the freshly
    // populated rows by the next on_activate() and consumed there.
    std::optional<helix::queue::QueuedJobOptions> pending_option_seed_;

    // === Cached show() parameters (used by on_activate) ===
    std::string current_filename_;
    std::string current_path_;
    std::string current_local_path_; ///< USB file's path on this host; empty for Moonraker files
    std::string current_filament_type_;
    std::vector<std::string> current_filament_colors_;
    std::vector<std::string> current_filament_materials_;
    helix::FileVersion current_file_version_; ///< the shown file's size and mtime
    // Offset where the G-code body ends (Moonraker metadata). Everything after
    // it is the slicer's footer, so it sizes the footer read exactly. 0 = the
    // server didn't report it; the tail read falls back to a fixed window.
    uint64_t current_gcode_end_byte_ = 0;

    // The footer read and whole-file tools scan, shared with a queued start
    // that has no file view.
    helix::FileStartFactsLoader facts_loader_{nullptr};
    // The fit check's read of what a file sends: its own loader, so it never
    // supersedes the footer read above.
    helix::FileStartFactsLoader tools_sent_loader_{nullptr};

    // Cached metadata from the async fetch (nullopt until fetch completes or when file changes)
    std::optional<FileMetadata> cached_file_metadata_;

    // === Callbacks ===
    DeleteConfirmedCallback on_delete_confirmed_;

    // Fired when the user taps the filament card. Set by PrintSelectPanel to
    // open the remap modal — the same entry point the preflight-check modal's
    // "Map Filament…" button uses. Empty on backends where the card is purely
    // informational.
    std::function<void()> on_remap_requested_;
    std::function<void()> on_plugin_setup_requested_;
    std::function<void()> on_dismissed_cb_;
    MacroAnalysisCallback on_macro_analysis_cb_;
    std::function<void()> on_print_readiness_changed_cb_;
    void notify_print_readiness_changed() const;

    // === Internal Methods ===

    /**
     * @brief Load gcode file for 3D/2D preview
     *
     * Downloads gcode via Moonraker API and loads into gcode_viewer widget.
     * Shows all layers with no ghost (progress = -1). Falls back to thumbnail
     * on failure, disabled config, or oversized files.
     */
    void load_gcode_for_preview();

    /**
     * @brief Canonical shared download path for the current file's gcode
     *
     * `<cache>/gcode_temp/preview_<hash(printer, full relative path)>.gcode` —
     * hashed on the FULL path (dir + filename), so same-name files in different
     * directories never collide, and on the connected printer, so a same-named
     * file on another one is never taken for it. The headless tools scan, the
     * detail preview, and PrintStatus share this ONE file.
     */
    [[nodiscard]] std::string canonical_gcode_path() const;

    /**
     * @brief Moonraker-relative gcode path of the shown file
     *
     * `current_path_ + "/" + current_filename_` (or bare filename at the root).
     * The tools-used cache key and every server-side file request use this
     * same expression — one helper, no forked twins.
     */
    /**
     * @brief Delete a G-code file this view downloaded; refuse anything else.
     *
     * Every reclaim in the view funnels here, so "is this ours to delete?" has
     * exactly one home (is_reclaimable_download(), gcode_temp_reclaim.h). The
     * seven call sites were each safe only while every path they held came from
     * our own cache; a same-host open can hand them Moonraker's real print file.
     */
    /**
     * @brief Absolute path of this file on local disk, or "" if unreachable.
     *
     * The USB file's own path, or Moonraker's copy when Moonraker runs on this
     * machine; either way only while the file is there at the expected size.
     * The returned path is the user's print file: it is deliberately never
     * adopted into temp_gcode_path_, and reclaim_download() refuses it too.
     */
    [[nodiscard]] std::string local_gcode_source() const;

    /**
     * @brief Kick the one-time resolve of Moonraker's gcodes root.
     *
     * Fire-and-forget by design. Nothing awaits it: server.files.roots is absent
     * on older forks and unanswered by our mock client, and a load that waited
     * for a reply that never comes would hang instead of falling back to HTTP.
     * Until it lands, local_gcode_source() simply answers "".
     */
    void resolve_local_gcodes_root();

    void reclaim_download(const std::string& path);

    /**
     * @brief Invoke @p cb (main thread) once the current file's gcode is on disk
     *
     * Single shared download: the in-flight transfer is joined (waiters) before
     * the disk probe — the mid-write file must not be mistaken for a complete
     * copy. A disk hit fires cb synchronously; otherwise the first caller
     * starts ONE transfer and concurrent callers are fanned out when it
     * resolves (main thread). ok=false on download error / no API / no cache
     * dir.
     */
    void ensure_gcode_downloaded(std::function<void(bool ok, const std::string& path)> cb);

    /**
     * @brief Point the viewer at @p path and start loading it
     *
     * Installs the (single) load callback and kicks off the parse. The
     * callback body — progress reset, preview colors, color extraction,
     * preflight readiness, reveal — was identical in the former cached-file
     * and post-download paths; it lives here once now.
     */
    /// @p layer_index_sidecar: the plugin's layer index for the file, or empty.
    void begin_viewer_load(const std::string& path, std::string layer_index_sidecar = {});
    /// Clear every viewer callback that carries `this`.
    void disarm_viewer_callbacks();

    /**
     * @brief Apply a finished headless tools-scan result (main thread).
     *
     * Stores the result, renders the color swatches (2D-only platforms),
     * recomputes pre-flight, restricts the mapping card and releases any
     * deferred preflight-ready attempt. The loader has already cached a set
     * it read from the file.
     */
    void apply_scan_result(std::set<int> tools);

    /// Apply whatever a footer read managed to answer. Without
    /// @p tools_answered the used-tool set is settled elsewhere (cache hit) or
    /// still unknown, and only the palette and grams are taken.
    void apply_footer_summary(const helix::gcode::GcodeFooterSummary& summary, bool tools_answered);

    /**
     * @brief Show or hide the gcode viewer
     *
     * Sets detail_gcode_viewer_mode_ subject to control XML visibility bindings.
     * @param show true to show viewer, false to revert to thumbnail
     */
    void show_gcode_viewer(bool show);

    // Resolve the used tools' colors via the shared FilamentMapper color engine
    // (effective_tool_colors) and push them to the viewer. The sliced/actual
    // toggle selects the mappings fed in: effective_mappings() for actual (loaded,
    // lane-matched) vs default/unmapped for sliced (the file's own palette).
    void apply_preview_colors();

    void on_ams_state_changed();                // AMS slots_version observer handler
    void refresh_preview_colors_and_mismatch(); // shared by card-edit + AMS observer

    /**
     * @brief Extract filament colors from parsed gcode when metadata lacks them
     *
     * Called after gcode viewer finishes loading. If current_filament_colors_ is empty,
     * extracts tool_color_palette from the parsed file and updates the mapping card.
     * Fixes Snapmaker (and other printers whose Moonraker doesn't return filament_colors).
     */
    void try_extract_gcode_colors(lv_obj_t* viewer);

    /**
     * @brief Fire and clear any pending run_when_loaded() callback.
     *
     * Invoked from the gcode load callback after try_extract_gcode_colors()
     * has refreshed preflight_result_. Moves the callback out and clears the
     * member before invoking it, so it runs exactly once and a re-entrant
     * run_when_loaded() during the callback registers cleanly for next time.
     */
    void fire_on_loaded();

    /// Whether start_file_reads() loads the preview, or keeps the one the
    /// viewer already holds for this file.
    enum class PreviewRead { Load, Keep };

    /// Every read the shown file needs: its operations scan, fit record, tools
    /// scan, prep time and preview. on_activate() runs them, and show() does for
    /// a view already open.
    void start_file_reads(PreviewRead preview = PreviewRead::Load);

    /**
     * @brief Start the headless tools_used scan for the current file.
     *
     * Runs through FileStartFactsLoader::scan(), the read a queued start with
     * no file view uses too: the footer read first (a small suffix range that
     * usually answers outright), and only when that cannot answer the whole-file
     * Tn scan, which shares the ONE canonical download with the viewer preview
     * (ensure_gcode_downloaded). The answers land on the main thread in
     * apply_footer_summary() and apply_scan_result(), which set
     * headless_tools_used_ + headless_scan_done_ and run recompute_preflight() +
     * fire_on_preflight_ready(). Runs on ALL platforms; it is the readiness
     * signal the gate uses on 2D-only (where the viewer never parses).
     * Degrades gracefully: a download/scan failure still marks the scan done
     * (with an empty set) so the print can proceed.
     */
    void kick_off_headless_tools_scan();

    /**
     * @brief Mark readiness arrived and fire/clear any pending preflight-ready cb.
     *
     * Invoked from the viewer load callback, the headless scan completion, or the
     * safety timeout. Cancels the timeout timer and runs the deferred attempt
     * exactly once.
     */
    void fire_on_preflight_ready();

    /**
     * @brief Publish is_preflight_ready() onto the detail_mapping_ready subject.
     *
     * Called from every site that flips readiness (show() reset + cache seed,
     * scan finish, viewer load callback, on_deactivate). The XML skeleton
     * bindings inside the filament card ride this subject — it must always
     * equal is_preflight_ready() ? 1 : 0.
     */
    void publish_mapping_ready();

    /// Record that the palette question has an answer (including "nothing
    /// knows"). Idempotent; see palette_settled_.
    void mark_palette_settled();

    /**
     * @brief Tools the print will use, sourced from whichever scan is available.
     *
     * Prefers the visual viewer's parsed tools_used_indices (full platforms);
     * falls back to the headless scan result (2D-only). Empty if neither is
     * available yet.
     */
    [[nodiscard]] std::set<int> tools_used_effective() const;

    /**
     * @brief Populate the dynamic per-printer option-toggle rows.
     *
     * Reads the active printer's `PrePrintOptionSet` from PrinterState and
     * regenerates the rows inside `pre_print_options_container_`. Idempotent
     * — safe to call repeatedly; only rebuilds when the printer type changes.
     * Wires the resulting state subjects through to the prep manager via
     * `set_option_state_provider()`, and binds a single value-changed
     * callback that updates the prep-time estimate.
     */
    void populate_option_rows();

    /// Refresh the more-below subject and the portrait fit on the next
    /// main-loop tick, when the layout pass that triggered the refresh has
    /// settled. Entry point for the scroll area's scroll/size/layout events
    /// and the content container's layout event.
    void defer_detail_fit();

    /// Publish detail_options_more_below_ from the scroll area's current
    /// overflow state (lv_obj_get_scroll_bottom > 0).
    void update_options_more_below();

    /// Measured portrait layout: size the preview card so the scroll area's
    /// visible bottom edge cuts a tile row through its middle half
    /// (decide_detail_portrait_preview). Landscape drops any measured height
    /// and lets the card's flex_grow govern.
    void fit_portrait_preview();

    /**
     * @brief Static callback for delete confirmation
     */
    static void on_confirm_delete_static(lv_event_t* e);

    /**
     * @brief Static callback for cancel delete
     */
    static void on_cancel_delete_static(lv_event_t* e);

    /**
     * @brief Publish the filament card's visibility and its tap affordance.
     *
     * The single writer of `filament_mapping_visible_` and
     * `color_card_remappable_`. Both come from one call to the card's cached
     * `should_show()`, so the card, the chevron that advertises its tap and the
     * clickable flag that answers one can never describe different states — the
     * disagreement that let a hidden card still draw chips through a second
     * surface. Callers that changed anything the card decides on (a palette
     * backfill, a fresh used-tool set) must run `update()` BEFORE this.
     */
    void publish_card_visibility();
    /// Why a job rewrite cannot run right now, or None.
    [[nodiscard]] helix::GcodeRewriteBlock rewrite_block() const;
    void publish_rewrite_availability();

    /**
     * @brief Render the authoritative chip state for a known used-tool set.
     *
     * The single implementation of the "we now know which tools this file
     * really uses" render, shared by the three sites that learn that set:
     * show()'s tools-used cache seed, the viewer parse
     * (try_extract_gcode_colors) and the headless scan (apply_scan_result).
     * Re-publishes the card's visibility now that the precise set is known
     * (never the slicer palette size, which over-counts), re-runs the
     * pre-flight gate, and restricts the card to @p tools_used.
     *
     * @param tools_used              The precise tool indices the file uses,
     *                                normally tools_used_effective().
     * @param refresh_card_from_palette Also rebuild the mapping card's display
     *                                state from the full palette. Only the
     *                                headless path needs this — see
     *                                apply_scan_result().
     */
    void render_authoritative_chips(const std::set<int>& tools_used,
                                    bool refresh_card_from_palette = false);
};

} // namespace helix::ui
