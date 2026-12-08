// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_filament_mapping_modal.h"
#include "ui_panel_base.h"
#include "ui_plugin_install_modal.h"
#include "ui_print_select_card_view.h"
#include "ui_print_select_detail_view.h"
#include "ui_print_select_file_provider.h"
#include "ui_print_select_file_sorter.h"
#include "ui_print_select_list_view.h"
#include "ui_print_select_path_navigator.h"
#include "ui_print_select_usb_source.h"
#include "ui_print_start_controller.h"
#include "ui_widget_ref.h"

#include "ams_backend.h"
#include "app_constants.h"
#include "async_lifetime_guard.h"
#include "connection_state.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "core/text_io.h"
#include "core/timer_guard.h"
#include "gcode_ops_detector.h"
#include "helix_plugin_installer.h"
#include "helix_shared_callback.h"
#include "in_flight_guard.h"
#include "moonraker_error.h"
#include "plugin_self_heal.h"
#include "print_file_data.h"
#include "print_history_manager.h"
#include "print_select_button_view.h"
#include "queued_job_options.h"
#include "subject_managed_panel.h"
#include "three_mf_reader.h"
#include "usb_backend.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

/**
 * @file ui_panel_print_select.h
 * @brief Print file selection panel (class-based)
 *
 * Provides a file browser for G-code files with:
 * - Card view (grid of thumbnails) and list view (sortable table)
 * - View toggle button to switch between modes
 * - Sortable columns: filename, size, modified date, print time
 * - Detail overlay with file metadata and action buttons
 * - Delete confirmation dialog
 * - IMoonrakerAPI integration for file listing, deletion, and print start
 *
 * ## Reactive Subjects (6):
 * - selected_filename - Currently selected file name
 * - selected_thumbnail - Thumbnail path for detail view
 * - selected_print_time - Formatted print time string
 * - selected_filament_weight - Formatted filament weight string
 * - detail_view_visible - Controls detail overlay visibility
 * - print_select_view_mode - View mode (0=CARD, 1=LIST) - XML bindings control visibility
 *
 * ## Migration Notes:
 * This is the largest panel in the codebase (1167 lines). Key patterns:
 * - Static PrintFileData allocations in attach_*_click_handler() are now managed
 *   by storing data in the file_list_ and passing indices via user_data
 * - All lambdas converted to static trampolines with this pointer
 * - Resize callback uses static trampoline pattern
 *
 * @see PanelBase for base class documentation
 * @see docs/PANEL_MIGRATION.md for migration procedure
 */

/**
 * @brief View mode for print select panel
 */
enum class PrintSelectViewMode {
    CARD = 0, ///< Card grid view (default)
    LIST = 1  ///< List view with columns
};

/**
 * @brief Sort column for list view
 */
enum class PrintSelectSortColumn { FILENAME, SIZE, MODIFIED, PRINT_TIME, FILAMENT };

/**
 * @brief Sort direction
 */
enum class PrintSelectSortDirection { ASCENDING, DESCENDING };

// FileSource enum is defined in ui_print_select_usb_source.h

// FileHistoryStatus and PrintFileData are now in print_file_data.h

/**
 * @brief Card layout dimensions calculated from container size
 */
struct CardDimensions {
    int num_columns;
    int num_rows;
    int card_width;
    int card_height;
};

// Card width bounds, and the width a card wants to be. CARD_TARGET_WIDTH mirrors
// card_base_width in print_file_card.xml — the size the component was drawn around.
inline constexpr int kCardWidthMin = 130;
inline constexpr int kCardWidthMax = 230;
inline constexpr int kCardWidthTarget = 170;

/**
 * @brief Choose how many card columns fit across a container.
 *
 * Considers every column count whose resulting card width is within
 * [kCardWidthMin, kCardWidthMax] and keeps the one landing nearest
 * kCardWidthTarget. Ties keep the wider card (the lower column count wins).
 *
 * The previous rule walked column counts downward and took the first that fit,
 * which always maximized columns and therefore always produced the narrowest
 * legal card: an 800x480 screen (704px of content) got 5 cards of 132px when 4
 * of 167px is what print_file_card.xml is designed for.
 *
 * Pure function so the rule can be tested without building a panel.
 *
 * @param container_width Content width available for cards, in pixels
 * @param card_gap        Gap between columns, in pixels
 * @param ui_scale        The UI scale (DisplayMetrics::active_scale()): the card
 *                        bounds grow with it, as the card's contents do
 * @return Column count, or 0 when no count yields a card within the bounds
 */
namespace helix {
int choose_card_columns(int container_width, int card_gap, double ui_scale = 1.0);
} // namespace helix

/**
 * @brief Card width for a given column count, matching choose_card_columns().
 */
inline int card_width_for_columns(int container_width, int card_gap, int columns) {
    if (columns <= 0) {
        return 0;
    }
    return (container_width - (columns - 1) * card_gap) / columns;
}

/**
 * @brief Decide whether a failed directory refresh should fall back to root.
 *
 * If the current directory no longer exists on the server, retrying it refreshes
 * nothing and the panel wedges (it re-requested a phantom doubled path every few
 * seconds in debug bundle TJVQDCZ6). When Moonraker reports the directory as
 * missing, drop back to root instead. Only reset when NOT already at root: if
 * root itself ever errors, resetting again would loop.
 *
 * Moonraker's file_manager raises "Directory does not exist (...)" (HTTP 400);
 * the message is server-side English and not localized, so a case-insensitive
 * substring match is safe. Extracted as a pure function so it can be tested
 * without the full PrintSelectPanel/LVGL fixture.
 */
inline bool dir_error_should_reset_to_root(const std::string& error_message, bool at_root) {
    if (at_root) {
        return false; // nowhere to fall back to; avoid an infinite reset loop
    }
    std::string lower = error_message;
    lower = helix::text_io::to_lower(lower);
    return lower.find("does not exist") != std::string::npos;
}

/**
 * @brief Decide whether a connection-state notification should re-list the files.
 *
 * A reconnect re-lists, since files may have been uploaded while the socket was
 * down (#577). The observer's first notification is not a reconnect: it fires on
 * registration and reports the state the panel was built in, and the panel's
 * first activation lists anyway. A forced refresh there supersedes that request,
 * so the first fill waits for a second listing.
 *
 * @param previous The state of the previous notification, or -1 for the first.
 * @param state The state now (a ConnectionState value).
 */
namespace helix {
inline bool connection_change_should_refresh(int previous, int state) {
    const int connected = static_cast<int>(ConnectionState::CONNECTED);
    return state == connected && previous != -1 && previous != connected;
}
} // namespace helix

/**
 * @brief Value to publish to a thumbnail POINTER subject (lv_image_bind_src).
 *
 * Returns @p buffer only when it holds a real (non-empty) thumbnail path;
 * otherwise nullptr. Never publishes an empty buffer: LVGL's
 * lv_image_src_get_type classifies a buffer whose first byte is < 0x20 (e.g. an
 * empty string) as LV_IMAGE_SRC_VARIABLE, then fails to decode it — logging
 * "lv_image_set_src: failed to get image info" (and previously crashing). Both
 * the subject init and set_selected_file() route through this so the
 * no-thumbnail sentinel is always nullptr (prestonbrown/helixscreen#990).
 *
 * Extracted as a pure function so it can be tested without the full
 * PrintSelectPanel/LVGL fixture.
 */
inline char* thumbnail_subject_value(char* buffer) {
    return (buffer && buffer[0] != '\0') ? buffer : nullptr;
}

struct PrintSelectPanelTestAccess; // test-only friend (tests/test_helpers/)

/**
 * @brief Print file selection panel with card/list views
 *
 * Displays G-code files from Moonraker with two view modes:
 * - Card view: Grid of file cards with thumbnails
 * - List view: Sortable table with file metadata
 *
 * Selected files show a detail overlay with print/delete options.
 */
class PrintSelectPanel : public PanelBase {
  public:
    /// What on screen a plugin action waits behind (helix::decide_plugin_turn()).
    static helix::PluginScreenState plugin_screen_state();

    /**
     * @brief Construct PrintSelectPanel with injected dependencies
     *
     * @param printer_state Reference to helix::PrinterState for mock detection
     * @param api Pointer to IMoonrakerAPI for file operations
     */
    PrintSelectPanel(helix::PrinterState& printer_state, helix::IMoonrakerAPI* api);

    /**
     * @brief Destructor - cleanup observers
     *
     * @note Does NOT call LVGL functions (static destruction order safety).
     *       Widget tree is cleaned up by LVGL.
     */
    ~PrintSelectPanel() override;

    /// The Filament Mapping dialog's warning for a file's start line, or empty.
    /// @param start The line scanned from the file being remapped, or nullptr.
    [[nodiscard]] static std::string
    start_macro_remap_note(helix::AmsBackend::RemapStrategy strategy,
                           const helix::gcode::PrintStartCallInfo* start);

    //
    // === PanelBase Implementation ===
    //

    /**
     * @brief Initialize 15 reactive subjects for file selection state
     */
    void init_subjects() override;

    /**
     * @brief Deinitialize all subjects (call before destruction)
     *
     * Follows [L041] pattern for safe subject cleanup.
     */
    void deinit_subjects();

    /**
     * @brief Setup the print select panel
     *
     * Wires up view toggle, sort headers, creates detail view overlay,
     * registers resize callback, and initiates file loading.
     *
     * @param panel Root panel object from lv_xml_create()
     * @param parent_screen Parent screen for overlay positioning
     */
    void setup(lv_obj_t* panel, lv_obj_t* parent_screen) override;

    const char* get_name() const override {
        return "Print Select Panel";
    }

    /// The file card grid reflows into more columns.
    [[nodiscard]] bool uses_full_content_width() const override {
        return true;
    }
    const char* get_xml_component_name() const override {
        return "print_select_panel";
    }

    /// Re-render the held file list into the views a rebuild recreated.
    void repopulate() override;

    /**
     * @brief Called when panel becomes visible
     *
     * Triggers lazy file refresh if file list is empty and API is connected.
     * This handles the case where set_api() was called before WebSocket connection.
     */
    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;

    //
    // === Public API ===
    //

    /**
     * @brief Toggle between card and list view
     */
    void toggle_view();

    /// The thumbnail key (the path its listing gave) of each listed printer file that has one,
    /// in list order; empty while the list shows a USB stick.
    [[nodiscard]] std::vector<std::string> printer_thumbnail_keys() const;

    /**
     * @brief Handle Printer source button click
     *
     * Switches to Printer (Moonraker) file source and refreshes file list.
     * Called from XML event_cb handler.
     */
    void on_source_printer_clicked();

    /**
     * @brief Handle USB source button click
     *
     * Switches to USB file source and refreshes file list.
     * Called from XML event_cb handler.
     */
    void on_source_usb_clicked();

    /**
     * @brief Sort files by specified column
     *
     * Toggles direction if same column, otherwise sorts ascending.
     *
     * @param column Column to sort by
     */
    void sort_by(PrintSelectSortColumn column);

    /**
     * @brief Refresh file list from Moonraker
     *
     * Fetches files from current directory, updates both views.
     * Metadata (print time, filament) is fetched asynchronously.
     * @param force If true, ignore the in-flight guard (use after reconnect
     *              when the previous RPC was likely lost with the old socket)
     */
    void refresh_files(bool force = false);

    /**
     * @brief Fetch metadata for a range of files (lazy loading)
     *
     * Only fetches metadata for files that haven't been fetched yet.
     * Called initially for visible items, then on scroll for newly visible items.
     *
     * @param start Start index (inclusive)
     * @param end End index (exclusive)
     */
    void fetch_metadata_range(size_t start, size_t end);

    /**
     * @brief Process metadata result and update file list
     *
     * Extracted from fetch_metadata_range to allow reuse from metascan fallback.
     * Handles thumbnail fetching, UI updates, and detail view synchronization.
     *
     * @param i Index in file_list_
     * @param filename Filename for validation
     * @param metadata Metadata to process
     */
    void process_metadata_result(size_t i, const std::string& filename,
                                 const FileMetadata& metadata);

    /**
     * @brief Handles a metadata request the connection took down with it
     *
     * A lost connection says nothing about the file, so instead of falling back
     * to a metascan and gcode extraction, file @p i is marked unfetched and the
     * refresh after reconnecting asks again.
     *
     * @return true when @p error was a connection loss and has been handled
     */
    bool refetch_after_connection_loss(size_t i, const std::string& filename,
                                       const MoonrakerError& error);

    // === Sliced .3mf archives (ui_print_select_archive.cpp) ===

    /**
     * @brief Reads file @p i's .3mf archive: its plates, their time and
     *        filament, and their renders.
     *
     * @p extract: the printer has no metadata for the file, so the archive's
     * summary stands in for it and Print extracts the plate shown. Without it
     * the printer reads the .3mf itself and only its render comes from here.
     */
    void load_archive(size_t i, const std::string& filename, bool extract);

    /// Fetches the render of file @p i's shown plate as its card thumbnail.
    void fetch_archive_thumbnail(size_t i);

    /// Shows the plate @p step places before (-1) or after (+1) the selected
    /// file's current one, in the detail view and its card.
    void step_archive_plate(int step);

    /// Shows plate @p plate_index of file @p i's archive: its filaments for the
    /// mapping card and the start, its render, and its stats in the detail view.
    void show_archive_plate(size_t i, int plate_index);

    /**
     * @brief Gives @p file the palette of its shown plate, read from its archive.
     *
     * For a .3mf whose palette must be the archive's: one the printer has no
     * metadata for, or one it starts by plate number. A printer of the second
     * kind may list a plate's filaments in order with their ids dropped
     * (Z-Mod's Moonraker does), where the plate's G-code numbers its tools by
     * those ids. False, leaving @p file as it was, for any other file or a
     * plate with no slice summary.
     */
    static bool take_archive_palette(PrintFileData& file);

    /// Hands the detail view the tools @p file's shown plate uses, for a file
    /// whose palette is its archive's (take_archive_palette()).
    void show_archive_tools_in_detail(const PrintFileData& file);

    /// Makes @p file's palette the selection's and hands it, with the tools its
    /// shown plate uses, to the detail view. For the selected file only.
    void show_archive_palette_in_detail(const PrintFileData& file);

    /// Publishes the selected file's plate stepper: its plate count and label.
    void update_plate_stepper();

    /// The plates of @p file's archive its stepper offers (print_3mf::offered_plates()).
    static std::vector<int> offered_plates(const PrintFileData& file);

    /// What decides @p file's route (print_3mf::classify()) for @p purpose:
    /// what the printer reads of it, the plate shown, that plate's converted
    /// output, and whether this transport can extract.
    helix::print_3mf::RouteInputs archive_route_inputs(const PrintFileData& file,
                                                       helix::print_3mf::Purpose purpose) const;

    /// Tells the preparation manager what prints for the selected .3mf (its
    /// shown plate, or the printer's conversion of it), for the pre-print scan.
    void sync_archive_scan_source();

    /// The detail view's time, weight and material for the plate shown, where
    /// the list card carries a several-plate archive's totals.
    void apply_plate_stats_to_detail();

    /// Fills the stats file @p i's printer metadata left out (time, weight,
    /// materials, colors) from its archive, for a .3mf the printer reads itself.
    void fill_missing_from_archive(size_t i);

    /// Shows @p file's thumbnail and stats in the detail view (the selected file).
    void show_file_in_detail(const PrintFileData& file);

    /// Tells the preparation manager whether the selected file prints as an
    /// extracted .3mf plate, and which. False, with a toast, when it cannot
    /// print here at all.
    bool prepare_archive_start();

    /// What Add to Queue queues for the selected file: itself, the printer's
    /// conversion of a .3mf's shown plate, or nothing (with a toast) for a
    /// .3mf that has to be extracted first, which the queue cannot do.
    std::optional<std::string> queueable_path();

    /**
     * @brief Navigate into a subdirectory
     *
     * @param dirname Directory name to navigate into
     */
    void navigate_to_directory(const std::string& dirname);

    /**
     * @brief Navigate up to parent directory
     *
     * Does nothing if already at root gcodes directory.
     */
    void navigate_up();

    /**
     * @brief Check if currently at root directory
     *
     * @return true if at root gcodes directory
     */
    bool is_at_root() const {
        return current_path_.empty();
    }

    /**
     * @brief Get current directory path
     *
     * @return Current path relative to gcodes root (empty = root)
     */
    const std::string& get_current_path() const {
        return current_path_;
    }

    /**
     * @brief Set IMoonrakerAPI and trigger file refresh
     *
     * Overrides base class to automatically refresh file list when API becomes available.
     *
     * @param api Pointer to IMoonrakerAPI (may be nullptr to disconnect)
     */
    void set_api(helix::IMoonrakerAPI* api);

    /**
     * @brief Set selected file data and update subjects
     *
     * @param filename File name
     * @param thumbnail_src Pre-scaled thumbnail path for cards (.bin), which the
     *        detail view shows too
     * @param print_time Formatted print time
     * @param filament_weight Formatted filament weight
     * @param layer_count Total layer count, 0 if unknown
     * @param print_height Formatted print height (or "--" if unknown)
     * @param layer_height_mm Layer height in mm, 0 if unknown
     * @param filament_type Filament type/name (e.g., "ABS" or "PolyMaker PolyLite ABS")
     */
    void set_selected_file(const char* filename, const char* thumbnail_src, const char* print_time,
                           const char* filament_weight, uint32_t layer_count,
                           const char* print_height, double layer_height_mm = 0.0,
                           const char* filament_type = "");

    /**
     * @brief Show detail view overlay for selected file
     */
    void show_detail_view();

    /// Forward the "Show sliced colors" toggle to the detail view.
    void forward_sliced_colors_toggle(bool checked);

    /// Open or close exclude mode in the detail view.
    void toggle_detail_exclude_mode();

    /**
     * @brief Programmatically select a file by name and show detail view
     *
     * Searches for the file in the current file list and opens its detail view.
     * Used by --select-file CLI flag for testing the detail view.
     *
     * @param filename File name to select (matches against filename field)
     * @return true if file was found and selected, false otherwise
     */
    bool select_file_by_name(const std::string& filename, int archive_plate = 0);

    /**
     * @brief Set a pending file selection (for --select-file flag)
     *
     * The file will be auto-selected when the file list is populated.
     * Used because files are loaded asynchronously.
     *
     * @param filename File name to select when list is loaded
     */
    void set_pending_file_selection(const std::string& filename);

    /**
     * @brief Set sort to "recently modified" (MODIFIED descending)
     *
     * Unlike sort_by(), this doesn't toggle — it forces MODIFIED descending.
     * Used by the home panel Library "Recent" action.
     */
    void set_sort_recent();

    /**
     * @brief Request navigation back to home when the detail view closes.
     *
     * Used by "Print Last" to skip the file browser on back navigation.
     * Consumed on next on_activate() after the detail overlay closes.
     */
    void set_return_to_home_on_close();

    /**
     * @brief Hide detail view overlay
     */
    void hide_detail_view();

    /**
     * @brief The back-out rule for a pending queued start: an untapped start
     * for exactly the shown file is discarded with the closing view.
     *
     * Shared by hide_detail_view() and the detail view's on_dismissed
     * callback, fired from PrintSelectDetailView::on_deactivating() when
     * ESC / go_back() pops the overlay without this panel's hide function.
     */
    void discard_pending_queued_start_on_back_out();

    /**
     * @brief Access the print start controller (owned by this panel).
     *
     * Exposed so the print status panel's reprint path can route through the
     * controller's initiate_reprint() — sharing the Snapmaker U1 native
     * pre-print send instead of bypassing it.
     */
    [[nodiscard]] helix::ui::PrintStartController* get_print_start_controller() const {
        return print_controller_.get();
    }

    /**
     * @brief Show delete confirmation dialog
     */
    void show_delete_confirmation();

    /// Explain the filament card's remap state. Reached from the card's help
    /// icon, whose XML event_cb routes here so the icon keeps working while the
    /// card itself is disabled.
    void show_remap_help();
    /// The detail view's more button: plugin actions for the file shown.
    void show_plugin_actions();

    /**
     * @brief Set reference to print status panel
     *
     * Required for navigating to print status after starting a print.
     *
     * @param panel Print status panel widget
     */
    void set_print_status_panel(lv_obj_t* panel);

    /**
     * @brief Set UsbManager for USB file access
     *
     * @param manager Pointer to UsbManager (may be nullptr)
     */
    void set_usb_manager(UsbManager* manager);

    /**
     * @brief Handle USB drive inserted event
     *
     * Called when a USB drive is inserted. Shows the USB tab in the source selector.
     */
    void on_usb_drive_inserted();

    /**
     * @brief Handle USB drive removal event
     *
     * Called when a USB drive is removed. Hides the USB tab in the source selector.
     * If currently viewing USB source, switches to Printer source and clears file list.
     */
    void on_usb_drive_removed();

    /**
     * @brief Start print of currently selected file.
     *
     * @param force If false (default) and the detail view reports an empty-
     *              filament-slot warning for any tool required by this file,
     *              shows a confirmation modal first. The modal's confirm
     *              callback re-enters with force=true to bypass the check.
     */
    void start_print(bool force = false);

    /// Moonraker directory (under the gcodes root) that USB files are copied
    /// into before they print. Not "usb": that name is the stick symlink some
    /// images create, which check_moonraker_usb_symlink() looks for.
    static constexpr const char* kUsbCopyDir = "usb_prints";

    /// A USB copy whose transfer reports no progress for this long is abandoned.
    static constexpr uint32_t kUsbCopyStallMs = helix::app_constants::transfer::STALL_MS;

    /**
     * @brief Queue the selected file instead of starting it.
     *
     * The print button's queue-mode action: post_job the original filename,
     * store the detail view's current option row states against the new
     * job_id, and toast the queue position. Does not touch
     * PrintStartController — the job starts through the normal pipeline when
     * its turn comes.
     */
    void add_to_queue();

    /**
     * @brief Start a queued job through this panel's detail view.
     *
     * The job queue's single entry point (the job queue modal's row tap, the
     * completion screen's "Start next"): guards on can_start_new_print()
     * (warn and leave the job queued when the printer is busy), reads the
     * job's saved option states from the store, and opens the file's detail
     * view seeded with them — the same pipeline a manual Print tap uses, so
     * every start-time check (filament, preflight, printer-stopping commands)
     * runs as usual. The queue entry and its stored options are deleted only
     * from the print-start success callback, never here: a missing file, a
     * back-out or a failed start leaves the job queued.
     *
     * @param job The queue entry to start (job_id + queued filename)
     */
    void start_queued_job(const helix::JobQueueEntry& job);

    /**
     * @brief The app's one PrintPreparationManager.
     *
     * Owned by this panel's detail-view model, which exists from setup() so
     * the PRINT_START analysis runs on connect. A start with no file view
     * (the home tile's QueuedJobStarter) drives this same instance, so there
     * is one analysis per connect and one owner of the skip-pending handler.
     */
    [[nodiscard]] helix::ui::PrintPreparationManager* print_preparation_manager();

    /**
     * @brief Show the enriched pre-flight filament check modal.
     *
     * Replaces the simple confirmation dialog. Renders a per-tool breakdown of
     * intended vs seated filament and offers Map Filament… / Cancel / Print Anyway.
     * Print Anyway re-enters start_print(true); Map Filament… routes by backend
     * strategy via on_preflight_remap().
     */
    void show_preflight_modal(const helix::PreflightResult& pf);

    /**
     * @brief Route a Map Filament… request to the single unified remap UI.
     *
     * Thin wrapper around open_remap_modal(). The per-backend difference lives
     * at the apply layer (apply_remap) and at print-start (already strategy-
     * dispatched), never at the opener.
     */
    void on_preflight_remap();

    /**
     * @brief Delete currently selected file
     */
    void delete_file();

    /**
     * @brief Hide delete confirmation dialog
     */
    void hide_delete_confirmation();

  private:
    friend struct PrintSelectPanelTestAccess;

    // Single unified remap entry point. Builds the picker UNIFORMLY for every
    // backend (tool_info from preflight checks, slots from AmsState) and shows
    // the one shared remap_modal_. Called by on_preflight_remap(), the detail
    // card tap (any non-None backend), and the embedded mapping card tap.
    void open_remap_modal();
    // Strategy-dispatched APPLY for the chosen mappings. The ONLY per-backend
    // branch: GcodeRewrite rewrites + prints; Native / PrePrintSend push to
    // the shared card store (backend-specific send happens at print-start).
    void apply_remap(const std::vector<helix::ToolMapping>& updated);

    //
    // === Constants ===
    //

    // Card layout constants (used by calculate_card_dimensions).
    // Width bounds live at namespace scope as CARD_WIDTH_* so choose_card_columns()
    // can share them; these aliases keep the existing call sites reading the same.
    static constexpr int kCardMinWidth = kCardWidthMin;
    static constexpr int kCardMaxWidth = kCardWidthMax;
    static constexpr int kCardDefaultHeight = 245;
    static constexpr int kRowCount3MinHeight = 520;
    static constexpr const char* kFolderUpIcon = "A:assets/images/folder-up.png";

    //
    // === Widget References ===
    //

    helix::ui::WidgetRef card_view_container_;
    /// Card container content size the current cards were sized for.
    int32_t sized_for_w_ = -1;
    int32_t sized_for_h_ = -1;
    /// A deferred re-populate for a card container resize is queued.
    bool card_resize_pending_ = false;
    lv_obj_t* list_view_container_ = nullptr;
    helix::ui::WidgetRef list_rows_container_;
    lv_obj_t* view_toggle_btn_ = nullptr;
    lv_obj_t* view_toggle_icon_ = nullptr;
    lv_obj_t* print_status_panel_widget_ = nullptr;

    //
    // === Subject Buffers ===
    //

    SubjectManager subjects_; ///< RAII manager for automatic subject cleanup

    helix::Subject selected_filename_subject_{}; ///< Raw filename (for API/lookups)
    char selected_filename_buffer_[128];

    helix::Subject selected_display_filename_subject_{}; ///< Display name (no .gcode extension)
    char selected_display_filename_buffer_[128];

    helix::Subject selected_thumbnail_subject_{};
    char selected_thumbnail_buffer_[256];

    helix::Subject selected_detail_thumbnail_subject_{}; ///< Full-res PNG for detail view
    char selected_detail_thumbnail_buffer_[256];
    /// 1 when the detail view has an image to show, 0 for the placeholder glyph.
    helix::Subject selected_has_thumbnail_subject_{};

    helix::Subject selected_print_time_subject_{};
    char selected_print_time_buffer_[32];

    helix::Subject selected_filament_weight_subject_{};
    char selected_filament_weight_buffer_[32];

    /// Layer count and layer height as one stat (format_layer_stack())
    helix::Subject selected_layers_subject_{};
    char selected_layers_buffer_[48];

    helix::Subject selected_print_height_subject_{};
    char selected_print_height_buffer_[32];

    helix::Subject selected_filament_type_subject_{};
    char selected_filament_type_buffer_[64]; // Longer for full names like "PolyMaker PolyLite ABS"
    /// 1 while selected_filament_type names a material; follows it through
    /// material_known_observer_ whoever writes it.
    helix::Subject selected_material_known_subject_{};

    /// Sliced plates of the selected .3mf (the plate stepper shows from 2), the
    /// shown plate's name or number, and where it sits among them ("1/2", empty
    /// with one plate).
    helix::Subject selected_plate_count_subject_{};
    helix::Subject selected_plate_text_subject_{};
    char selected_plate_text_buffer_[64];
    helix::Subject selected_plate_position_subject_{};
    char selected_plate_position_buffer_[16];

    helix::Subject detail_view_visible_subject_{};

    /// View mode subject: 0 = CARD, 1 = LIST (XML bindings control visibility)
    helix::Subject view_mode_subject_{};

    /// 1 = the current directory lists no files: the empty state replaces both views
    helix::Subject files_empty_subject_{};

    /// 1 = the "Recently Printed" banner is up (entered through Library > Recent)
    helix::Subject context_banner_shown_subject_{};

    /// Can start print subject: 1 = can print, 0 = print in progress (disables button via XML
    /// binding)
    helix::Subject can_print_subject_{};

    /// Button mode subject: 0 = Print, 1 = Queue (label + card visibility)
    helix::Subject button_mode_subject_{};

    /// Button label text ("Print" / "Add to Queue")
    helix::Subject button_label_subject_{};
    char button_label_buffer_[32];

    /// Button icon name ("print" / "progress_clock"), bound to the button's
    /// icon slot the same way the label subject binds to its text
    helix::Subject button_icon_subject_{};
    char button_icon_buffer_[32];

    /// Why the print button is disabled, shown beside it. Empty when it is not.
    helix::Subject blocked_reason_subject_{};
    char blocked_reason_buffer_[96];

    //
    // === Panel State ===
    //

    std::vector<PrintFileData> file_list_;
    std::string current_path_;           ///< Current directory path (empty = root gcodes dir)
    std::string last_populated_path_;    ///< Track path for scroll preservation on refresh
    std::string selected_filament_type_; ///< Filament type of selected file (for dropdown default)
    std::vector<std::string> selected_filament_colors_; ///< Tool colors of selected file
    std::vector<std::string>
        selected_filament_materials_;     ///< Per-tool material types of selected file
    size_t selected_file_size_bytes_ = 0; ///< File size of selected file (for safety checks)
    std::string selected_local_path_; ///< USB file's path on this host; empty for Moonraker files
    time_t selected_modified_timestamp_ = 0; ///< mtime of selected file (tools-used cache key)
    uint64_t selected_gcode_end_byte_ = 0;   ///< G-code body end offset (sizes the footer read)
    FileHistoryStatus selected_history_status_ =
        FileHistoryStatus::NEVER_PRINTED; ///< History status of selected file
    int selected_success_count_ = 0;      ///< Success count of selected file
    std::string
        pending_file_selection_;    ///< File to auto-select when list is populated (--select-file)
    int pending_archive_plate_ = 0; ///< The plate that selection opens on, for an archive

    /// A queued job being walked through the detail view toward a start.
    /// Lives from start_queued_job() until one of:
    ///   - print-start confirmed  -> finish_pending_queued_job() removes the
    ///     queue entry and the stored options, then clears this;
    ///   - the user backs out / opens a different file -> cleared, job stays
    ///     queued for its own row tap;
    ///   - a failed start -> kept, so a later confirmed retry still removes
    ///     the job that was finally started.
    struct PendingQueuedStart {
        std::string job_id;
        std::string filename;                 ///< gcodes-relative, as queued
        helix::queue::QueuedJobOptions saved; ///< options read from the store (empty is valid)
        bool saved_loaded = false;            ///< the options read has answered
        bool start_attempted = false;         ///< a Print tap for THIS file is in flight
        bool listing_arrived = false;         ///< a file listing answered after the request
    };
    std::optional<PendingQueuedStart> pending_queued_start_;

    /// Queue-entry removal + stored-options delete, from the print-start
    /// success callback only.
    void finish_pending_queued_job();

    /// Open the pending queued job's file, or toast "file not found" once the
    /// post-request listing has answered and the file is provably absent.
    /// The options read and the listing answer in either order; whichever
    /// lands second is the one that can decide. No-op once a Print tap is in
    /// flight — from then the pending entry exists only to remove the job on
    /// a confirmed start, and a refresh must not re-open the file.
    void try_open_pending_queued_job();

    /// current_path_ + "/" + selected_filename_buffer_, or the bare name at
    /// the gcodes root — the shape queued filenames have.
    [[nodiscard]] std::string composed_selected_filename() const;
    bool return_to_home_on_close_ = false;
    int return_home_activation_count_ = 0;
    PrintSelectViewMode current_view_mode_ = PrintSelectViewMode::CARD;
    PrintSelectSortColumn current_sort_column_ = PrintSelectSortColumn::MODIFIED;
    PrintSelectSortDirection current_sort_direction_ = PrintSelectSortDirection::DESCENDING;
    bool panel_initialized_ = false;               ///< Guard flag for resize callback
    bool first_activation_ = true;                 ///< Skip redundant refresh on first activation
    bool file_list_loaded_ = false;                ///< A listing has been rendered at least once
    bool detail_view_built_ = false;               ///< create_detail_view() built the widget tree
    bool detail_view_open_ = false;                ///< True while detail view overlay is showing
    bool files_changed_while_detail_open_ = false; ///< True if filelist changed while detail open
    bool was_deactivated_ = false; ///< True if panel was fully deactivated (navigated away)
    /// Set in on_activate() before refresh_files(). Tells the on_files_ready merge to
    /// drop the carried-forward metadata_fetched flag for entries whose thumbnail_path
    /// is empty, giving them one retry per panel visit. Self-heals files whose metadata
    /// extraction failed transiently on Moonraker (e.g. JSON-RPC -32601 during upload).
    bool retry_missing_thumbnails_on_refresh_ = false;

    /// When the last successful listing was applied. When a navigation target
    /// turns out not to exist, the age of the listing that offered it separates
    /// a stale index (old listing) from a server listing a phantom entry (fresh).
    /// Epoch means no listing has been applied yet.
    std::chrono::steady_clock::time_point last_listing_applied_at_{};

    // Debounce timer for view refresh (prevents rebuilding views for each metadata callback)
    lv_timer_t* refresh_timer_ = nullptr;
    static constexpr uint32_t kRefreshDebounceMs = 50; ///< Debounce delay for view refresh

    // Periodic polling timer for file list (fallback when WebSocket notifications are missed)
    lv_timer_t* file_poll_timer_ = nullptr;
    static constexpr uint32_t kFilePollIntervalMs = 5000; ///< 5s polling fallback
    /// Single-flight guard for overlapping get_directory RPCs, with a 30s
    /// self-heal: if a response is silently lost the flag would otherwise wedge
    /// forever and the panel would stop refreshing. The threshold sits between
    /// worst-case slow embedded responses (K1C ~5-8s on large dirs) and the RPC
    /// layer's 60s ceiling (which normally clears the flag via the error
    /// callback; this is the panel-level safety net). See in_flight_guard.h.
    helix::InFlightGuard refresh_guard_{std::chrono::milliseconds(30000)};

    // Virtualized view modules (extracted for maintainability)
    std::unique_ptr<helix::ui::PrintSelectCardView> card_view_;
    std::unique_ptr<helix::ui::PrintSelectListView> list_view_;

    // Detail view overlay manager (handles file detail display, delete confirmation)
    std::unique_ptr<helix::ui::PrintSelectDetailView> detail_view_;

    // USB file source manager (handles Printer/USB source switching)
    std::unique_ptr<helix::ui::PrintSelectUsbSource> usb_source_;
    UsbManager* pending_usb_manager_ = nullptr;

    // File data provider (handles Moonraker file fetching and metadata)
    std::unique_ptr<helix::ui::PrintSelectFileProvider> file_provider_;

    // Reads sliced .3mf archives on the printer; set with the API.
    std::unique_ptr<helix::three_mf::ThreeMfReader> archive_reader_;
    /// Set when the listing the archive reads under way belong to goes away.
    std::shared_ptr<std::atomic<bool>> archive_cancel_ = std::make_shared<std::atomic<bool>>(false);
    void cancel_archive_reads();

    // Print start controller (handles print initiation workflow, warnings)
    std::unique_ptr<helix::ui::PrintStartController> print_controller_;

    // THE single tool-remap picker for every backend. Embedded so its lifecycle
    // follows the panel; ModalStack manages the on-screen dialog. Reused across
    // all remap invocations (AFC/CFS/Happy Hare/AD5X-IFS native, ACE gcode
    // rewrite, Snapmaker U1 native). open_remap_modal() configures it; the apply
    // strategy lives in apply_remap().
    helix::ui::FilamentMappingModal remap_modal_;

    // File sorter (handles sorting logic for file list)
    helix::ui::PrintSelectFileSorter file_sorter_;

    // Path navigator (handles directory navigation logic)
    helix::ui::PrintSelectPathNavigator path_navigator_;

    // Observers for reactive updates (ObserverGuard handles cleanup)
    ObserverGuard connection_observer_;
    ObserverGuard print_state_observer_; ///< Observes print state to enable/disable print button
    ObserverGuard
        print_in_progress_observer_; ///< Observes workflow in-progress for immediate disable
    ObserverGuard print_lifecycle_observer_; ///< Observes the lifecycle the button decision reads
    ObserverGuard helix_plugin_observer_;    ///< Observes plugin status for install prompt
    ObserverGuard language_observer_;        ///< Re-formats card metadata on a switch
    ObserverGuard material_known_observer_;  ///< Derives selected_material_known

    /// Observer for PrintHistoryManager - updates file status when history changes
    helix::HistoryChangedCallback history_observer_;

    /// Compatibility alive flag for ThumbnailLoadContext (which uses shared_ptr<atomic<bool>> API)
    std::shared_ptr<std::atomic<bool>> thumbnail_alive_ = std::make_shared<std::atomic<bool>>(true);

#if defined(HELIX_PLATFORM_ESP32)
    /// Card thumbnail fetches started and not yet completed.
    int esp_thumbnails_in_flight_ = 0;

    /// Starts one card thumbnail fetch. QueueFull and Failed started nothing.
    enum class EspThumbnailFetch { Started, QueueFull, Failed };
    EspThumbnailFetch fetch_esp_thumbnail(size_t index, const std::string& filename,
                                          const std::string& thumb_path);
    /// Buffers card thumbnails decode into while this panel is shown: reused as
    /// cards scroll, freed when it is left. Created on first need.
    std::shared_ptr<helix::ThumbnailSlotPool> esp_slots_;
    /// The last deactivate kept the thumbnails for a detail view push.
    bool esp_kept_for_detail_ = false;
    /// The HTTP lane refused a card fetch and none of ours has completed since.
    bool esp_lane_refused_ = false;
    /// Clears a refusal when no fetch of ours is in flight to free a lane slot.
    helix::ui::LvglTimerGuard esp_lane_retry_timer_;
    static constexpr uint32_t kEspLaneRetryMs = 500;

    /// The card window [first, end) the last sync saw.
    size_t esp_window_first_ = 0;
    size_t esp_window_end_ = 0;
    /// Counts syncs; a file in the window records it as when it was last shown.
    uint32_t esp_show_tick_ = 0;
    /// Applies plan_card_thumbnails() to the card window [first, end): fetches
    /// within kCardThumbnailBudget, and keeps thumbnails outside it, most
    /// recently shown first, in what the budget leaves.
    /// With @p keep_off_screen false, thumbnails outside the window are dropped
    /// and their slots freed.
    void sync_esp_thumbnails(size_t first, size_t end, bool keep_off_screen = true);
    /// Drops every card thumbnail and the slot pool, and empties the window so
    /// nothing fetches until the cards report one again.
    void release_esp_card_thumbnails();
    /// Cancels @p f's fetch, if one is queued or downloading.
    static void cancel_esp_fetch(PrintFileData& f);
    /// The selected file's card thumbnail, held while the detail view shows it.
    std::shared_ptr<helix::ui::EspPsramThumbnail> esp_detail_thumbnail_;
    /// Shows @p filename's decoded card thumbnail in the detail view, which
    /// scales it to fit; false when its card holds none.
    bool show_esp_detail_thumbnail(const char* filename);
    /// Publishes @p next as the detail image and holds it, releasing the old one.
    void publish_esp_detail_thumbnail(std::shared_ptr<helix::ui::EspPsramThumbnail> next);
    /// Frees the detail view's hold: a slot the card planner does not count.
    void release_esp_detail_thumbnail();
#endif

    /// Navigation generation counter: incremented on each directory change.
    /// Metadata callbacks capture the current value and discard results
    /// if the generation has changed (user navigated away).
    std::atomic<uint32_t> nav_generation_{0};

    // File list change notification handler name (for unregistering)
    std::string filelist_handler_name_;

    // Plugin installer for helix_print Moonraker plugin
    helix::HelixPluginInstaller plugin_installer_;
    PluginInstallModal plugin_install_modal_;
    /// The startup repair of an installed plugin; after plugin_installer_, which it uses.
    helix::PluginSelfHeal plugin_self_heal_{printer_state_, plugin_installer_,
                                            []() { return plugin_screen_state(); }};

    /// The install modal, from the boot-time prompt or the card's Set up tap.
    /// A successful install restarts Moonraker so the plugin loads.
    void show_plugin_install_modal();

    /// The boot-time prompt: opens once a session when discovery finds the
    /// plugin absent, following helix::decide_plugin_turn(). A wait for the
    /// job is resumed by the lifecycle observer, a wait for the screen by
    /// plugin_prompt_timer_ while the display is awake and by the wake itself.
    void maybe_prompt_plugin_install();
    /// Re-run maybe_prompt_plugin_install() on a timer until its wait ends.
    void arm_plugin_prompt_recheck();
    helix::PluginTurnStep plugin_prompt_wait_ = helix::PluginTurnStep::Stop;
    helix::ui::LvglTimerGuard plugin_prompt_timer_;
    /// Guards the display-sleep callback that pauses and resumes the wait for the screen.
    helix::AsyncLifetimeGuard plugin_prompt_lifetime_;
    /// How often a prompt waiting for the screen looks again.
    static constexpr uint32_t kPluginPromptRecheckMs = 1000;

    //
    // === Internal Methods ===
    //

    /**
     * @brief Calculate optimal card dimensions for current container size
     */
    CardDimensions calculate_card_dimensions();

    /**
     * @brief Populate card view with file list (delegates to card_view_)
     * @param preserve_scroll If true, preserve scroll position; otherwise reset to top
     */
    void populate_card_view(bool preserve_scroll = false);

    /**
     * @brief Populate list view with file list (delegates to list_view_)
     * @param preserve_scroll If true, preserve scroll position; otherwise reset to top
     */
    void populate_list_view(bool preserve_scroll = false);

    /// Populate whichever view current_view_mode_ selects.
    void populate_current_view(bool preserve_scroll = false);

    /**
     * @brief Animate view container entrance with fade-in
     * @param container The view container to animate (card or list)
     */
    void animate_view_entrance(lv_obj_t* container);

    /**
     * @brief Handle scroll event for virtualization
     * @param container The scrolled container (card or list view)
     */
    void handle_scroll(lv_obj_t* container);

    /**
     * @brief Refresh content of currently visible cards/rows
     */
    void refresh_visible_content();

    /**
     * @brief Check if Moonraker has symlink access to USB files
     *
     * Queries Moonraker for files in the "usb/" path. If files exist,
     * it means there's a symlink (gcodes/usb -> /media/sda1) and the
     * USB tab should be hidden since files are accessible via Printer source.
     */
    void check_moonraker_usb_symlink();

    /**
     * @brief Schedule a debounced view refresh
     *
     * Instead of rebuilding views immediately, this schedules a single refresh
     * after kRefreshDebounceMs. Multiple calls within the debounce window
     * only trigger one actual refresh. This prevents O(n²) widget rebuilds
     * when metadata arrives for each file.
     */
    void schedule_view_refresh();

    /**
     * @brief Apply current sort settings to file_list_
     */
    void apply_sort();

    /**
     * @brief Hide the "Recently Printed" context banner if visible
     */
    void hide_context_banner();

    /**
     * @brief Publish whether file_list_ is empty; XML bindings swap the empty state in
     */
    void update_empty_state();

    /**
     * @brief Update print button state from the pure mode decision
     *
     * Maps compute_print_select_button_view() onto the panel's subjects: mode
     * (Print/Queue), enabled/disabled, label text and the one-line reason or
     * queue hint shown beside the button.
     */
    void update_print_button_state();

    /// The mode the button was last rendered in; routes the tap.
    helix::ui::PrintSelectButtonMode print_button_mode_ = helix::ui::PrintSelectButtonMode::Print;

    /// True while an add_job request is on the wire: taps are ignored and the
    /// button renders disabled until its callback lands (success or failure).
    bool queue_add_in_flight_ = false;

    /// True while a USB file is being copied to Moonraker; Print and Add to
    /// Queue taps are ignored until the copy lands or fails.
    bool usb_copy_in_flight_ = false;

    /// A USB copy's inputs, read when Print or Add to Queue was tapped.
    struct UsbCopyRequest {
        std::string filename;
        std::string local_path;
        uint64_t size = 0;
        uint64_t generation = 0; ///< usb_copy_generation_ when the copy began
        helix::SharedCallback<void(const std::string& dest)> then;
    };

    /// Bumped per copy and on abandon; an answer for another value is stale.
    uint64_t usb_copy_generation_ = 0;
    helix::ui::LvglTimerGuard usb_copy_watchdog_;

    /// The copy started under @p generation is still the one in flight.
    [[nodiscard]] bool usb_copy_current(uint64_t generation) const;

    /// Release the in-flight guard, the watchdog and the overlay.
    void end_usb_copy();

    /// Watchdog expiry: drop the copy and say so.
    void abandon_stalled_usb_copy();

    /**
     * @brief Get the selected USB file into Moonraker's gcodes root.
     *
     * Moonraker cannot read a stick HelixScreen mounted itself, so a USB file
     * goes to kUsbCopyDir first, named by choose_usb_copy_target(): a
     * same-size copy already there is reused, a different file of that name
     * is never replaced. @p then runs on the main thread with the copy's
     * Moonraker-relative path; a failure toasts and runs nothing.
     */
    void copy_usb_file_to_printer(helix::SharedCallback<void(const std::string& dest)> then);

    /// Name the copy from what kUsbCopyDir holds, then upload or reuse.
    void upload_usb_copy(UsbCopyRequest req, const std::map<std::string, uint64_t>& existing);

    /// Upload the USB file of @p req to gcodes/@p dest.
    void start_usb_upload(UsbCopyRequest req, const std::string& dest);

    /// Hand the controller @p filename in Moonraker directory @p dir, with the
    /// tool colors, thumbnail, object picks and @p scan_key (the key its scan
    /// is kept under) read when Print was tapped, and start.
    void dispatch_print(const std::string& filename, const std::string& dir,
                        const std::vector<std::string>& filament_colors,
                        const std::string& thumbnail, std::vector<std::string> exclude_picks,
                        std::string scan_key);

    /// The key the prep manager keeps the selected file's scan under.
    [[nodiscard]] std::string selected_scan_key() const;

    /// True, after a toast, when every object is picked and nothing would print.
    bool refuse_start_with_every_object_picked();

    /// post_job @p filename (Moonraker-relative) with the detail view's options.
    /// Picks are dropped once the add succeeds, if @p tapped (the composed
    /// name at the tap) is still the selected file.
    void queue_file(const std::string& filename, const std::string& tapped);

    /**
     * @brief Update sort indicator icons on column headers
     */
    void update_sort_indicators();

    /**
     * @brief Create the detail view and its PRINT_START analysis, without widgets
     */
    void ensure_detail_view_model();

    /**
     * @brief Build the detail view overlay's widget tree (first open only)
     */
    void create_detail_view();
    void create_print_controller();

    /**
     * @brief Handle resize event for responsive card layout
     */
    void handle_resize();

    /**
     * @brief Attach click handler to a file card
     *
     * @param card Card widget
     * @param file_index Index into file_list_
     */
    void attach_card_click_handler(lv_obj_t* card, size_t file_index);

    /**
     * @brief Attach click handler to a list row
     *
     * @param row Row widget
     * @param file_index Index into file_list_
     */
    void attach_row_click_handler(lv_obj_t* row, size_t file_index);

    /**
     * @brief Copy a file's fields into the panel's "selected file" state.
     *
     * Shared by handle_file_click() (which then opens the detail view) and
     * on_file_long_pressed() (which then opens the delete confirmation modal).
     * Only valid when file.is_dir == false.
     */
    void apply_file_selection(const PrintFileData& file);

    /**
     * @brief Handle file card/row click
     *
     * @param file_index Index of clicked file in file_list_
     */
    void handle_file_click(size_t file_index);

    /**
     * @brief Handle long-press on a file card: select the file then show the delete modal.
     * @param file_index Index into file_list_
     *
     * Bounds-checks the index, ignores directories (belt-and-suspenders — the card view
     * also filters), applies the selection, then delegates to show_delete_confirmation().
     */
    void on_file_long_pressed(size_t file_index);

    /**
     * @brief Merge print history status into file list
     *
     * Uses PrintHistoryManager to populate FileHistoryStatus and success_count
     * for each file. Also detects "currently printing" by comparing with
     * PrinterState's print_filename.
     */
    void merge_history_into_file_list();

    //
    // === Static Callbacks (trampolines) ===
    //

    static void on_resize_static(void* user_data);
    static void on_scroll_static(lv_event_t* e);
    static void on_card_container_resized_static(lv_event_t* e);
    static void on_file_clicked_static(lv_event_t* e);
};

// ============================================================================
// GLOBAL INSTANCE
// ============================================================================
//
// Single global instance for compatibility with main.cpp panel creation.
// Created lazily on first use.
// ============================================================================

/**
 * @brief Get or create the global PrintSelectPanel instance
 *
 * @param printer_state Reference to helix::PrinterState
 * @param api Pointer to IMoonrakerAPI (may be nullptr)
 * @return Pointer to the global instance
 */
PrintSelectPanel* get_print_select_panel(helix::PrinterState& printer_state,
                                         helix::IMoonrakerAPI* api);

/**
 * @brief Get reference to the global PrintSelectPanel instance
 *
 * @note Must be called after get_print_select_panel() has been called at least once
 * @return Reference to the global instance
 */
PrintSelectPanel& get_global_print_select_panel();

/// The global PrintSelectPanel, or nullptr before it is created.
// NAMESPACE_OK: beside get_global_print_select_panel, the global accessor it complements
PrintSelectPanel* find_print_select_panel();

/// The controller a start with no file view of its own goes through (a
/// reprint, a restart): Print Files' controller, or one kept for these starts
/// until Print Files is built (the ESP32 build defers that panel to its first
/// visit). Main thread.
// NAMESPACE_OK: beside get_print_select_panel, whose controller it hands out
helix::ui::PrintStartController& print_start_controller_for(helix::PrinterState& printer_state,
                                                            helix::IMoonrakerAPI* api);
