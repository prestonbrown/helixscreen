// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_panel_print_select.cpp
 * @brief Print file selection panel with file browser and metadata display
 *
 * @pattern Panel with deferred dependency propagation
 * @threading File operations may be async
 * @gotchas set_api() must propagate to file_provider_->set_api()
 */

#include "ui_panel_print_select.h"

#include "ui_busy_overlay.h"
#include "ui_callback_helpers.h"
#include "ui_error_reporting.h"
#include "ui_event_safety.h"
#include "ui_filename_utils.h"
#include "ui_fonts.h"
#include "ui_format_utils.h"
#include "ui_icon.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_panel_print_status.h"
#include "ui_preflight_check_modal.h"
#include "ui_print_select_file_sorter.h"
#include "ui_print_select_history.h"
#include "ui_print_select_path_navigator.h"
#include "ui_subject_registry.h"
#include "ui_toast_manager.h"
#include "ui_update_queue.h"
#include "ui_utils.h"

#include "ams_backend.h"
#include "ams_remap.h"
#include "ams_state.h"
#include "app_globals.h"
#include "card_thumbnail_plan.h"
#include "config.h"
#include "connection_state.h" // For ConnectionState enum
#include "display_manager.h"
#include "display_settings_manager.h"
#include "filament_chip_model.h"
#include "filament_mapper.h"
#include "first_run_tour.h"
#include "format_utils.h"
#include "gcode_parser.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix_fs.h"
#include "i_moonraker_api.h"
#include "job_queue_state.h"
#include "json_utils.h"
#include "lvgl/src/others/translation/lv_translation.h"
#include "moonraker_auth.h"
#include "observe_language.h"
#include "observer_factory.h"
#include "pre_start_exclude.h"
#include "preprint_predictor.h"
#include "print_history_manager.h"
#include "print_lifecycle_state.h" // job_holds_machine()
#include "print_start_analyzer.h"
#include "print_start_inputs.h"
#include "printer_state.h"
#include "published_hold.h"
#include "queued_job_options.h"
#include "queued_job_start.h"
#include "runtime_config.h"
#include "static_panel_registry.h"
#include "storage_report_service.h"
#include "text_io.h"
#include "theme_manager.h"
#include "thumbnail_cache.h"
#include "try_reserve.h"
#include "ui/ui_widget_helpers.h"
#include "usb_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace hfs = helix::fs;
namespace tio = helix::text_io;

using namespace helix;
using helix::gcode::strip_gcode_extension;
using helix::ui::format_filament_weight;
using helix::ui::format_layer_count;
using helix::ui::format_layer_height;
using helix::ui::format_print_height;
using helix::ui::format_print_time;

// ============================================================================
// Global Instance
// ============================================================================

// Slurp a file into memory. Used to hand an on-disk thumbnail to the prescaler,
// which takes PNG bytes rather than a path. Returns empty on any failure — every
// caller treats that as "no thumbnail" rather than an error worth surfacing.
static std::vector<uint8_t> read_file_bytes(const std::string& path) {
    auto text = tio::read_file(path);
    if (!text) {
        return {};
    }
    return std::vector<uint8_t>(text->begin(), text->end());
}

static std::unique_ptr<PrintSelectPanel> g_print_select_panel;

/// A card's time: the slicer estimate plus the predicted pre-print overhead
/// (heating, homing, bed mesh, ...), so users see realistic wall-clock time.
static int card_total_minutes(int print_time_minutes) {
    const int preprint_seconds = helix::PreprintPredictor::predicted_total_from_config();
    return print_time_minutes + (preprint_seconds + 30) / 60; // round to nearest minute
}

PrintSelectPanel* get_print_select_panel(PrinterState& printer_state, IMoonrakerAPI* api) {
    if (!g_print_select_panel) {
        g_print_select_panel = std::make_unique<PrintSelectPanel>(printer_state, api);
        // Register both deinit AND destruction in one callback (consistent with other panels)
        StaticPanelRegistry::instance().register_destroy("PrintSelectPanel", []() {
            g_print_select_panel->deinit_subjects();
            g_print_select_panel.reset();
        });
    }
    return g_print_select_panel.get();
}

// NAMESPACE_OK: beside get_global_print_select_panel, the global accessor it complements
PrintSelectPanel* find_print_select_panel() {
    return g_print_select_panel.get();
}

namespace {
std::unique_ptr<helix::ui::PrintStartController> g_fallback_print_controller;
}

// NAMESPACE_OK: beside get_print_select_panel, whose controller it hands out
helix::ui::PrintStartController& print_start_controller_for(helix::PrinterState& printer_state,
                                                            helix::IMoonrakerAPI* api) {
    auto* panel = get_print_select_panel(printer_state, api);
    if (auto* controller = panel ? panel->get_print_start_controller() : nullptr) {
        return *controller;
    }
    if (!g_fallback_print_controller) {
        spdlog::info("[PrintSelectPanel] Print Files not built yet; starting through a "
                     "controller kept for starts with no file view");
        g_fallback_print_controller =
            std::make_unique<helix::ui::PrintStartController>(printer_state, api);
        StaticPanelRegistry::instance().register_destroy(
            "FallbackPrintStartController", []() { g_fallback_print_controller.reset(); });
    }
    g_fallback_print_controller->set_api(api);
    return *g_fallback_print_controller;
}

PrintSelectPanel& get_global_print_select_panel() {
    if (!g_print_select_panel) {
        spdlog::error(
            "[PrintSelectPanel] get_global_print_select_panel() called before panel created");
    }
    return *g_print_select_panel;
}

std::vector<std::string> PrintSelectPanel::printer_thumbnail_keys() const {
    std::vector<std::string> keys;
    if (usb_source_ && usb_source_->is_usb_active()) {
        return keys;
    }
    for (const PrintFileData& file : file_list_) {
        if (!file.is_dir && !file.original_thumbnail_url.empty()) {
            keys.push_back(file.original_thumbnail_url);
        }
    }
    return keys;
}

// ============================================================================
// Constructor / Destructor
// ============================================================================

PrintSelectPanel::PrintSelectPanel(PrinterState& printer_state, IMoonrakerAPI* api)
    : PanelBase(printer_state, api) {
    plugin_installer_.set_url_source(
        [this]() { return api_ ? api_->get_websocket_url() : std::string(); });
    spdlog::trace("[{}] Constructed", get_name());
}

PrintSelectPanel::~PrintSelectPanel() {
    // Expire all outstanding lifetime tokens up front so any thumbnail/metadata
    // apply callbacks still queued on the UpdateQueue no-op on their next tick
    // instead of dereferencing this freed panel (the guard's own dtor also does
    // this, but doing it first makes cancellation deterministic at teardown start).
    object_lifetime_.invalidate();

    // Deinitialize subjects first to disconnect observers [L041]
    deinit_subjects();

    // Signal ThumbnailLoadContext compatibility flag
    thumbnail_alive_->store(false);

    // Remove history manager observer first (simple pointer comparison removal)
    if (history_observer_) {
        auto* history_manager = get_print_history_manager();
        if (history_manager) {
            history_manager->remove_observer(&history_observer_);
        }
    }

    // Unregister file list change notification handler
    // CRITICAL: During static destruction, MoonrakerManager may already be destroyed
    // causing the api_ pointer to reference a destroyed client. Guard by checking
    // if the global manager is still valid (it returns nullptr after destruction).
    auto* mgr = get_moonraker_manager();
    if (mgr && api_ && !filelist_handler_name_.empty()) {
        api_->unregister_method_callback("notify_filelist_changed", filelist_handler_name_);
    }

    // CRITICAL: During static destruction (app exit), LVGL may already be gone.
    // We check if LVGL is still initialized before calling any LVGL functions.
    if (lv_is_initialized()) {
        // The containers can outlive this panel, or die before it; the callbacks
        // carrying `this` must not outlive the panel.
        helix::ui::remove_event_cb_if_alive(card_view_container_, on_scroll_static, this);
        helix::ui::remove_event_cb_if_alive(card_view_container_, on_card_container_resized_static,
                                            this);
        helix::ui::remove_event_cb_if_alive(list_rows_container_, on_scroll_static, this);

        // Delete pending timers
        if (refresh_timer_) {
            lv_timer_delete(refresh_timer_);
            refresh_timer_ = nullptr;
        }
        if (file_poll_timer_) {
            lv_timer_delete(file_poll_timer_);
            file_poll_timer_ = nullptr;
        }
    }

    // print_controller_ cleanup happens automatically via unique_ptr destructor

    // Cleanup extracted view modules (handles observer removal internally)
    if (card_view_) {
        card_view_->cleanup();
    }
    if (list_view_) {
        list_view_->cleanup();
    }
    if (detail_view_) {
        detail_view_->cleanup();
    }

    // Reset widget references - the LVGL widget tree handles widget cleanup.
    card_view_container_ = nullptr;
    list_view_container_ = nullptr;
    list_rows_container_ = nullptr;
    empty_state_container_ = nullptr;
    view_toggle_btn_ = nullptr;
    view_toggle_icon_ = nullptr;
    print_status_panel_widget_ = nullptr;

    // Guard against static destruction order fiasco (spdlog may be gone)
    if (!StaticPanelRegistry::is_destroyed()) {
        spdlog::trace("[PrintSelectPanel] Destroyed");
    }
}

// ============================================================================
// PanelBase Implementation
// ============================================================================

void PrintSelectPanel::init_subjects() {
    if (subjects_initialized_) {
        return;
    }

    // Initialize selected file subjects
    UI_MANAGED_SUBJECT_STRING(selected_filename_subject_, selected_filename_buffer_, "",
                              "selected_filename", subjects_);
    UI_MANAGED_SUBJECT_STRING(selected_display_filename_subject_, selected_display_filename_buffer_,
                              "", "selected_display_filename", subjects_);

    // Thumbnail uses POINTER subject (required by lv_image_bind_src)
    // Use get_default_thumbnail() for pre-rendered .bin support
    std::string default_thumb = helix::ui::PrintSelectCardView::get_default_thumbnail();
    strncpy(selected_thumbnail_buffer_, default_thumb.c_str(),
            sizeof(selected_thumbnail_buffer_) - 1);
    UI_MANAGED_SUBJECT_POINTER(selected_thumbnail_subject_, selected_thumbnail_buffer_,
                               "selected_thumbnail", subjects_);

    // Detail view thumbnail - uses cached PNG for better upscaling quality
    strncpy(selected_detail_thumbnail_buffer_, default_thumb.c_str(),
            sizeof(selected_detail_thumbnail_buffer_) - 1);
    UI_MANAGED_SUBJECT_POINTER(selected_detail_thumbnail_subject_,
                               selected_detail_thumbnail_buffer_, "selected_detail_thumbnail",
                               subjects_);
    // Publish nullptr (not the empty default buffer) so the immediate bind_src on
    // overlay creation doesn't hit LVGL's empty-buffer warning path (#990).
    lv_subject_set_pointer(&selected_detail_thumbnail_subject_,
                           thumbnail_subject_value(selected_detail_thumbnail_buffer_));
    UI_MANAGED_SUBJECT_INT(selected_has_thumbnail_subject_, 0, "selected_has_thumbnail", subjects_);

    UI_MANAGED_SUBJECT_STRING(selected_print_time_subject_, selected_print_time_buffer_, "",
                              "selected_print_time", subjects_);
    UI_MANAGED_SUBJECT_STRING(selected_filament_weight_subject_, selected_filament_weight_buffer_,
                              "", "selected_filament_weight", subjects_);
    UI_MANAGED_SUBJECT_STRING(selected_layer_count_subject_, selected_layer_count_buffer_, "",
                              "selected_layer_count", subjects_);
    UI_MANAGED_SUBJECT_STRING(selected_print_height_subject_, selected_print_height_buffer_, "",
                              "selected_print_height", subjects_);
    UI_MANAGED_SUBJECT_STRING(selected_layer_height_subject_, selected_layer_height_buffer_, "",
                              "selected_layer_height", subjects_);
    UI_MANAGED_SUBJECT_STRING(selected_filament_type_subject_, selected_filament_type_buffer_, "",
                              "selected_filament_type", subjects_);
    UI_MANAGED_SUBJECT_INT(selected_plate_count_subject_, 0, "selected_plate_count", subjects_);
    UI_MANAGED_SUBJECT_STRING(selected_plate_text_subject_, selected_plate_text_buffer_, "",
                              "selected_plate_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(selected_plate_position_subject_, selected_plate_position_buffer_, "",
                              "selected_plate_position", subjects_);
    // Initialize detail view visibility subject (0 = hidden, 1 = visible)
    UI_MANAGED_SUBJECT_INT(detail_view_visible_subject_, 0, "detail_view_visible", subjects_);

    // Initialize view mode subject (0 = CARD, 1 = LIST) - XML bindings control container visibility
    UI_MANAGED_SUBJECT_INT(view_mode_subject_, 0, "print_select_view_mode", subjects_);
    UI_MANAGED_SUBJECT_INT(listing_failed_subject_, 0, "print_select_listing_failed", subjects_);

    // Initialize can print subject (1 = can print, 0 = print in progress)
    // XML binding disables print button when value is 0
    bool can_print = printer_state_.print_state().can_start_new_print();
    UI_MANAGED_SUBJECT_INT(can_print_subject_, can_print ? 1 : 0, "print_select_can_print",
                           subjects_);
    UI_MANAGED_SUBJECT_INT(button_mode_subject_, 0, "print_select_button_mode", subjects_);
    UI_MANAGED_SUBJECT_STRING(button_label_subject_, button_label_buffer_, lv_tr("Print"),
                              "print_select_button_label", subjects_);
    UI_MANAGED_SUBJECT_STRING(button_icon_subject_, button_icon_buffer_, "print",
                              "print_select_button_icon", subjects_);
    UI_MANAGED_SUBJECT_STRING(blocked_reason_subject_, blocked_reason_buffer_, "",
                              "print_select_blocked_reason", subjects_);

    // Initialize USB source subject (before XML is parsed so bindings resolve)
    helix::ui::PrintSelectUsbSource::init_subjects();

    // Register XML event callbacks (must be done BEFORE XML is created)
    register_xml_callbacks({
        {"on_print_select_view_toggle",
         [](lv_event_t*) { get_global_print_select_panel().toggle_view(); }},
        {"on_print_select_source_printer",
         [](lv_event_t*) { get_global_print_select_panel().on_source_printer_clicked(); }},
        {"on_print_select_source_usb",
         [](lv_event_t*) { get_global_print_select_panel().on_source_usb_clicked(); }},
        // List header sort callbacks
        {"on_print_select_header_filename",
         [](lv_event_t*) {
             get_global_print_select_panel().sort_by(PrintSelectSortColumn::FILENAME);
         }},
        {"on_print_select_header_size",
         [](lv_event_t*) { get_global_print_select_panel().sort_by(PrintSelectSortColumn::SIZE); }},
        {"on_print_select_header_modified",
         [](lv_event_t*) {
             get_global_print_select_panel().sort_by(PrintSelectSortColumn::MODIFIED);
         }},
        {"on_print_select_header_print_time",
         [](lv_event_t*) {
             get_global_print_select_panel().sort_by(PrintSelectSortColumn::PRINT_TIME);
         }},
        // Detail view callbacks
        {"on_print_select_print_button",
         [](lv_event_t*) { get_global_print_select_panel().start_print(); }},
        {"on_print_select_delete_button",
         [](lv_event_t*) { get_global_print_select_panel().show_delete_confirmation(); }},
        {"on_print_select_more_button",
         [](lv_event_t*) { get_global_print_select_panel().show_plugin_actions(); }},
        {"on_print_select_plate_prev",
         [](lv_event_t*) { get_global_print_select_panel().step_archive_plate(-1); }},
        {"on_print_select_plate_next",
         [](lv_event_t*) { get_global_print_select_panel().step_archive_plate(1); }},
        {"on_print_select_detail_backdrop",
         [](lv_event_t* e) {
             // Only close if clicking the backdrop itself, not child widgets
             if (lv_event_get_target(e) == lv_event_get_current_target(e)) {
                 get_global_print_select_panel().hide_detail_view();
             }
         }},
        {"on_print_detail_back_clicked",
         [](lv_event_t*) { get_global_print_select_panel().hide_detail_view(); }},
        {"on_toggle_sliced_colors",
         [](lv_event_t* e) {
             get_global_print_select_panel().forward_sliced_colors_toggle(
                 helix::ui::event_checked(e));
         }},
        {"on_print_select_detail_objects",
         [](lv_event_t*) { get_global_print_select_panel().toggle_detail_exclude_mode(); }},
        {"on_color_card_remap_help",
         [](lv_event_t*) { get_global_print_select_panel().show_remap_help(); }},
    });

    subjects_initialized_ = true;

    // Observers only fire on CHANGE, so a panel built mid-print would otherwise
    // carry the disabled button with no reason until the next state transition.
    update_print_button_state();

    spdlog::debug("[{}] Subjects initialized", get_name());
}

void PrintSelectPanel::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }

    // SubjectManager handles all subject cleanup via RAII
    subjects_.deinit_all();

    subjects_initialized_ = false;
    spdlog::debug("[PrintSelectPanel] Subjects deinitialized");
}

void PrintSelectPanel::setup(lv_obj_t* panel, lv_obj_t* parent_screen) {
    PanelBase::setup(panel, parent_screen);

    if (!panel_) {
        spdlog::error("[{}] Cannot setup: panel is null", get_name());
        return;
    }

    // A rebuild re-runs setup(); drop the views bound to the condemned tree
    // first, so an early return below leaves populate_*_view() guarded rather
    // than writing into it.
    card_view_.reset();
    list_view_.reset();

    // Find widget references
    card_view_container_ = helix::ui::find_required(panel_, "card_view_container", get_name());
    list_view_container_ = helix::ui::find_required(panel_, "list_view_container", get_name());
    list_rows_container_ = helix::ui::find_required(panel_, "list_rows_container", get_name());
    empty_state_container_ = helix::ui::find_required(panel_, "empty_state_container", get_name());
    view_toggle_btn_ = helix::ui::find_required(panel_, "view_toggle_btn", get_name());
    view_toggle_icon_ = lv_obj_find_by_name(panel_, "view_toggle_btn_icon");

    if (!card_view_container_ || !list_view_container_ || !list_rows_container_ ||
        !empty_state_container_ || !view_toggle_btn_ || !view_toggle_icon_) {
        spdlog::error("[{}] Failed to find required widgets", get_name());
        return;
    }

    // Register scroll event handlers for progressive loading
    lv_obj_add_event_cb(card_view_container_, on_scroll_static, LV_EVENT_SCROLL, this);
    lv_obj_add_event_cb(list_rows_container_, on_scroll_static, LV_EVENT_SCROLL, this);
    lv_obj_add_event_cb(card_view_container_, on_card_container_resized_static,
                        LV_EVENT_SIZE_CHANGED, this);

    // Create and setup virtualized view modules
    auto* self = this;

    card_view_ = std::make_unique<helix::ui::PrintSelectCardView>();
    card_view_->setup(
        card_view_container_,
        // File click callback
        [self](size_t file_index) { self->handle_file_click(file_index); },
        // Metadata fetch callback
        [self](size_t start, size_t end) {
            self->fetch_metadata_range(start, end);
#if defined(HELIX_PLATFORM_ESP32)
            self->sync_esp_thumbnails(start, end);
#endif
        });

    // Long-press on a file card → delete confirmation (card view only; list view unchanged).
    card_view_->set_on_file_long_press(
        [self](size_t file_index) { self->on_file_long_pressed(file_index); });

    list_view_ = std::make_unique<helix::ui::PrintSelectListView>();
    list_view_->setup(
        list_rows_container_,
        // File click callback
        [self](size_t file_index) { self->handle_file_click(file_index); },
        // Metadata fetch callback
        [self](size_t start, size_t end) { self->fetch_metadata_range(start, end); });

    // Note: view_toggle_btn, source buttons, and header click handlers are now in XML via
    // <event_cb>

    // Initialize USB source manager
    usb_source_ = std::make_unique<helix::ui::PrintSelectUsbSource>();
    usb_source_->setup(panel);
    // Apply pending USB manager if set_usb_manager was called before setup()
    if (pending_usb_manager_) {
        usb_source_->set_usb_manager(pending_usb_manager_);
    }
    usb_source_->set_on_source_changed([self](FileSource source) {
        if (source == FileSource::PRINTER) {
            self->refresh_files();
        }
        // USB source refresh is handled by usb_source_ internally via on_files_ready callback
    });
    usb_source_->set_on_files_ready([self](std::vector<PrintFileData>&& files) {
        // USB files have no Moonraker metadata - mark all as "fetched" to skip metadata requests
        for (auto& file : files) {
            file.metadata_fetched = true;
        }
        self->file_list_ = std::move(files);

        self->apply_sort();
        // Preserve scroll if still in the same directory (e.g., refresh after file changes)
        bool same_dir = (self->current_path_ == self->last_populated_path_);
        self->populate_current_view(same_dir);
        self->last_populated_path_ = self->current_path_;
        self->file_list_loaded_ = true;
        self->update_empty_state();
        self->note_listing_result(true);
    });

    // Initialize file data provider for Moonraker files
    // A rebuild re-runs setup(). The provider holds no widgets, and an in-flight
    // get_directory callback reads the provider it was issued from, so it is
    // created once and kept (#1616).
    if (!file_provider_) {
        file_provider_ = std::make_unique<helix::ui::PrintSelectFileProvider>();
    }
    file_provider_->set_api(api_);
    file_provider_->set_on_files_ready([self, token = self->object_lifetime_.token()](
                                           std::vector<PrintFileData>&& files) {
        spdlog::trace("[{}] on_files_ready callback: received {} items from provider",
                      self->get_name(), files.size());
        for (size_t i = 0; i < files.size() && i < 30; ++i) {
            spdlog::trace("[{}]   file[{}]: '{}' (dir={}, modified={})", self->get_name(), i,
                          files[i].filename, files[i].is_dir, files[i].modified_timestamp);
        }
        if (files.size() > 30) {
            spdlog::trace("[{}]   ... and {} more items", self->get_name(), files.size() - 30);
        }

        // CRITICAL: Defer ALL work to main thread
        // WebSocket callbacks run on libhv thread - direct LVGL calls cause crashes
        struct FilesReadyContext {
            PrintSelectPanel* panel;
            helix::LifetimeToken token;
            std::vector<PrintFileData> files;
        };
        auto ctx =
            std::make_unique<FilesReadyContext>(FilesReadyContext{self, token, std::move(files)});

        helix::ui::queue_update<FilesReadyContext>(std::move(ctx), [](FilesReadyContext* c) {
            if (c->token.expired()) {
                spdlog::warn("[PrintSelectPanel] on_files_ready: lifetime token expired, "
                             "dropping {} files",
                             c->files.size());
                return;
            }
            auto* panel = c->panel;

            spdlog::trace("[{}] on_files_ready: applying {} files on main thread",
                          panel->get_name(), c->files.size());

            panel->refresh_guard_.release();
            panel->note_listing_result(true);
            helix::format_unfetched_print_times(c->files);

            // Snapshot previous file list (filename + modified time, in sorted
            // order) before replacing — used to skip repopulation when nothing
            // changed. Timestamps catch re-uploads of the same filename.
            struct FileSnapshot {
                std::string filename;
                time_t modified;
            };
            const size_t prev_count = panel->file_list_.size();
            std::vector<FileSnapshot> prev_files;
            // Without room for the snapshot, the list counts as changed.
            const bool have_snapshot = helix::try_reserve(prev_files, prev_count);
            if (have_snapshot) {
                for (const auto& f : panel->file_list_) {
                    prev_files.push_back({f.filename, f.modified_timestamp});
                }
            }

            // Preserve cached metadata from previous file list before replacing.
            // Without this, all metadata resets on every refresh, causing expensive
            // metadata re-fetches and metascans on every scroll cycle (8-15s per
            // file on AD5M).
            std::vector<PrintFileData> previous = std::move(panel->file_list_);
            panel->file_list_ = std::move(c->files);
            panel->last_listing_applied_at_ = std::chrono::steady_clock::now();

            const bool retry_missing = panel->retry_missing_thumbnails_on_refresh_;
            panel->retry_missing_thumbnails_on_refresh_ = false;
            helix::carry_forward_print_file_metadata(
                panel->file_list_, previous, retry_missing,
                helix::ui::PrintPreparationManager::keeps_local_copies(panel->api_));

            panel->apply_sort();

#if defined(HELIX_PLATFORM_ESP32)
            // Task 11 R1: cap the browsable list to the newest N files. No
            // local disk/pagination UI on this platform — an unbounded list
            // from a printer with years of prints would be an unusable
            // scroll and a PSRAM/RAM cost for card recycling metadata.
            // apply_sort() above has just guaranteed dirs-first + newest-
            // files-first, so a straight tail-truncate keeps the newest N.
            // Cap runs every refresh (needed for correctness even when
            // nothing else changed), but the toast is deferred until we know
            // below whether the list actually changed — this poll fires
            // every 5s and frequently returns identical data, and
            // ToastManager has no dedup, so toasting here unconditionally
            // would spam the same message on every poll (review finding).
            constexpr size_t kEsp32MaxFileCount = 50;
            bool esp32_list_capped =
                cap_print_file_list_to_newest(panel->file_list_, kEsp32MaxFileCount);
#endif

            panel->merge_history_into_file_list(); // Populate history status for each file
            panel->update_sort_indicators();

            // Skip repopulation when the file list hasn't materially changed.
            // The 5-second poll frequently returns the same data; rebuilding the
            // card view each time causes thumbnail flashing and scrambling because
            // populate() invalidates all pool indices and triggers new metadata
            // fetches that race with stale async callbacks.
            bool same_dir = (panel->current_path_ == panel->last_populated_path_);
            bool list_changed =
                !have_snapshot || !same_dir || panel->file_list_.size() != prev_count;
            if (!list_changed) {
                for (size_t i = 0; i < panel->file_list_.size(); i++) {
                    if (panel->file_list_[i].filename != prev_files[i].filename ||
                        panel->file_list_[i].modified_timestamp != prev_files[i].modified) {
                        list_changed = true;
                        break;
                    }
                }
            }

            if (list_changed) {
                spdlog::debug("[{}] File list changed, repopulating", panel->get_name());
#if defined(HELIX_PLATFORM_ESP32)
                if (esp32_list_capped) {
                    ToastManager::instance().show(
                        ToastSeverity::INFO,
                        lv_tr("Showing the 50 newest files. See more in the printer's web UI."));
                }
#endif
                panel->populate_current_view(same_dir);
            } else {
                spdlog::trace("[{}] File list unchanged, skipping repopulation", panel->get_name());
#if defined(HELIX_PLATFORM_ESP32)
                // Leaving the panel released the card thumbnails and reset the
                // card window; rebinding it here fetches them again.
                if (panel->current_view_mode_ == PrintSelectViewMode::CARD) {
                    panel->handle_scroll(panel->card_view_container_);
                }
#endif
            }
            panel->last_populated_path_ = panel->current_path_;
            panel->file_list_loaded_ = true;

            panel->update_empty_state();

            // Check for pending file selection
            std::string pending;
            if (!panel->pending_file_selection_.empty()) {
                pending = panel->pending_file_selection_;
                panel->pending_file_selection_.clear();
            } else if (get_runtime_config()->select_file != nullptr) {
                static bool select_file_checked = false;
                if (!select_file_checked) {
                    pending = get_runtime_config()->select_file;
                    select_file_checked = true;
                }
            }
            if (!pending.empty()) {
                const int plate = std::exchange(panel->pending_archive_plate_, 0);
                if (!panel->select_file_by_name(pending, plate)) {
                    spdlog::warn("[{}] Pending file selection '{}' not found in file list",
                                 panel->get_name(), pending);
                    ui_notification_warning("File not found in print list");
                }
            }

            // A queued start waiting for a listing: the list is fresh now, so
            // the file is either found or provably absent.
            if (panel->pending_queued_start_) {
                panel->pending_queued_start_->listing_arrived = true;
                panel->try_open_pending_queued_job();
            }

            // Fetch metadata for visible items
            int visible_start = 0, visible_end = 0;
            if (panel->current_view_mode_ == PrintSelectViewMode::CARD && panel->card_view_) {
                panel->card_view_->get_visible_range(visible_start, visible_end);
            } else if (panel->list_view_) {
                panel->list_view_->get_visible_range(visible_start, visible_end);
            }
            if (visible_end == 0 && !panel->file_list_.empty()) {
                visible_end = static_cast<int>(std::min(panel->file_list_.size(), size_t{20}));
            }
            panel->fetch_metadata_range(static_cast<size_t>(visible_start),
                                        static_cast<size_t>(visible_end));
        });
    });
    file_provider_->set_on_error(
        [self, token = self->object_lifetime_.token()](const std::string& error) {
            LOG_ERROR_INTERNAL("[{}] File list refresh error: {}", self->get_name(), error);
            token.defer([self, error]() {
                self->refresh_guard_.release();
                if (dir_error_should_reset_to_root(error, self->path_navigator_.is_at_root())) {
                    // The current directory no longer exists on the server (e.g. a
                    // FlashForge path-doubling artifact). Retrying it would wedge the
                    // panel, so fall back to root instead of looping (TJVQDCZ6).
                    // Naming whether the failed entry came from the rendered listing
                    // separates a server-side phantom (fresh listing offered it) from
                    // navigation into a stale index (listing is old or lacks it).
                    const std::string& failed_path = self->current_path_;
                    const std::string leaf = helix::gcode::get_filename_basename(failed_path);
                    const bool offered_by_listing = std::any_of(
                        self->file_list_.begin(), self->file_list_.end(),
                        [&leaf](const PrintFileData& f) { return f.is_dir && f.filename == leaf; });
                    std::string listing_age = "no listing yet";
                    if (self->last_listing_applied_at_.time_since_epoch().count() != 0) {
                        const auto age_s = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now() - self->last_listing_applied_at_);
                        listing_age = fmt::format("listing {}s old", age_s.count());
                    }
                    spdlog::warn("[{}] Current directory missing ('{}'); falling back to root "
                                 "(entry '{}' {} by prior listing, {})",
                                 self->get_name(), error, leaf,
                                 offered_by_listing ? "offered" : "not offered", listing_age);
                    self->path_navigator_.reset();
                    self->current_path_.clear();
                    self->refresh_files(/*force=*/true);
                    return;
                }
                self->note_listing_result(false);
            });
        });

    // The controller exists from boot so discovery's crash-recovery replay
    // (pending_remap_recovery_step) arms on it; only its detail view is lazy.
    create_print_controller();

    // The detail view's widget tree is built by the first show_detail_view() /
    // show_delete_confirmation(); most sessions never open one. Its model exists
    // now so the PRINT_START analysis runs on connect, not on the first file tap.
    ensure_detail_view_model();

    // Register resize callback
    // Note: register_resize_callback expects a C callback, so we use a static trampoline
    // We store 'this' in a static variable since the resize system doesn't support user_data
    // This is safe because there's only one PrintSelectPanel instance
    static PrintSelectPanel* resize_self = nullptr;
    resize_self = this;
    if (auto* dm = DisplayManager::instance()) {
        dm->register_resize_callback([]() {
            if (resize_self) {
                resize_self->handle_resize();
            }
        });
    }

    // Mark panel as fully initialized (enables resize callbacks)
    panel_initialized_ = true;

    // Check CLI flag for initial list view mode (--print-select-list)
    if (get_runtime_config()->print_select_list_mode) {
        // Start in list mode instead of default card mode
        current_view_mode_ = PrintSelectViewMode::LIST;
        lv_subject_set_int(&view_mode_subject_, 1);
        helix::ui::icon::set_source(view_toggle_icon_, "grid_view");
        spdlog::debug("[{}] Starting in list view mode (CLI flag)", get_name());
    }

    // Refresh from Moonraker when API becomes available (via set_api)
    // Don't populate anything here - wait for API connection
    if (api_) {
        refresh_files();
    } else {
        spdlog::debug("[{}] IMoonrakerAPI not available yet, waiting for set_api()", get_name());
        update_empty_state();
    }

    // Register observer on connection state to refresh files when printer connects
    // This handles the race condition where panel activates before WebSocket connection
    using helix::ui::observe;
    lv_subject_t* connection_subject =
        printer_state_.network_state().get_printer_connection_state_subject();
    if (connection_subject) {
        connection_observer_ = observe<int>(
            connection_subject, this,
            [previous = -1](PrintSelectPanel* self, int state) mutable {
                const bool reconnected = helix::connection_change_should_refresh(previous, state);
                previous = state;
                if (state == static_cast<int>(ConnectionState::CONNECTED)) {
                    bool is_printer_source =
                        !self->usb_source_ || !self->usb_source_->is_usb_active();
                    if (is_printer_source && reconnected) {
                        spdlog::debug(
                            "[{}] Connection (re)established, refreshing file list (existing={})",
                            self->get_name(), self->file_list_.size());
                        // Force: previous RPC was lost with the old socket
                        self->refresh_files(/*force=*/true);
                    }

                    // Check USB symlink now that connection is established
                    // (moved from set_api() which runs before connection)
                    if (self->usb_source_) {
                        self->check_moonraker_usb_symlink();
                    }

                    // Note: Plugin detection now happens automatically in discovery flow
                    // (application.cpp). Install prompt is triggered by helix_plugin_observer_.
                }
            },
            printer_state_.get_subjects_lifetime());
        spdlog::trace("[{}] Registered observer on connection state for auto-refresh", get_name());
    }

    // Register observer on print job state enum to enable/disable print button
    // Prevents starting a new print while one is already in progress
    // NOTE: get_print_state_enum_subject() is INT, get_print_state_subject() is STRING
    // RAW_PRINT_STATE_OK: pairs with the print_filename read below, which still
    // holds the PREVIOUS job during a preparing window.
    lv_subject_t* print_state_subject = printer_state_.print_state().get_print_state_enum_subject();
    if (print_state_subject) {
        print_state_observer_ = observe<int>(
            print_state_subject, this,
            [](PrintSelectPanel* self, int) { self->update_print_button_state(); },
            printer_state_.get_subjects_lifetime());
        spdlog::trace("[{}] Registered observer on print job state for print button", get_name());
    }

    // The lifecycle is what the button decision reads: it also moves on
    // Preparing, which the wire job state cannot express, so queue mode can
    // engage for the whole committed life of a job rather than from the first
    // progress frame on.
    lv_subject_t* print_lifecycle_subject =
        printer_state_.print_state().get_print_lifecycle_subject();
    if (print_lifecycle_subject) {
        print_lifecycle_observer_ = observe<int>(
            print_lifecycle_subject, this,
            [](PrintSelectPanel* self, int) {
                self->update_print_button_state();
                if (self->plugin_prompt_wait_ == helix::PluginTurnStep::WaitForJob) {
                    self->maybe_prompt_plugin_install();
                }
                self->plugin_self_heal_.on_job_state_changed();
            },
            printer_state_.get_subjects_lifetime());
    }

    // Also observe print_in_progress subject - this fires immediately when Print is tapped
    // (before Moonraker reports state change, which can take seconds)
    lv_subject_t* print_in_progress_subject =
        printer_state_.print_state().get_print_in_progress_subject();
    if (print_in_progress_subject) {
        print_in_progress_observer_ = observe<int>(
            print_in_progress_subject, this,
            [](PrintSelectPanel* self, int) { self->update_print_button_state(); },
            printer_state_.get_subjects_lifetime());
        spdlog::trace("[{}] Registered observer on print_in_progress for print button", get_name());
    }

    // Register observer on helix_plugin_installed to show install prompt when plugin not available
    // Subject uses tri-state: -1=unknown (pre-discovery), 0=not installed, 1=installed
    // Only show modal when explicitly 0 (after discovery confirms plugin is missing)
    lv_subject_t* plugin_subject =
        printer_state_.plugin_status_state().get_helix_plugin_installed_subject();
    if (plugin_subject) {
        helix_plugin_observer_ = observe<int>(
            plugin_subject, this,
            [](PrintSelectPanel* self, int /*plugin_state*/) {
                self->plugin_self_heal_.on_plugin_reported();
                self->maybe_prompt_plugin_install();
            },
            printer_state_.get_subjects_lifetime());
        spdlog::trace("[{}] Registered observer on helix_plugin_installed for install prompt",
                      get_name());
    }

    // Register observer on PrintHistoryManager to update file status when history changes
    // (e.g., when a print completes). PrintHistoryManager uses pointer-based observer pattern.
    auto* history_manager = get_print_history_manager();
    if (history_manager && !history_observer_) {
        history_observer_ = [this]() {
            // This runs on main thread (PrintHistoryManager uses ui_queue_update)
            spdlog::trace("[{}] History changed, merging status into file list", get_name());
            merge_history_into_file_list();
            schedule_view_refresh(); // Debounced refresh
        };
        history_manager->add_observer(&history_observer_);
        spdlog::trace("[{}] Registered observer on PrintHistoryManager for history updates",
                      get_name());
    }

    // Each file's time, layer count and height are formatted in the current
    // language when its metadata lands; a new language formats them again.
    language_observer_ = helix::ui::observe_language_change(this, [](PrintSelectPanel* self) {
        for (auto& file : self->file_list_) {
            if (!file.metadata_fetched) {
                continue; // metadata not in yet; it formats in the current language
            }
            file.print_time_str = format_print_time(card_total_minutes(file.print_time_minutes));
            file.layer_count_str = format_layer_count(file.layer_count);
            file.print_height_str = format_print_height(file.object_height, /*tall_suffix=*/true);
        }
        self->schedule_view_refresh();
    });

    spdlog::trace("[{}] Setup complete", get_name());
}

// ============================================================================
// Public API
// ============================================================================

void PrintSelectPanel::toggle_view() {
    if (current_view_mode_ == PrintSelectViewMode::CARD) {
        // Switch to list view
        current_view_mode_ = PrintSelectViewMode::LIST;
        if (card_view_) {
            card_view_->stop_prebuild();
        }

        // Update reactive subject - XML bindings handle container visibility
        lv_subject_set_int(&view_mode_subject_, 1);

        // Update icon to show grid_view (indicates you can switch back to card view)
        helix::ui::icon::set_source(view_toggle_icon_, "grid_view");
        spdlog::debug("[{}] Switched to list view", get_name());

        // Populate list view (initializes pool if needed)
        populate_list_view();

        // Animate list container entrance with crossfade
        animate_view_entrance(list_view_container_);

        // Animate list rows with staggered entrance (runs in parallel with container fade)
        if (list_view_) {
            list_view_->animate_entrance();
        }
    } else {
        // Switch to card view
        current_view_mode_ = PrintSelectViewMode::CARD;

        // Update reactive subject - XML bindings handle container visibility
        lv_subject_set_int(&view_mode_subject_, 0);

        // Update icon to show list (indicates you can switch to list view)
        helix::ui::icon::set_source(view_toggle_icon_, "list");
        spdlog::debug("[{}] Switched to card view", get_name());

        // Repopulate card view
        populate_card_view();

        // Animate card container entrance with crossfade
        animate_view_entrance(card_view_container_);
    }

    update_empty_state();
}

void PrintSelectPanel::sort_by(PrintSelectSortColumn column) {
    // Convert PrintSelectSortColumn to FileSorter's SortColumn (identical enum values)
    auto sorter_column = static_cast<helix::ui::SortColumn>(static_cast<int>(column));

    // Delegate toggle logic to file_sorter_
    file_sorter_.sort_by(sorter_column);

    // Update local state from file_sorter_ (for UI code that uses these members)
    current_sort_column_ =
        static_cast<PrintSelectSortColumn>(static_cast<int>(file_sorter_.current_column()));
    current_sort_direction_ =
        static_cast<PrintSelectSortDirection>(static_cast<int>(file_sorter_.current_direction()));

    apply_sort();
    update_sort_indicators();

    populate_current_view();

    spdlog::debug("[{}] Sorted by column {}, direction {}", get_name(), static_cast<int>(column),
                  static_cast<int>(current_sort_direction_));
}

void PrintSelectPanel::set_return_to_home_on_close() {
    return_to_home_on_close_ = true;
    return_home_activation_count_ = 0;
    spdlog::debug("[{}] Will return to home when detail view closes", get_name());
}

void PrintSelectPanel::set_sort_recent() {
    // Force MODIFIED descending without toggle
    auto sorter_column =
        static_cast<helix::ui::SortColumn>(static_cast<int>(PrintSelectSortColumn::MODIFIED));
    file_sorter_.set_sort(sorter_column, helix::ui::SortDirection::DESCENDING);

    current_sort_column_ = PrintSelectSortColumn::MODIFIED;
    current_sort_direction_ = PrintSelectSortDirection::DESCENDING;

    apply_sort();
    update_sort_indicators();

    populate_current_view();

    // Show "Recently Printed" context banner
    if (panel_) {
        auto* banner = helix::ui::find_required(panel_, "context_banner", get_name());
        if (banner) {
            lv_obj_remove_flag(banner, LV_OBJ_FLAG_HIDDEN);
        }
    }

    spdlog::info("[{}] Sort set to recent (MODIFIED descending)", get_name());
}

void PrintSelectPanel::hide_context_banner() {
    if (panel_) {
        auto* banner = helix::ui::find_required(panel_, "context_banner", get_name());
        if (banner && !lv_obj_has_flag(banner, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(banner, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void PrintSelectPanel::note_listing_result(bool ok) {
    // A USB listing on screen is not the one that failed, and a printer refusing
    // our login says why in its own message.
    const bool usb_shown = usb_source_ && usb_source_->is_usb_active();
    const bool show = !ok && !usb_shown && !helix::moonraker_auth::unauthorized();
    lv_subject_set_int(&listing_failed_subject_, show ? 1 : 0);
    if (file_poll_timer_) {
        lv_timer_set_period(file_poll_timer_, ok ? kFilePollIntervalMs : kFilePollFailedIntervalMs);
    }
}

void PrintSelectPanel::refresh_files(bool force) {
    // Listing, metadata and thumbnail traffic waits for the first visit; every
    // caller before it (setup, set_api, connect edges) is superseded by the
    // refresh on_activate() issues.
    if (first_activation_) {
        spdlog::debug("[{}] refresh_files() deferred until first activation", get_name());
        return;
    }
    hide_context_banner();
    if (!file_provider_) {
        spdlog::warn("[{}] Cannot refresh files: file provider not initialized", get_name());
        return;
    }

    if (!file_provider_->is_ready()) {
        spdlog::debug("[{}] Cannot refresh files: not connected (API state: {})", get_name(),
                      api_ ? static_cast<int>(api_->get_connection_state()) : -1);
        // No listing is coming, so the views show what is held now: with
        // nothing held, the empty state rather than a bare grid.
        update_empty_state();
        return;
    }

    // A listing under way for another folder does not answer for this one; the
    // provider drops it when it lands.
    const auto acquire = refresh_guard_.try_acquire(force || current_path_ != requested_path_);
    if (acquire == helix::InFlightGuard::AcquireResult::Skipped) {
        spdlog::debug("[{}] refresh_files() skipped: previous request still in-flight", get_name());
        return;
    }
    if (acquire == helix::InFlightGuard::AcquireResult::RecoveredStuck) {
        // The prior response is presumed lost (threshold exceeded); the guard
        // has already re-based its timestamp, so fall through to a fresh request.
        spdlog::warn("[{}] refresh_files(): in-flight flag stuck for {}ms — treating prior "
                     "response as lost and retrying",
                     get_name(), refresh_guard_.stuck_threshold().count());
    }

    requested_path_ = current_path_;

    // The listing coming back may order the files differently: a read under
    // way would answer for a card that has moved.
    cancel_archive_reads();

    spdlog::trace("[{}] refresh_files() called for path='{}', existing_count={}{}", get_name(),
                  current_path_.empty() ? "/" : current_path_, file_list_.size(),
                  force ? " (forced)" : "");

    // Delegate to file provider - callbacks set in setup() will handle the results
    file_provider_->refresh_files(current_path_, file_list_);
}

void PrintSelectPanel::fetch_metadata_range(size_t start, size_t end) {
    if (!api_) {
        return;
    }

    // Clamp range to file list bounds
    start = std::min(start, file_list_.size());
    end = std::min(end, file_list_.size());

    if (start >= end) {
        return;
    }

    auto* self = this;
    size_t fetch_count = 0;

    // Capture current navigation generation to detect directory changes during async ops
    uint32_t captured_gen = nav_generation_.load();

    // Fetch metadata for files in range only (not directories, not already fetched)
    for (size_t i = start; i < end; i++) {
        if (file_list_[i].is_dir)
            continue; // Skip directories

        if (file_list_[i].metadata_fetched)
            continue; // Already fetched or in flight

        // Mark as fetched immediately to prevent duplicate requests
        file_list_[i].metadata_fetched = true;
        fetch_count++;

        const std::string filename = file_list_[i].filename;
        // Build full path for metadata request (e.g., "usb/flowrate_0.gcode")
        const std::string file_path = helix::gcode::join_gcode_path(current_path_, filename);

        api_->files().get_file_metadata(
            file_path,
            // Metadata success callback (runs on background thread).
            // No self->member access on bg — everything member-touching is inside tok.defer
            // so the nav-generation check moves into each deferred body. (#L081 Mech-C)
            [self, i, filename, file_path, captured_gen,
             token = self->object_lifetime_.token()](const FileMetadata& metadata) {
                // Pure local computation — no self access.
                // Empty metadata means file hasn't been scanned yet (e.g. USB symlinks).
                bool metadata_empty = metadata.thumbnails.empty() && metadata.estimated_time == 0;

                if (metadata_empty && helix::gcode::is_3mf(filename)) {
                    // The printer reads this .3mf but says nothing about it:
                    // its render comes out of the archive, and a metascan
                    // would only parse the zip as G-code.
                    token.defer("PrintSelectPanel::metadata_empty_archive",
                                [self, i, filename, captured_gen, metadata]() {
                                    if (self->nav_generation_.load() != captured_gen) {
                                        return;
                                    }
                                    self->process_metadata_result(i, filename, metadata);
                                });
                    return;
                }

                if (metadata_empty) {
                    token.defer("PrintSelectPanel::metadata_empty_metascan", [self, i, filename,
                                                                              file_path,
                                                                              captured_gen,
                                                                              token]() {
                        if (self->nav_generation_.load() != captured_gen) {
                            return;
                        }
                        if (!self->api_) {
                            return;
                        }
                        spdlog::debug("[{}] Empty metadata for {}, triggering metascan",
                                      self->get_name(), filename);
                        self->api_->files().metascan_file(
                            file_path,
                            [self, i, filename, captured_gen, token](const FileMetadata& scanned) {
                                token.defer("PrintSelectPanel::metascan_success_process",
                                            [self, i, filename, captured_gen, scanned]() {
                                                if (self->nav_generation_.load() != captured_gen) {
                                                    return;
                                                }
                                                self->process_metadata_result(i, filename, scanned);
                                            });
                            },
                            [self, i, filename, captured_gen, token](const MoonrakerError& error) {
                                token.defer(
                                    "PrintSelectPanel::metascan_error_process",
                                    [self, i, filename, captured_gen, error]() {
                                        if (self->nav_generation_.load() != captured_gen) {
                                            return;
                                        }
                                        if (self->refetch_after_connection_loss(i, filename,
                                                                                error)) {
                                            return;
                                        }
                                        spdlog::debug("[{}] Metascan failed for {}: {}, "
                                                      "trying gcode extraction",
                                                      self->get_name(), filename, error.message);
                                        FileMetadata empty_meta;
                                        self->process_metadata_result(i, filename, empty_meta);
                                    });
                            });
                    });
                    return;
                }

                token.defer("PrintSelectPanel::metadata_process",
                            [self, i, filename, captured_gen, metadata]() {
                                if (self->nav_generation_.load() != captured_gen) {
                                    return;
                                }
                                self->process_metadata_result(i, filename, metadata);
                            });
            },
            // Metadata error callback. Same pattern: nav-gen check moves into the defer body.
            [self, i, filename, file_path, captured_gen,
             token = self->object_lifetime_.token()](const MoonrakerError& error) {
                token.defer("PrintSelectPanel::metadata_error_metascan", [self, i, filename,
                                                                          file_path, captured_gen,
                                                                          token, error]() {
                    if (self->nav_generation_.load() != captured_gen) {
                        return;
                    }
                    spdlog::debug("[{}] Failed to get metadata for {}: {} ({})", self->get_name(),
                                  filename, error.message, error.get_type_string());
                    if (self->refetch_after_connection_loss(i, filename, error)) {
                        return;
                    }

                    if (!self->api_) {
                        return;
                    }
                    if (helix::gcode::is_3mf(filename)) {
                        // No metadata for a .3mf: the printer cannot read it,
                        // so its archive describes it and Print extracts a plate.
                        self->load_archive(i, filename, true);
                        return;
                    }
                    spdlog::debug("[{}] Triggering metascan for {} after metadata failure",
                                  self->get_name(), filename);
                    self->api_->files().metascan_file(
                        file_path,
                        [self, i, filename, captured_gen, token](const FileMetadata& scanned) {
                            token.defer("PrintSelectPanel::metadata_err_metascan_success",
                                        [self, i, filename, captured_gen, scanned]() {
                                            if (self->nav_generation_.load() != captured_gen) {
                                                return;
                                            }
                                            self->process_metadata_result(i, filename, scanned);
                                        });
                        },
                        [self, i, filename, captured_gen, token](const MoonrakerError& scan_error) {
                            token.defer("PrintSelectPanel::metadata_err_metascan_err",
                                        [self, i, filename, captured_gen, scan_error]() {
                                            if (self->nav_generation_.load() != captured_gen) {
                                                return;
                                            }
                                            if (self->refetch_after_connection_loss(i, filename,
                                                                                    scan_error)) {
                                                return;
                                            }
                                            spdlog::debug("[{}] Metascan also failed for {}: {}, "
                                                          "trying gcode extraction",
                                                          self->get_name(), filename,
                                                          scan_error.message);
                                            FileMetadata empty_meta;
                                            self->process_metadata_result(i, filename, empty_meta);
                                        });
                        });
                });
            },
            true // silent - don't trigger RPC_ERROR event/toast
        );
    }

    if (fetch_count > 0) {
        spdlog::trace("[{}] fetch_metadata_range({}, {}): started {} metadata requests", get_name(),
                      start, end, fetch_count);
    }
}

bool PrintSelectPanel::refetch_after_connection_loss(size_t i, const std::string& filename,
                                                     const MoonrakerError& error) {
    if (error.type != MoonrakerErrorType::CONNECTION_LOST) {
        return false;
    }
    if (i < file_list_.size() && file_list_[i].filename == filename) {
        file_list_[i].metadata_fetched = false;
    }
    spdlog::debug("[{}] Metadata for {} lost with the connection; fetching again after reconnect",
                  get_name(), filename);
    return true;
}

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
void PrintSelectPanel::process_metadata_result(size_t i, const std::string& filename,
                                               const FileMetadata& metadata) {
    // Main thread: every caller runs this inside a tok.defer() body (fetch_metadata_range).
    if (i < file_list_.size() && file_list_[i].filename == filename &&
        helix::gcode::is_3mf(filename) && !file_list_[i].archive_extract) {
        // A printer that starts a .3mf's plates itself: its archive names the
        // plates to pick from, and the plate its metadata describes shows first.
        PrintFileData& f = file_list_[i];
        f.archive_native = print_3mf::printer_reads(&metadata) == print_3mf::PrinterReads::Plates;
        f.archive_native_plate = f.archive_native ? metadata.plate_index : 0;
        f.printer_plates = f.archive_native ? *metadata.sliced_plates : std::vector<int>{};
        if (f.archive_native && f.archive_plate == 0) {
            f.archive_plate = metadata.plate_index;
        }
        if (f.archive_native && !f.archive_requested) {
            load_archive(i, filename, false);
        }
    }
    int print_time_minutes = static_cast<int>(metadata.estimated_time / 60.0);
    float filament_grams = static_cast<float>(metadata.filament_weight_total);
    std::string filament_name_raw = metadata.filament_name;

    // Per-tool materials and colors: the same palette a queued start reads.
    helix::FilePalette palette = helix::file_palette_from_metadata(metadata);
    std::vector<std::string> filament_types = std::move(palette.materials);
    // Per-tool filament names from semicolon-separated metadata
    std::vector<std::string> filament_names;
    if (!filament_name_raw.empty()) {
        for (std::string_view sv : tio::lines(filament_name_raw, ';')) {
            filament_names.emplace_back(sv);
        }
    }

    // Scalar fields use only the first tool's value for display
    std::string filament_type = filament_types.empty() ? "" : filament_types.front();
    std::string filament_name = filament_names.empty() ? "" : filament_names.front();

    std::vector<std::string> filament_colors = std::move(palette.colors);
    uint32_t layer_count = metadata.layer_count;
    uint64_t gcode_end_byte = metadata.gcode_end_byte;
    double object_height = metadata.object_height;
    double layer_height = metadata.layer_height;
    std::string uuid = metadata.uuid;

    helix::ThumbnailTarget target = helix::ThumbnailProcessor::get_target_for_display();
    std::string thumb_path = helix::select_and_resolve_thumbnail(metadata.thumbnails, current_path_,
                                                                 target.width, target.height);
    spdlog::debug("[{}] Metadata thumbnails for {}: count={}, selected '{}'", get_name(), filename,
                  metadata.thumbnails.size(), thumb_path);

    // Formatting translates (tr_plural reads the active language), so it stays on this thread.
    std::string print_time_str = format_print_time(card_total_minutes(print_time_minutes));
    std::string filament_str = format_filament_weight(filament_grams);
    std::string layer_count_str = format_layer_count(layer_count);
    std::string print_height_str = format_print_height(object_height, /*tall_suffix=*/true);
    std::string layer_height_str = format_layer_height(layer_height);

    // Check if thumbnail is a local file
    bool thumb_is_local = !thumb_path.empty() && hfs::exists(thumb_path);

    // Everything the apply step writes into file_list_ and the thumbnail fetch it chains.
    struct MetadataUpdate {
        PrintSelectPanel* panel;
        size_t index;
        std::string filename;
        int print_time_minutes;
        float filament_grams;
        std::string filament_type;
        std::string filament_name;
        std::string print_time_str;
        std::string filament_str;
        uint32_t layer_count;
        uint64_t gcode_end_byte;
        std::string layer_count_str;
        double object_height;
        std::string print_height_str;
        double layer_height;
        std::string layer_height_str;
        std::string uuid;
        std::string thumb_path;
        bool thumb_is_local;
        helix::ThumbnailTarget thumb_target;
        std::vector<std::string> filament_types;
        std::vector<std::string> filament_names;
        std::vector<std::string> filament_colors;
    };

    // Already on the main thread, so the apply step runs directly; MetadataUpdate is its
    // parameter bag.
    {
        auto d_owned = std::make_unique<MetadataUpdate>(MetadataUpdate{this,
                                                                       i,
                                                                       filename,
                                                                       print_time_minutes,
                                                                       filament_grams,
                                                                       filament_type,
                                                                       filament_name,
                                                                       print_time_str,
                                                                       filament_str,
                                                                       layer_count,
                                                                       gcode_end_byte,
                                                                       layer_count_str,
                                                                       object_height,
                                                                       print_height_str,
                                                                       layer_height,
                                                                       layer_height_str,
                                                                       uuid,
                                                                       thumb_path,
                                                                       thumb_is_local,
                                                                       target,
                                                                       std::move(filament_types),
                                                                       std::move(filament_names),
                                                                       std::move(filament_colors)});
        auto apply = [](MetadataUpdate* d) {
            auto* self = d->panel;

            // Bounds check (file_list could change during async operation)
            if (d->index >= self->file_list_.size() ||
                self->file_list_[d->index].filename != d->filename) {
                spdlog::warn("[{}] File list changed during metadata fetch for {}",
                             self->get_name(), d->filename);
                return;
            }

            // Snapshot a lifetime token while the panel is known valid on the main
            // thread. Thumbnail/gcode fetch results below are applied on a LATER
            // UpdateQueue tick; if the panel is torn down before then (e.g. user
            // navigates away mid-scroll), the deferred apply must no-op instead of
            // dereferencing the freed panel (use-after-free → glibc heap abort).
            auto panel_tok = self->object_lifetime_.token();

            // Same hazard, for the pieces the bg-thread callbacks below need.
            // get_name() is virtual, so calling it on a torn-down panel dispatches
            // through a freed vtable pointer — and a bare `ctx.is_valid()` ahead of
            // it does not close the window, it only narrows it (L081 Mechanism C).
            // Both of these are stable for the panel's life and the name is a
            // compile-time literal, so snapshot them here, on the main thread,
            // and let the callbacks format and fetch without touching `self`.
            const char* panel_name = self->get_name();
            auto* panel_api = self->api_;

            // Update metadata fields (now on main thread - safe!)
            self->file_list_[d->index].print_time_minutes = d->print_time_minutes;
            self->file_list_[d->index].filament_grams = d->filament_grams;
            self->file_list_[d->index].filament_type = d->filament_type;
            self->file_list_[d->index].filament_name = d->filament_name;
            self->file_list_[d->index].print_time_str = d->print_time_str;
            self->file_list_[d->index].filament_str = d->filament_str;
            self->file_list_[d->index].layer_count = d->layer_count;
            self->file_list_[d->index].gcode_end_byte = d->gcode_end_byte;
            self->file_list_[d->index].layer_count_str = d->layer_count_str;
            self->file_list_[d->index].object_height = d->object_height;
            self->file_list_[d->index].print_height_str = d->print_height_str;
            self->file_list_[d->index].layer_height = d->layer_height;
            self->file_list_[d->index].layer_height_str = d->layer_height_str;
            self->file_list_[d->index].uuid = d->uuid;
            self->file_list_[d->index].filament_types = std::move(d->filament_types);
            self->file_list_[d->index].filament_names = std::move(d->filament_names);
            self->file_list_[d->index].filament_colors = std::move(d->filament_colors);
            take_archive_palette(self->file_list_[d->index]);

            spdlog::trace(
                "[{}] Updated metadata for {}: {}min, {}g, {} layers, {} types, {} colors",
                self->get_name(), d->filename, d->print_time_minutes, d->filament_grams,
                d->layer_count, self->file_list_[d->index].filament_types.size(),
                self->file_list_[d->index].filament_colors.size());

            // Handle thumbnail with pre-scaling optimization
            if (!d->thumb_path.empty() && self->api_) {
                // Store original URL for detail view PNG lookup
                self->file_list_[d->index].original_thumbnail_url = d->thumb_path;

                if (d->thumb_is_local) {
                    // Local file (mock mode). Feed it through the same prescale pipeline
                    // the remote and USB paths use rather than pointing the widget at the
                    // raw PNG: the card sizes its image widget to the .bin target, so a
                    // native-size 300x300 source gets drawn at 300x300 and cropped to the
                    // widget box, showing a fragment of the model (#1208). Routing it
                    // through the prescaler also keeps --test faithful to a real printer.
                    // capture(), not create(): nav_generation_ is bumped by
                    // panel navigation, never by a thumbnail load. Incrementing
                    // it here would cancel every other in-flight card fetch.
                    ThumbnailLoadContext ctx = ThumbnailLoadContext::capture(
                        self->thumbnail_alive_, &self->nav_generation_);

                    size_t file_idx = d->index;
                    std::string filename_copy = d->filename;

                    // A refresh re-runs this for files that already have their .bin, and
                    // re-reading plus re-staging every PNG to rediscover that is wasted IO.
                    const std::string& existing = self->file_list_[d->index].thumbnail_path;
                    bool already_prescaled = existing.size() > 4 &&
                                             existing.compare(existing.size() - 4, 4, ".bin") == 0;

                    std::vector<uint8_t> png_data =
                        already_prescaled ? std::vector<uint8_t>{} : read_file_bytes(d->thumb_path);
                    std::string cached_png =
                        png_data.empty()
                            ? std::string()
                            : get_thumbnail_cache().save_raw_png(helix::ThumbnailSource::LocalFile,
                                                                 d->thumb_path, png_data);

                    if (already_prescaled) {
                        spdlog::trace("[{}] Keeping prescaled local thumbnail for {}",
                                      self->get_name(), d->filename);
                    } else if (cached_png.empty()) {
                        // Could not stage it for prescaling — the raw PNG still beats no
                        // thumbnail at all, even though the card will crop it.
                        self->file_list_[d->index].thumbnail_path = "A:" + d->thumb_path;
                        spdlog::debug("[{}] Using local thumbnail unscaled for {}: {}",
                                      self->get_name(), d->filename,
                                      self->file_list_[d->index].thumbnail_path);
                    } else {
                        ThumbnailRequest req;
                        req.key = d->thumb_path;
                        req.source = helix::ThumbnailSource::LocalFile;
                        req.target = helix::ThumbnailProcessor::get_target_for_display();
                        req.api = self->api_;

                        get_thumbnail_cache().fetch(
                            req, ctx,
                            [self, panel_tok, file_idx, filename_copy](const std::string& optimized,
                                                                       bool /*degraded*/) {
                                struct LocalThumbUpdate {
                                    PrintSelectPanel* panel;
                                    helix::LifetimeToken token;
                                    size_t index;
                                    std::string filename;
                                    std::string lvgl_path;
                                };
                                helix::ui::queue_update<LocalThumbUpdate>(
                                    std::make_unique<LocalThumbUpdate>(LocalThumbUpdate{
                                        self, panel_tok, file_idx, filename_copy, optimized}),
                                    [](LocalThumbUpdate* t) {
                                        if (t->token.expired()) {
                                            return;
                                        }
                                        if (t->index < t->panel->file_list_.size() &&
                                            t->panel->file_list_[t->index].filename ==
                                                t->filename) {
                                            t->panel->file_list_[t->index].thumbnail_path =
                                                t->lvgl_path;
                                            t->panel->schedule_view_refresh();
                                        }
                                    });
                            },
                            [panel_name, filename_copy](const std::string& error) {
                                // HttpExecutor worker: no `self`, so nothing to
                                // outlive us. panel_name is a literal snapshotted
                                // on the main thread.
                                spdlog::warn("[{}] Failed to prescale local thumbnail for {}: {}",
                                             panel_name, filename_copy, error);
                            });
                    }
                } else {
#if !defined(HELIX_PLATFORM_ESP32)
                    // Remote path - use semantic API for card view thumbnails
                    spdlog::debug("[{}] Fetching card thumbnail for {}: {}", self->get_name(),
                                  d->filename, d->thumb_path);

                    size_t file_idx = d->index;
                    std::string filename_copy = d->filename;
                    time_t modified_ts = self->file_list_[d->index].modified_timestamp;

                    // Create context with alive flag and nav generation for safety.
                    // capture(), not create(): nav_generation_ tracks panel
                    // navigation, and one card's fetch must not supersede the
                    // rest of the visible range.
                    ThumbnailLoadContext ctx = ThumbnailLoadContext::capture(
                        self->thumbnail_alive_, &self->nav_generation_);

                    ThumbnailRequest req;
                    req.key = d->thumb_path;
                    req.target = helix::ThumbnailProcessor::get_target_for_display();
                    req.source_modified = modified_ts;
                    req.api = self->api_;

                    get_thumbnail_cache().fetch(
                        req, ctx,
                        // Success callback - receives pre-scaled .bin path
                        [self, panel_tok, file_idx, filename_copy](const std::string& lvgl_path,
                                                                   bool /*degraded*/) {
                            struct ThumbUpdate {
                                PrintSelectPanel* panel;
                                helix::LifetimeToken token;
                                size_t index;
                                std::string filename;
                                std::string lvgl_path;
                            };
                            helix::ui::queue_update<ThumbUpdate>(
                                std::make_unique<ThumbUpdate>(ThumbUpdate{
                                    self, panel_tok, file_idx, filename_copy, lvgl_path}),
                                [](ThumbUpdate* t) {
                                    // Panel may have been destroyed between this fetch
                                    // completing and the queued apply running.
                                    if (t->token.expired()) {
                                        return;
                                    }
                                    if (t->index < t->panel->file_list_.size() &&
                                        t->panel->file_list_[t->index].filename == t->filename) {
                                        t->panel->file_list_[t->index].thumbnail_path =
                                            t->lvgl_path;
                                        spdlog::debug(
                                            "[{}] Card thumbnail for {}: {}", t->panel->get_name(),
                                            t->filename,
                                            t->panel->file_list_[t->index].thumbnail_path);
                                        t->panel->schedule_view_refresh();

                                        // Update detail view thumbnail if this file is selected
                                        // (handles metascan flow where thumbnail arrives after
                                        // metadata)
                                        if (strcmp(t->panel->selected_filename_buffer_,
                                                   t->filename.c_str()) == 0) {
                                            t->panel->show_file_in_detail(
                                                t->panel->file_list_[t->index]);
                                            spdlog::debug(
                                                "[{}] Updated detail view thumbnail for {}",
                                                t->panel->get_name(), t->filename);
                                        }
                                    }
                                });
                        },
                        // Error callback
                        [self, filename_copy](const std::string& error) {
                            spdlog::warn("[{}] Failed to fetch thumbnail for {}: {}",
                                         self->get_name(), filename_copy, error);
                        });
#else
                    // ESP32: no disk thumbnail cache; see sync_esp_thumbnails().
                    self->sync_esp_thumbnails(self->esp_window_first_, self->esp_window_end_);
#endif
                }
            } else if (helix::gcode::is_3mf(d->filename)) {
                // A .3mf keeps its renders inside the archive, never in a
                // G-code header.
                if (self->file_list_[d->index].archive) {
                    self->fetch_archive_thumbnail(d->index);
                } else if (!self->file_list_[d->index].archive_requested) {
                    self->load_archive(d->index, d->filename, false);
                }
            } else if (self->api_ && helix::gcode_thumbnail_extraction_available()) {
                // No thumbnail from metadata - try extracting from gcode file directly
                // This handles USB files where Moonraker can't write .thumbs directory
                // because the USB mount is read-only.

                // Skip if we already have a thumbnail for this file (avoids re-extracting
                // 100KB of gcode on every scroll cycle — major perf issue on AD5M)
                if (!self->file_list_[d->index].thumbnail_path.empty()) {
                    spdlog::debug("[{}] Skipping gcode extraction for {} (already have thumbnail)",
                                  self->get_name(), d->filename);
                } else {
                    size_t file_idx = d->index;
                    std::string filename_copy = d->filename;

                    // Build the full gcode path for download
                    std::string gcode_path =
                        helix::gcode::join_gcode_path(self->current_path_, filename_copy);

                    spdlog::debug("[{}] No thumbnail in metadata for {}, extracting from gcode",
                                  self->get_name(), gcode_path);

                    // Context for prescale callback safety. capture(), not
                    // create(): nav_generation_ belongs to panel navigation,
                    // so a gcode extraction must observe it, not advance it.
                    ThumbnailLoadContext ctx = ThumbnailLoadContext::capture(
                        self->thumbnail_alive_, &self->nav_generation_);

                    helix::fetch_thumbnail_from_gcode(
                        gcode_path, helix::kGcodeThumbnailHeaderBytes, panel_api,
                        helix::ThumbnailProcessor::get_target_for_display(), ctx,
                        [self, panel_tok, file_idx, filename_copy](const std::string& optimized,
                                                                   bool /*degraded*/) {
                            // Everything that touches the panel happens in the
                            // queued apply below, which re-checks the token on
                            // the main thread.
                            struct ExtractedThumbUpdate {
                                PrintSelectPanel* panel;
                                helix::LifetimeToken token;
                                size_t index;
                                std::string filename;
                                std::string lvgl_path;
                            };
                            helix::ui::queue_update<ExtractedThumbUpdate>(
                                std::make_unique<ExtractedThumbUpdate>(ExtractedThumbUpdate{
                                    self, panel_tok, file_idx, filename_copy, optimized}),
                                [](ExtractedThumbUpdate* t) {
                                    // Panel may have been destroyed between the
                                    // fetch completing and this queued apply.
                                    if (t->token.expired()) {
                                        return;
                                    }
                                    if (t->index < t->panel->file_list_.size() &&
                                        t->panel->file_list_[t->index].filename == t->filename) {
                                        t->panel->file_list_[t->index].thumbnail_path =
                                            t->lvgl_path;
                                        spdlog::info("[{}] Extracted thumbnail for {}: {}",
                                                     t->panel->get_name(), t->filename,
                                                     t->panel->file_list_[t->index].thumbnail_path);
                                        t->panel->schedule_view_refresh();
                                    }
                                });
                        },
                        [panel_name, filename_copy](const std::string& error) {
                            // Silent-fail by design: thumbnail-less folders
                            // are normal, and a warn here floods the log per
                            // file per scroll.
                            spdlog::debug("[{}] Failed to extract thumbnail for {}: {}", panel_name,
                                          filename_copy, error);
                        });
                }
            }

            // A printer that reads the .3mf itself can still leave out its
            // time: the archive's slice summary fills that in.
            if (helix::gcode::is_3mf(d->filename) && !self->file_list_[d->index].archive_extract &&
                d->print_time_minutes == 0) {
                if (self->file_list_[d->index].archive) {
                    self->fill_missing_from_archive(d->index);
                } else if (!self->file_list_[d->index].archive_requested) {
                    self->load_archive(d->index, d->filename, false);
                }
            }

            // Schedule debounced view refresh
            self->schedule_view_refresh();

            // Update detail view if this file is currently selected
            if (strcmp(self->selected_filename_buffer_, d->filename.c_str()) == 0) {
                spdlog::debug("[{}] Updating detail view for selected file: {}", self->get_name(),
                              d->filename);
                // Use filament_name if available, otherwise filament_type
                const std::string& filament_display =
                    !d->filament_name.empty() ? d->filament_name : d->filament_type;
                self->set_selected_file(d->filename.c_str(),
                                        self->file_list_[d->index].thumbnail_path.c_str(),
                                        d->print_time_str.c_str(), d->filament_str.c_str(),
                                        d->layer_count_str.c_str(), d->print_height_str.c_str(),
                                        d->layer_height_str.c_str(), filament_display.c_str());
            }
        };
        apply(d_owned.get());
    }
}

void PrintSelectPanel::cancel_archive_reads() {
    archive_cancel_->store(true);
    archive_cancel_ = std::make_shared<std::atomic<bool>>(false);
    // A read stopped here is asked for again when its card next shows, by the
    // metadata fetch that asked for it the first time.
    for (auto& f : file_list_) {
        if (!f.archive && f.archive_requested) {
            f.archive_requested = false;
            f.metadata_fetched = false;
        }
    }
}

void PrintSelectPanel::show_file_in_detail(const PrintFileData& file) {
    const std::string& filament_display =
        file.filament_name.empty() ? file.filament_type : file.filament_name;
    set_selected_file(file.filename.c_str(), file.thumbnail_path.c_str(),
                      file.print_time_str.c_str(), file.filament_str.c_str(),
                      file.layer_count_str.c_str(), file.print_height_str.c_str(),
                      file.layer_height_str.c_str(), filament_display.c_str());
}

void PrintSelectPanel::set_api(IMoonrakerAPI* api) {
    api_ = api;
    // Reads through the old API's transfers; load_archive() makes a new one.
    archive_reader_.reset();

    // Update file provider's API reference (it was created with nullptr in setup())
    if (file_provider_) {
        file_provider_->set_api(api_);
    }

    // Update detail view's dependencies (it was created with nullptr in setup())
    if (detail_view_built_) {
        detail_view_->set_dependencies(api_, &printer_state_);
    } else if (detail_view_) {
        detail_view_->set_analysis_dependencies(api_, &printer_state_);
    }

    // Update print controller's API reference
    if (print_controller_) {
        print_controller_->set_api(api_);
    }

    // Note: Don't auto-refresh here - WebSocket may not be connected yet.
    // refresh_files() has a connection check that will silently return if not connected.
    // Files will be loaded lazily via on_activate() when user navigates to this panel.
    // helix_print plugin check happens in connection observer (after connection established)
    if (api_ && panel_initialized_) {
        spdlog::debug("[{}] API set, files will load on first view", get_name());
        refresh_files(); // Will early-return if not connected
    }

    // Register for file list change notifications from Moonraker
    // This handles external uploads (OrcaSlicer, Mainsail, etc.) and file operations
    if (api_) {
        filelist_handler_name_ =
            "print_select_filelist_" + std::to_string(reinterpret_cast<uintptr_t>(this));
        auto* self = this;
        api_->register_method_callback(
            "notify_filelist_changed", filelist_handler_name_,
            [self, tok = object_lifetime_.token()](const json& msg) {
                // Action + path only, never the raw payload. The full dump ran
                // ~344 bytes a line, and an AFC printer fires this constantly
                // (AFC rewrites AFC/AFC.var.unit on every SET_* command), so on
                // one debug bundle it burned 97 KB of a ring that has to hold
                // the whole session. Nothing downstream reads the other fields.
                // Every field here is declared a string by Moonraker and may
                // still arrive as JSON null; nlohmann's value(key, default)
                // returns the default only for an ABSENT key and throws on a
                // present null. The client catches per callback, so one such
                // frame would cost the panel the whole notification - which is
                // the stale listing this filter exists to avoid.
                std::string action = "?";
                std::string root;
                std::string path;
                std::string source_root;
                std::string source_path;
                if (const json* p = helix::json_util::notification_payload(msg)) {
                    action = helix::json_util::safe_string(*p, "action", "?");
                    const auto item_it = p->find("item");
                    if (item_it != p->end() && item_it->is_object()) {
                        root = helix::json_util::safe_string(*item_it, "root");
                        path = root + ":" + helix::json_util::safe_string(*item_it, "path");
                    }
                    // `item` is the operation's destination; a move out of
                    // gcodes reports a foreign item root with the gcodes
                    // origin here.
                    const auto source_it = p->find("source_item");
                    if (source_it != p->end() && source_it->is_object()) {
                        source_root = helix::json_util::safe_string(*source_it, "root");
                        source_path =
                            source_root + ":" + helix::json_util::safe_string(*source_it, "path");
                    }
                }

                // A move's `path` names where the file landed, so logging it
                // alone makes an admitted move read like a filter bug in the
                // next debug bundle. Name the origin beside it.
                const std::string described =
                    source_path.empty() ? path : source_path + " -> " + path;

                // Roots other than "gcodes" cannot change this list, and the
                // config root churns constantly on an AFC printer. Log those at
                // debug so the ring still shows they arrived without one line
                // per 10 s of print time.
                if (!helix::json_util::filelist_change_affects_gcodes(root, source_root)) {
                    spdlog::debug("[{}] notify_filelist_changed: {} {} (other root, ignored)",
                                  self->get_name(), action, described);
                    return;
                }
                spdlog::info("[{}] notify_filelist_changed: {} {}", self->get_name(), action,
                             described);

                // Everything below reads panel state, so it runs on the main thread.
                tok.defer("PrintSelectPanel::filelist_changed", [self]() {
                    // Only the printer source lists these files, not USB
                    if (self->usb_source_ && self->usb_source_->is_usb_active()) {
                        return;
                    }
                    // If detail view is open, just mark that files changed - will refresh on
                    // return
                    if (self->detail_view_open_) {
                        self->files_changed_while_detail_open_ = true;
                        spdlog::debug(
                            "[{}] Files changed while detail view open, deferring refresh",
                            self->get_name());
                        return;
                    }
                    if (!self->panel_ || !lv_obj_is_valid(self->panel_)) {
                        return;
                    }
                    spdlog::debug("[{}] Refreshing file list due to external change",
                                  self->get_name());
                    self->refresh_files();
                });
            });
        spdlog::debug("[{}] Registered for notify_filelist_changed notifications", get_name());
    }

    // Create periodic polling timer as fallback for missed WebSocket notifications (issue #33)
    // Some hardware (e.g. CB1) may not reliably deliver notify_filelist_changed.
    // Timer starts paused — on_activate()/on_deactivate() control its lifecycle.
    if (api_ && !file_poll_timer_) {
        auto* self = this;
        file_poll_timer_ = lv_timer_create(
            [](lv_timer_t* timer) {
                auto* panel = static_cast<PrintSelectPanel*>(lv_timer_get_user_data(timer));
                if (!panel->panel_ || !lv_obj_is_valid(panel->panel_)) {
                    return;
                }
                bool is_usb_active = panel->usb_source_ && panel->usb_source_->is_usb_active();
                if (!is_usb_active) {
                    spdlog::trace("[{}] Polling fallback: refreshing file list (current_count={})",
                                  panel->get_name(), panel->file_list_.size());
                    panel->refresh_files();
                }
            },
            kFilePollIntervalMs, self);
        lv_timer_pause(file_poll_timer_);
        spdlog::debug("[{}] Created file list polling timer ({}ms, paused)", get_name(),
                      kFilePollIntervalMs);
    }
}

void PrintSelectPanel::check_moonraker_usb_symlink() {
    if (!api_ || !usb_source_) {
        return;
    }

    spdlog::trace("[{}] Checking if Moonraker has USB symlink access...", get_name());

    // Query Moonraker for files in the "usb" directory
    // If it exists and has files, Klipper's mod has created a symlink
    auto* self = this;
    api_->files().list_files(
        "gcodes", "usb", false,
        [self](const std::vector<FileInfo>& files) {
            // Validate that returned files actually live under usb/ — Moonraker may
            // return the root gcodes listing instead of 404 when usb/ doesn't exist (#610)
            bool has_usb_files = false;
            for (const auto& f : files) {
                if (f.path.find("usb/") == 0) {
                    has_usb_files = true;
                    break;
                }
            }

            if (has_usb_files) {
                spdlog::info("[{}] Moonraker has USB symlink access ({} files) - hiding USB tab",
                             self->get_name(), files.size());
                if (self->usb_source_) {
                    self->usb_source_->set_moonraker_has_usb_access(true);
                }
            } else {
                spdlog::debug("[{}] Moonraker returned {} files but none under usb/ - no symlink",
                              self->get_name(), files.size());
            }
        },
        [self](const MoonrakerError& error) {
            // 404 or error means no symlink - USB tab should be available
            spdlog::debug("[{}] No Moonraker USB symlink detected ({})", self->get_name(),
                          error.message);
            // usb_source_ will show USB tab when drive is inserted
        });
}

void PrintSelectPanel::repopulate() {
    // The rebuilt card/list views start empty, and a refresh returning the same
    // listing skips repopulation, so re-render the list already held (#1616).
    if (current_view_mode_ == PrintSelectViewMode::LIST) {
        helix::ui::icon::set_source(view_toggle_icon_, "grid_view");
    }
    populate_current_view();
    update_sort_indicators();
    update_empty_state();
}

void PrintSelectPanel::on_activate() {
#if defined(HELIX_PLATFORM_ESP32)
    esp_kept_for_detail_ = false;
    // Back from the detail view: its image goes, its card keeps its own.
    release_esp_detail_thumbnail();
#endif
    // "Print Last" flow: suppress panel flash while detail view is pending/open
    if (return_to_home_on_close_) {
        bool detail_open = detail_view_ && detail_view_->is_visible();
        bool pending = !pending_file_selection_.empty();

        if ((detail_open || pending) && ++return_home_activation_count_ <= 3) {
            // Hide panel content to prevent flash while detail view is pending/open
            if (panel_) {
                lv_obj_set_style_opa(panel_, LV_OPA_0, 0);
            }
            spdlog::debug(
                "[{}] Print Last flow: hiding panel (detail_open={}, pending={}, count={})",
                get_name(), detail_open, pending, return_home_activation_count_);
        } else {
            // Detail view closed OR safety timeout — restore opacity and go home
            if (return_home_activation_count_ > 3) {
                spdlog::warn("[{}] Print Last flow: safety timeout after {} activations",
                             get_name(), return_home_activation_count_);
                pending_file_selection_.clear();
            }
            if (panel_) {
                lv_obj_set_style_opa(panel_, LV_OPA_100, 0);
            }
            return_to_home_on_close_ = false;
            return_home_activation_count_ = 0;
            spdlog::info("[{}] Returning to home panel (Print Last flow)", get_name());
            helix::nav::set_active(PanelId::Home);
            return;
        }
    }

    // The per-file badges aggregate every job the printer has ever run, so this
    // is the one consumer that needs the whole list. ensure_loaded(), not
    // fetch(): fetch() means "the cached list is wrong", so calling it while a
    // request is already out queues a second identical one.
    if (auto* history_manager = get_print_history_manager()) {
        history_manager->ensure_loaded(HistoryScope::COMPLETE);
    }

    // On first activation: skip refresh if files already loaded (connection observer did it)
    // On subsequent activations: refresh to pick up external changes
    bool is_usb_active = usb_source_ && usb_source_->is_usb_active();

    spdlog::debug(
        "[{}] on_activate called (first_activation={}, file_count={}, usb_active={}, api={}, "
        "was_deactivated={}, files_changed_while_detail={})",
        get_name(), first_activation_, file_list_.size(), is_usb_active, (api_ != nullptr),
        was_deactivated_, files_changed_while_detail_open_);

    // ALWAYS resume polling while panel is visible (must be before early returns)
    if (file_poll_timer_) {
        lv_timer_resume(file_poll_timer_);
        lv_timer_reset(file_poll_timer_); // Reset so first poll is a full interval from now
        spdlog::trace("[{}] File list polling resumed", get_name());
    }

    // Only skip refresh when returning from detail view within the same panel
    // and no files changed while it was open. If the panel was fully deactivated
    // (user navigated to another panel), always refresh to pick up external uploads.
    if (!first_activation_ && !file_list_.empty() && !was_deactivated_ &&
        !files_changed_while_detail_open_) {
        spdlog::debug("[{}] Returning from detail view, no file changes - skipping refresh",
                      get_name());
        files_changed_while_detail_open_ = false;
        return;
    }

    // Reset flags after checking
    files_changed_while_detail_open_ = false;
    was_deactivated_ = false;

    first_activation_ = false;

    // A card is slow to build on small hardware: build the first screen's
    // while the listing is on its way, not all at once inside its fill.
    if (current_view_mode_ == PrintSelectViewMode::CARD && card_view_ && card_view_container_) {
        card_view_->prebuild(calculate_card_dimensions(),
                             file_list_loaded_ ? file_list_.size() : SIZE_MAX);
    }

    if (!is_usb_active && api_) {
        // Printer (Moonraker) source — always refresh to pick up external uploads
        spdlog::debug("[{}] Panel activated, refreshing file list", get_name());
        // Give any files with missing thumbnails one retry this visit. Handles the
        // case where Moonraker's metadata extraction failed transiently on upload
        // (JSON-RPC -32601) and later recovered — without this, metadata_fetched
        // stays true forever and the card shows the placeholder permanently.
        retry_missing_thumbnails_on_refresh_ = true;
        refresh_files();
    } else if (is_usb_active) {
        // USB source
        spdlog::debug("[{}] Panel activated, refreshing USB file list", get_name());
        if (usb_source_) {
            usb_source_->refresh_files();
        }
    }
}

void PrintSelectPanel::on_deactivating(DeactivateReason) {
#if defined(HELIX_PLATFORM_ESP32)
    // Leaving the panel frees the card thumbnails and their slots. The detail
    // view being pushed over it keeps the window's for the way back. A second
    // deactivate with no activate between is a navbar switch away from that
    // detail view, and frees them.
    const bool detail_opening =
        !esp_kept_for_detail_ && detail_view_open_ && !(detail_view_ && detail_view_->is_visible());
    esp_kept_for_detail_ = detail_opening;
    if (!detail_opening) {
        release_esp_card_thumbnails();
    }
#endif
    // Restore opacity if we were in "Print Last" pass-through mode
    if (return_to_home_on_close_) {
        if (panel_) {
            lv_obj_set_style_opa(panel_, LV_OPA_100, 0);
        }
        return_to_home_on_close_ = false;
        return_home_activation_count_ = 0;
    }

    // A navbar switch already closes the overlay (NavigationManager tears it down
    // before calling this), so is_visible() is false and clearing the flag is enough.
    // A rebuild() calls on_deactivating() directly with no stack teardown, so a still-open
    // overlay needs an explicit hide_detail_view()/go_back() here; gating on is_visible()
    // keeps that from popping the wrong panel_stack_ entry in the navbar case.
    if (detail_view_open_) {
        if (detail_view_ && detail_view_->is_visible()) {
            hide_detail_view();
            spdlog::debug("[{}] Closed still-open detail view on deactivate", get_name());
        } else {
            detail_view_open_ = false;
            spdlog::debug("[{}] Cleared detail_view_open_ on deactivate", get_name());
        }
    }

    // A pending queued start the user never confirmed with a Print tap is
    // abandoned by leaving: a later visit's on_files_ready would otherwise
    // reopen the file unasked. One that DID start is removal bookkeeping and
    // survives to finish_pending_queued_job(). Opening the detail view itself
    // deactivates this panel (push_overlay covers it), and that deactivation
    // is mid-open, not a leave — the overlay flag is what tells them apart.
    // Leaving stops the archive reads; opening the detail view over the list
    // is not leaving.
    if (!NavigationManager::instance().main_panel_deactivated_for_overlay()) {
        cancel_archive_reads();
    }

    if (pending_queued_start_ && !pending_queued_start_->start_attempted &&
        !NavigationManager::instance().main_panel_deactivated_for_overlay()) {
        pending_queued_start_.reset();
        spdlog::debug("[{}] Discarded unconfirmed pending queued start on deactivate", get_name());
    }

    if (card_view_) {
        card_view_->stop_prebuild();
    }

    // Mark that the panel was fully deactivated so on_activate() knows to refresh
    was_deactivated_ = true;

    // Pause file list polling while panel is hidden — no point polling when not visible
    if (file_poll_timer_) {
        lv_timer_pause(file_poll_timer_);
        spdlog::trace("[{}] File list polling paused", get_name());
    }
}

void PrintSelectPanel::navigate_to_directory(const std::string& dirname) {
    hide_context_banner();

    // Increment generation counter to invalidate in-flight metadata callbacks
    cancel_archive_reads();
    uint32_t gen = ++nav_generation_;
    spdlog::debug("[{}] Navigation generation incremented to {} (entering {})", get_name(), gen,
                  dirname);

    path_navigator_.navigate_to(dirname);
    current_path_ = path_navigator_.current_path();

    spdlog::info("[{}] Navigating to directory: {}", get_name(), current_path_);
    refresh_files();
}

void PrintSelectPanel::navigate_up() {
    if (path_navigator_.is_at_root()) {
        spdlog::debug("[{}] Already at root, cannot navigate up", get_name());
        return;
    }

    // Increment generation counter to invalidate in-flight metadata callbacks
    cancel_archive_reads();
    uint32_t gen = ++nav_generation_;
    spdlog::debug("[{}] Navigation generation incremented to {} (going up)", get_name(), gen);

    path_navigator_.navigate_up();
    current_path_ = path_navigator_.current_path();

    spdlog::info("[{}] Navigating up to: {}", get_name(),
                 current_path_.empty() ? "/" : current_path_);
    refresh_files();
}

void PrintSelectPanel::set_selected_file(const char* filename, const char* thumbnail_src,
                                         const char* print_time, const char* filament_weight,
                                         const char* layer_count, const char* print_height,
                                         const char* layer_height, const char* filament_type) {
    create_detail_view();
    lv_subject_copy_string(&selected_filename_subject_, filename);
    update_plate_stepper();

    // Display filename strips .gcode extension for cleaner UI
    std::string display_name = strip_gcode_extension(filename);
    lv_subject_copy_string(&selected_display_filename_subject_, display_name.c_str());

    // Card thumbnail uses POINTER subject - copy to buffer then update pointer
    // This is the pre-scaled .bin for fast card rendering
    strncpy(selected_thumbnail_buffer_, thumbnail_src, sizeof(selected_thumbnail_buffer_) - 1);
    selected_thumbnail_buffer_[sizeof(selected_thumbnail_buffer_) - 1] = '\0';
    lv_subject_set_pointer(&selected_thumbnail_subject_, selected_thumbnail_buffer_);

    // Detail view thumbnail source: the pre-scaled card .bin (thumbnail_src), the
    // exact image the file-browser card renders successfully. The full-res PNG is
    // not offered in its place: it may have been evicted while the .bin survives,
    // or fail to decode at the large detail size on memory-constrained 2D-only
    // devices (Snapmaker U1, AD5M), where the preview is the only render and a
    // failed decode shows nothing at all. Without a .bin the placeholder shows.
    const bool have_bin = thumbnail_src && thumbnail_src[0] != '\0' &&
                          !helix::ui::PrintSelectCardView::is_placeholder_thumbnail(thumbnail_src);
    strncpy(selected_detail_thumbnail_buffer_, have_bin ? thumbnail_src : "",
            sizeof(selected_detail_thumbnail_buffer_) - 1);
    selected_detail_thumbnail_buffer_[sizeof(selected_detail_thumbnail_buffer_) - 1] = '\0';
    // Publish nullptr for the no-thumbnail sentinel: an empty buffer is misread by
    // LVGL as a VARIABLE image source and warns/fails to decode (#990).
    lv_subject_set_pointer(&selected_detail_thumbnail_subject_,
                           thumbnail_subject_value(selected_detail_thumbnail_buffer_));
    bool has_image = have_bin;
#if defined(HELIX_PLATFORM_ESP32)
    // No disk cache here: the card's decoded image is the only one there is.
    has_image = has_image || show_esp_detail_thumbnail(filename);
    if (!has_image) {
        release_esp_detail_thumbnail();
    }
#endif
    // The placeholder glyph and the gradient behind the image bind to this in
    // print_file_detail.xml, so a detail view rebuilt after it was freed on close
    // shows the same thing as one that was already up.
    lv_subject_set_int(&selected_has_thumbnail_subject_, has_image ? 1 : 0);

    lv_subject_copy_string(&selected_print_time_subject_, print_time);
    lv_subject_copy_string(&selected_filament_weight_subject_, filament_weight);
    lv_subject_copy_string(&selected_layer_count_subject_, layer_count);
    lv_subject_copy_string(&selected_print_height_subject_, print_height);
    lv_subject_copy_string(&selected_layer_height_subject_, layer_height ? layer_height : "");
    lv_subject_copy_string(&selected_filament_type_subject_, filament_type ? filament_type : "");
    apply_plate_stats_to_detail();
    // The open detail view knows which tools the print uses; its text wins.
    if (detail_view_ && detail_view_->is_visible()) {
        detail_view_->publish_material_text();
    }

    spdlog::info("[{}] Selected file: {}", get_name(), filename);
}

void PrintSelectPanel::apply_plate_stats_to_detail() {
    const auto it = std::find_if(file_list_.begin(), file_list_.end(), [this](const auto& f) {
        return !f.is_dir && f.filename == selected_filename_buffer_;
    });
    if (it == file_list_.end() || !it->archive ||
        !print_3mf::user_picks_plate(it->printer_reads()) || offered_plates(*it).size() < 2) {
        return;
    }
    const auto* plate = three_mf::find_plate(*it->archive, it->archive_plate);
    if (!plate) {
        return;
    }
    // The list card adds up every plate; the detail view is about the one shown.
    const FileMetadata meta = three_mf::plate_file_metadata(*plate);
    const std::string time =
        format_print_time(card_total_minutes(static_cast<int>(meta.estimated_time / 60.0)));
    const std::string weight =
        format_filament_weight(static_cast<float>(meta.filament_weight_total));
    lv_subject_copy_string(&selected_print_time_subject_, time.c_str());
    lv_subject_copy_string(&selected_filament_weight_subject_, weight.c_str());
    lv_subject_copy_string(&selected_filament_type_subject_, it->filament_type.c_str());
}

void PrintSelectPanel::fill_missing_from_archive(size_t i) {
    if (i >= file_list_.size() || !file_list_[i].archive) {
        return;
    }
    PrintFileData& f = file_list_[i];
    const auto* plate = three_mf::find_plate(*f.archive, f.archive_plate);
    if (!plate || !plate->has_info) {
        return;
    }
    const FileMetadata meta = three_mf::archive_file_metadata(*f.archive, *plate);
    bool filled = false;
    if (f.print_time_minutes == 0 && meta.estimated_time > 0) {
        f.print_time_minutes = static_cast<int>(meta.estimated_time / 60.0);
        f.print_time_str = format_print_time(card_total_minutes(f.print_time_minutes));
        filled = true;
    }
    if (f.filament_grams <= 0.0f && meta.filament_weight_total > 0) {
        f.filament_grams = static_cast<float>(meta.filament_weight_total);
        f.filament_str = format_filament_weight(f.filament_grams);
        filled = true;
    }
    if (f.filament_types.empty() && !meta.filament_type.empty()) {
        f.filament_types = helix::split_filament_types(meta.filament_type);
        f.filament_type = f.filament_types.front();
        filled = true;
    }
    if (f.filament_colors.empty() && !meta.filament_colors.empty()) {
        f.filament_colors = meta.filament_colors;
        filled = true;
    }
    if (!filled) {
        return;
    }
    spdlog::debug("[{}] Filled {}'s missing stats from its archive", get_name(), f.filename);
    schedule_view_refresh();
    if (f.filename == selected_filename_buffer_) {
        show_file_in_detail(f);
    }
}

void PrintSelectPanel::show_detail_view() {
#if defined(HELIX_PLATFORM_ESP32)
    // The detail view builds its buffers as it opens, from the PSRAM kept
    // off-screen card thumbnails hold; the window's stay for the way back.
    sync_esp_thumbnails(esp_window_first_, esp_window_end_, /*keep_off_screen=*/false);
#endif
    create_detail_view();
    // Track that detail view is open (for smart refresh skip on return)
    detail_view_open_ = true;
    files_changed_while_detail_open_ = false;

    if (detail_view_) {
        // A queued start for exactly this file hands its saved states to the
        // rows on every show while it is pending — a failed start re-shows
        // the view after the rows were reset to defaults. Any other file
        // discards the pending start: its saved options belong to its own
        // render, and the job stays queued for its own row tap.
        if (pending_queued_start_) {
            if (pending_queued_start_->filename == composed_selected_filename()) {
                detail_view_->seed_option_states(pending_queued_start_->saved);
                pending_queued_start_->start_attempted = false;
            } else {
                pending_queued_start_.reset();
            }
        }

        std::string filename(selected_filename_buffer_);
        detail_view_->show(filename, current_path_, selected_filament_type_,
                           selected_filament_colors_, selected_filament_materials_,
                           selected_file_size_bytes_, selected_modified_timestamp_,
                           selected_gcode_end_byte_, selected_local_path_);
        // Update history status display in detail view
        detail_view_->update_history_status(selected_history_status_, selected_success_count_);
        const auto shown = std::find_if(file_list_.begin(), file_list_.end(), [&](const auto& f) {
            return !f.is_dir && f.filename == filename;
        });
        if (shown != file_list_.end()) {
            show_archive_tools_in_detail(*shown);
        }
    }
}

void PrintSelectPanel::forward_sliced_colors_toggle(bool checked) {
    if (detail_view_) {
        detail_view_->set_prefer_sliced_colors(checked);
    }
}

void PrintSelectPanel::toggle_detail_exclude_mode() {
    if (detail_view_) {
        detail_view_->toggle_exclude_mode();
    }
}

void PrintSelectPanel::discard_pending_queued_start_on_back_out() {
    // The start pipeline closes the view mid-start (a failed start re-shows
    // it); that close must not cancel the bookkeeping that removes the job
    // on success. The filename match keeps an unrelated view's close from
    // dropping a pending start whose file has not opened yet.
    if (pending_queued_start_ && !pending_queued_start_->start_attempted &&
        pending_queued_start_->filename == composed_selected_filename()) {
        pending_queued_start_.reset();
    }
}

void PrintSelectPanel::hide_detail_view() {
    // Clear detail view open flag (on_activate will check files_changed_while_detail_open_)
    detail_view_open_ = false;

    discard_pending_queued_start_on_back_out();

    if (detail_view_) {
        // hide() pops the overlay via go_back(), and its only guard is
        // overlay_root_ existing — which setup() creates eagerly. Calling it
        // when the overlay was never pushed (a long-press delete never opens
        // the detail view) pops panel_stack_.back() instead: for a main-panel
        // stack that is this panel itself, and go_back()'s empty-stack
        // fallback lands on Home. is_visible() is driven by NavigationManager
        // push/pop, the same gate on_deactivate() uses for its rebuild-path
        // close.
        if (detail_view_->is_visible()) {
            detail_view_->hide();
        }
    }
#if defined(HELIX_PLATFORM_ESP32)
    // After the hide, so the closing view does not flash the placeholder.
    release_esp_detail_thumbnail();
#endif
}

void PrintSelectPanel::show_delete_confirmation() {
    create_detail_view();
    if (!detail_view_) {
        spdlog::warn("[{}] Cannot show delete confirmation: detail_view_ not initialized",
                     get_name());
        return;
    }
    // A USB file has no Moonraker path to delete.
    if (!selected_local_path_.empty()) {
        spdlog::debug("[{}] Delete refused for USB file {}", get_name(), selected_local_path_);
        return;
    }
    std::string filename(selected_filename_buffer_);
    detail_view_->show_delete_confirmation(filename);
}

void PrintSelectPanel::set_print_status_panel(lv_obj_t* panel) {
    print_status_panel_widget_ = panel;
    spdlog::trace("[{}] Print status panel reference set", get_name());
}

// ============================================================================
// Internal Methods
// ============================================================================

CardDimensions PrintSelectPanel::calculate_card_dimensions() {
    // Card thumbnails are pre-scaled to a fixed .bin size, so the processor has to know
    // how big a card really is — its own resolution ladder guessed too large and LVGL
    // cropped the art (#1208). Publish on every exit path, including the fallbacks.
    auto publish = [](const CardDimensions& d) {
        helix::ThumbnailProcessor::set_card_size_hint(d.card_width, d.card_height);
        return d;
    };

    if (!card_view_container_) {
        spdlog::error("[{}] Cannot calculate dimensions: container is null", get_name());
        return publish({4, 2, kCardMinWidth, kCardDefaultHeight});
    }

    // Read gap from container's XML-defined style (respects design tokens)
    // Note: style_pad_gap in XML sets both pad_row and pad_column; we read pad_column for width
    // calc
    int card_gap = lv_obj_get_style_pad_column(card_view_container_, LV_PART_MAIN);
    // The container's own content box already excludes the header, the context
    // banner and its padding, whichever of them is showing.
    lv_obj_update_layout(card_view_container_);
    lv_coord_t container_width = lv_obj_get_content_width(card_view_container_);
    lv_coord_t available_height = lv_obj_get_content_height(card_view_container_);
    sized_for_w_ = container_width;
    sized_for_h_ = available_height;
    spdlog::trace("[{}] Card container content height: {}px", get_name(), available_height);

    CardDimensions dims;

    // Determine optimal number of rows based on available height
    dims.num_rows = (available_height >= kRowCount3MinHeight) ? 3 : 2;

    // Calculate card height based on rows
    // Each row takes card_height + gap (LVGL flex adds gap after each row)
    // Reserve a small bottom margin, then divide remaining height by num_rows
    int bottom_margin = card_gap / 2;
    int row_height = (available_height - bottom_margin) / dims.num_rows;
    dims.card_height = row_height - card_gap;

    int total_row_gaps = dims.num_rows * card_gap;
    int total_used = (dims.num_rows * dims.card_height) + total_row_gaps;
    spdlog::trace("[{}] Card height: row_height={} - gap={} = {}, total_used={}, remainder={}",
                  get_name(), row_height, card_gap, dims.card_height, total_used,
                  available_height - total_used);

    // Pick the column count whose card width lands nearest the size the card component
    // was designed for, rather than the count that fits the most columns.
    int best_cols = choose_card_columns(container_width, card_gap);
    if (best_cols > 0) {
        dims.num_columns = best_cols;
        dims.card_width = card_width_for_columns(container_width, card_gap, best_cols);

        spdlog::trace("[{}] Calculated card layout: {} rows x {} columns, card={}x{}", get_name(),
                      dims.num_rows, dims.num_columns, dims.card_width, dims.card_height);
        return publish(dims);
    }

    // Fallback
    dims.num_columns = container_width / (kCardMinWidth + card_gap);
    if (dims.num_columns < 1)
        dims.num_columns = 1;
    dims.card_width = kCardMinWidth;

    spdlog::warn("[{}] No optimal card layout found, using fallback: {} columns", get_name(),
                 dims.num_columns);
    return publish(dims);
}

void PrintSelectPanel::schedule_view_refresh() {
    object_lifetime_.defer("PrintSelectPanel::schedule_view_refresh", [this]() {
        auto* self = this;

        // Guard against async callback firing after display destruction
        if (!self->panel_ || !lv_obj_is_valid(self->panel_)) {
            return;
        }

        // If a timer is already pending, reset it (debounce)
        if (self->refresh_timer_) {
            lv_timer_reset(self->refresh_timer_);
            return;
        }

        // Create a one-shot timer to refresh views after debounce period
        self->refresh_timer_ = lv_timer_create(
            [](lv_timer_t* timer) {
                auto* panel = static_cast<PrintSelectPanel*>(lv_timer_get_user_data(timer));
                panel->refresh_timer_ = nullptr; // Clear before callback (timer auto-deletes)

                // Guard against timer firing after display destruction
                if (!panel->panel_ || !lv_obj_is_valid(panel->panel_)) {
                    return;
                }

                spdlog::trace("[{}] Debounced metadata refresh - updating visible cards only",
                              panel->get_name());

                // Only refresh CONTENT of currently visible cards - don't reset
                // spacers/positions This prevents flashing when metadata/thumbnails arrive
                // asynchronously
                panel->refresh_visible_content();
            },
            kRefreshDebounceMs, self);

        // Make it a one-shot timer
        lv_timer_set_repeat_count(self->refresh_timer_, 1);
    });
}

void PrintSelectPanel::refresh_visible_content() {
    // Refresh content of currently visible cards without resetting positions
    // Delegates to extracted view modules
    if (card_view_ && card_view_->is_initialized()) {
        CardDimensions dims = calculate_card_dimensions();
        card_view_->refresh_content(file_list_, dims);
    }

    if (list_view_ && list_view_->is_initialized()) {
        list_view_->refresh_content(file_list_);
    }
}

void PrintSelectPanel::handle_scroll(lv_obj_t* container) {
    // Delegate to extracted view modules (they trigger metadata fetch via callback)
    if (container == card_view_container_ && card_view_) {
        CardDimensions dims = calculate_card_dimensions();
        card_view_->update_visible(file_list_, dims);
    } else if (container == list_rows_container_ && list_view_) {
        list_view_->update_visible(file_list_);
    }
}

void PrintSelectPanel::populate_card_view(bool preserve_scroll) {
    if (!card_view_ || !card_view_container_)
        return;

    spdlog::trace("[{}] populate_card_view() with {} files (virtualized, preserve_scroll={})",
                  get_name(), file_list_.size(), preserve_scroll);

    // Delegate to extracted card view module
    CardDimensions dims = calculate_card_dimensions();
    card_view_->populate(file_list_, dims, preserve_scroll);

    spdlog::trace("[{}] Card view populated with {} files", get_name(), file_list_.size());
}

void PrintSelectPanel::animate_view_entrance(lv_obj_t* container) {
    if (!container)
        return;

    // Skip animation if disabled - show container in final state
    if (!DisplaySettingsManager::instance().get_animations_enabled()) {
        lv_obj_set_style_opa(container, LV_OPA_COVER, LV_PART_MAIN);
        spdlog::debug("[{}] Animations disabled - showing view instantly", get_name());
        return;
    }

    // Animation constants for view transition
    constexpr int32_t kFadeDurationMs = 150;

    // Start container transparent
    lv_obj_set_style_opa(container, LV_OPA_TRANSP, LV_PART_MAIN);

    // Fade in animation
    lv_anim_t fade_anim;
    lv_anim_init(&fade_anim);
    lv_anim_set_var(&fade_anim, container);
    lv_anim_set_values(&fade_anim, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_duration(&fade_anim, kFadeDurationMs);
    lv_anim_set_path_cb(&fade_anim, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&fade_anim, [](void* obj, int32_t value) {
        lv_obj_set_style_opa(static_cast<lv_obj_t*>(obj), static_cast<lv_opa_t>(value),
                             LV_PART_MAIN);
    });
    lv_anim_start(&fade_anim);

    spdlog::debug("[{}] View entrance animation started", get_name());
}

void PrintSelectPanel::populate_list_view(bool preserve_scroll) {
    if (!list_view_ || !list_rows_container_)
        return;

    spdlog::debug("[{}] populate_list_view() with {} files (virtualized, preserve_scroll={})",
                  get_name(), file_list_.size(), preserve_scroll);

    // Delegate to extracted list view module
    list_view_->populate(file_list_, preserve_scroll);

    // Trigger entrance animation for newly visible rows (skip if preserving scroll)
    if (!preserve_scroll) {
        list_view_->animate_entrance();
    }

    spdlog::debug("[{}] List view populated with {} files", get_name(), file_list_.size());
}

void PrintSelectPanel::populate_current_view(bool preserve_scroll) {
    if (current_view_mode_ == PrintSelectViewMode::CARD) {
        populate_card_view(preserve_scroll);
    } else {
        populate_list_view(preserve_scroll);
    }
}

void PrintSelectPanel::apply_sort() {
    file_sorter_.apply_sort(file_list_);
}

void PrintSelectPanel::merge_history_into_file_list() {
    auto* history_manager = get_print_history_manager();
    if (!history_manager) {
        spdlog::debug("[{}] No PrintHistoryManager available, skipping history merge", get_name());
        return;
    }

    // No load is triggered here. This runs from the file-list refresh, which
    // fires at startup and every five seconds whether or not the panel is on
    // screen, and the whole-history load these badges need is the most
    // expensive request the app makes. on_activate() asks for it; until it
    // lands the merge simply finds no stats, and the history observer
    // re-merges when it does.

    // Get currently printing filename (if any)
    std::string current_print_filename;
    // RAW_PRINT_STATE_OK: gates on print_filename's VALIDITY, not on ownership:
    // reset_for_new_print() deliberately does NOT clear that field, so during a
    // preparing window it still holds the PREVIOUS job. Widening this would
    // badge the wrong file rather than none. Badging the committed file would
    // mean reading preparing_job() instead, which is a feature, not this fold.
    auto print_state = printer_state_.print_state().get_print_job_state();
    if (printer_has_job(print_state)) {
        if (auto* filename_subject = printer_state_.print_state().get_print_filename_subject()) {
            if (const char* filename = lv_subject_get_string(filename_subject);
                filename && filename[0] != '\0') {
                current_print_filename =
                    helix::ui::PrintSelectHistoryIntegration::extract_basename(filename);
            }
        }
    }

    // Delegate to history integration module
    helix::ui::PrintSelectHistoryIntegration::merge_history_into_files(
        file_list_, history_manager->get_filename_stats(), current_print_filename);

    spdlog::trace("[{}] Merged history status for {} files", get_name(), file_list_.size());
}

void PrintSelectPanel::update_empty_state() {
    if (!empty_state_container_)
        return;

    bool is_empty = file_list_.empty();

    if (is_empty) {
        lv_obj_remove_flag(empty_state_container_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(card_view_container_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(list_view_container_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(empty_state_container_, LV_OBJ_FLAG_HIDDEN);

        if (current_view_mode_ == PrintSelectViewMode::CARD) {
            lv_obj_remove_flag(card_view_container_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(list_view_container_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(card_view_container_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(list_view_container_, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void PrintSelectPanel::update_print_button_state() {
    // Gather the decision inputs and let the pure view function decide; XML
    // bindings turn the subjects into button state, label and card visibility.
    helix::ui::PrintSelectButtonInputs inputs;
    inputs.machine_busy = job_holds_machine(printer_state_.print_state().get_print_lifecycle());
    inputs.print_start_committed = printer_state_.print_state().is_print_in_progress();
    inputs.job_queue_available = printer_state_.is_job_queue_available();
    inputs.queue_add_in_flight = queue_add_in_flight_;
    if (detail_view_) {
        if (auto* prep_mgr = detail_view_->get_prep_manager()) {
            inputs.macro_analysis_running = prep_mgr->is_macro_analysis_in_progress();
        }
        inputs.file_check_pending = detail_view_->file_check_pending();
    }

    const auto view = helix::ui::compute_print_select_button_view(inputs);
    const bool queue_mode = view.mode == helix::ui::PrintSelectButtonMode::Queue;
    const bool enabled = view.blocked_reason[0] == '\0';
    const bool queue_busy = queue_mode && view.blocked_reason[0] != '\0';

    print_button_mode_ = view.mode;
    lv_subject_copy_string(&button_label_subject_,
                           queue_mode ? lv_tr("Add to Queue") : lv_tr("Print"));
    // The queue operation's clock icon, the one the job queue surfaces use;
    // the printer icon stays for a direct start.
    lv_subject_copy_string(&button_icon_subject_, queue_mode ? "progress_clock" : "print");
    // Queue mode's own caption is contextual (in flight, or waiting for the
    // current print) rather than a block, so it is mapped here; the pure
    // function's reason only decides enabled/disabled for it.
    lv_subject_copy_string(&blocked_reason_subject_, queue_busy ? lv_tr("Adding to queue...")
                                                     : queue_mode
                                                         ? lv_tr("Starts after the current print")
                                                         : lv_tr(view.blocked_reason));

    const int new_value = enabled ? 1 : 0;
    // Only update if value changed (avoid unnecessary subject notifications)
    if (lv_subject_get_int(&can_print_subject_) != new_value) {
        lv_subject_set_int(&can_print_subject_, new_value);
        spdlog::trace("[{}] Print button {} (mode={}, can_start_new_print={})", get_name(),
                      enabled ? "enabled" : "disabled", queue_mode ? "queue" : "print", enabled);
    }
    lv_subject_set_int(&button_mode_subject_, static_cast<int>(view.mode));
}

void PrintSelectPanel::update_sort_indicators() {
    const char* header_names[] = {"header_filename", "header_size", "header_modified",
                                  "header_print_time"};
    PrintSelectSortColumn columns[] = {PrintSelectSortColumn::FILENAME, PrintSelectSortColumn::SIZE,
                                       PrintSelectSortColumn::MODIFIED,
                                       PrintSelectSortColumn::PRINT_TIME};

    // Animation constants for sort indicator transition
    constexpr int32_t kFadeDurationMs = 200;

    // Check if animations are enabled
    bool animations_enabled = DisplaySettingsManager::instance().get_animations_enabled();

    // Helper lambda for animated show/hide with crossfade
    auto animate_icon_visibility = [animations_enabled](lv_obj_t* icon, bool show) {
        if (!icon)
            return;

        if (show) {
            // Show icon
            lv_obj_remove_flag(icon, LV_OBJ_FLAG_HIDDEN);

            if (!animations_enabled) {
                // Instant show
                lv_obj_set_style_opa(icon, LV_OPA_COVER, LV_PART_MAIN);
                return;
            }

            // Show with fade in
            lv_obj_set_style_opa(icon, LV_OPA_TRANSP, LV_PART_MAIN);

            lv_anim_t fade_in;
            lv_anim_init(&fade_in);
            lv_anim_set_var(&fade_in, icon);
            lv_anim_set_values(&fade_in, LV_OPA_TRANSP, LV_OPA_COVER);
            lv_anim_set_duration(&fade_in, kFadeDurationMs);
            lv_anim_set_path_cb(&fade_in, lv_anim_path_ease_out);
            lv_anim_set_exec_cb(&fade_in, [](void* obj, int32_t value) {
                lv_obj_set_style_opa(static_cast<lv_obj_t*>(obj), static_cast<lv_opa_t>(value),
                                     LV_PART_MAIN);
            });
            lv_anim_start(&fade_in);
        } else {
            // Hide icon
            if (!animations_enabled) {
                // Instant hide
                lv_obj_add_flag(icon, LV_OBJ_FLAG_HIDDEN);
                return;
            }

            // Hide with fade out (hide flag set in completion callback)
            bool is_visible = !lv_obj_has_flag(icon, LV_OBJ_FLAG_HIDDEN);
            if (is_visible) {
                lv_anim_t fade_out;
                lv_anim_init(&fade_out);
                lv_anim_set_var(&fade_out, icon);
                lv_anim_set_values(&fade_out, LV_OPA_COVER, LV_OPA_TRANSP);
                lv_anim_set_duration(&fade_out, kFadeDurationMs);
                lv_anim_set_path_cb(&fade_out, lv_anim_path_ease_in);
                lv_anim_set_exec_cb(&fade_out, [](void* obj, int32_t value) {
                    lv_obj_set_style_opa(static_cast<lv_obj_t*>(obj), static_cast<lv_opa_t>(value),
                                         LV_PART_MAIN);
                });
                lv_anim_set_completed_cb(&fade_out, [](lv_anim_t* anim) {
                    lv_obj_add_flag(static_cast<lv_obj_t*>(anim->var), LV_OBJ_FLAG_HIDDEN);
                });
                lv_anim_start(&fade_out);
            } else {
                // Already hidden, just ensure it stays hidden
                lv_obj_add_flag(icon, LV_OBJ_FLAG_HIDDEN);
            }
        }
    };

    for (int i = 0; i < 4; i++) {
        char icon_up_name[64];
        char icon_down_name[64];
        snprintf(icon_up_name, sizeof(icon_up_name), "%s_icon_up", header_names[i]);
        snprintf(icon_down_name, sizeof(icon_down_name), "%s_icon_down", header_names[i]);

        lv_obj_t* icon_up = lv_obj_find_by_name(panel_, icon_up_name);
        lv_obj_t* icon_down = lv_obj_find_by_name(panel_, icon_down_name);

        if (icon_up && icon_down) {
            if (columns[i] == current_sort_column_) {
                if (current_sort_direction_ == PrintSelectSortDirection::ASCENDING) {
                    animate_icon_visibility(icon_up, true);
                    animate_icon_visibility(icon_down, false);
                } else {
                    animate_icon_visibility(icon_up, false);
                    animate_icon_visibility(icon_down, true);
                }
            } else {
                animate_icon_visibility(icon_up, false);
                animate_icon_visibility(icon_down, false);
            }
        }
    }
}

void PrintSelectPanel::create_print_controller() {
    if (print_controller_) {
        return;
    }
    // Create and wire up print start controller
    print_controller_ = std::make_unique<helix::ui::PrintStartController>(printer_state_, api_);
    print_controller_->set_can_print_subject(&can_print_subject_);
    print_controller_->set_update_print_button([this]() { update_print_button_state(); });
    // A start hides details with its picks held, so a failed start comes back to them.
    print_controller_->set_hide_detail_view([this]() {
        if (detail_view_) {
            detail_view_->hold_picks_for_start(true);
        }
        hide_detail_view();
    });
    print_controller_->set_show_detail_view([this]() { show_detail_view(); });
    print_controller_->set_navigate_to_print_status(
        [this]() { PrintStatusPanel::push_overlay(parent_screen_); });
    // The queued-job start consumes its entry here, on Moonraker's
    // confirmation that the print actually started — the tap alone proves
    // nothing (the start can still fail or be backed out).
    print_controller_->set_on_print_started([this]() {
        finish_pending_queued_job();
        // The picks went with the start. A hold already spent means details
        // has since shown a file, whose picks are not this start's.
        if (detail_view_ && detail_view_->picks_held_for_start()) {
            detail_view_->drop_exclude_picks();
            detail_view_->hold_picks_for_start(false);
        }
    });
}

helix::ui::PrintPreparationManager* PrintSelectPanel::print_preparation_manager() {
    ensure_detail_view_model();
    return detail_view_->get_prep_manager();
}

void PrintSelectPanel::ensure_detail_view_model() {
    if (detail_view_) {
        return;
    }
    detail_view_ = std::make_unique<helix::ui::PrintSelectDetailView>();
    // ESC / go_back() and a navbar switch pop the overlay without this
    // panel's hide function; the view's on_deactivating() is the one hook
    // every close path reaches, so the back-out rule hangs off it.
    detail_view_->set_on_dismissed([this]() { discard_pending_queued_start_on_back_out(); });

    // Initialize subjects BEFORE create() so XML bindings can find them [L004]
    detail_view_->init_subjects();
    detail_view_->set_analysis_dependencies(api_, &printer_state_);

    // Re-enable the print button when macro analysis completes.
    detail_view_->set_on_macro_analysis(
        [this](const helix::PrintStartAnalysis& /*analysis*/) { update_print_button_state(); });
    // Print waits while the shown file's scan reads, when an option needs it.
    detail_view_->set_on_print_readiness_changed([this]() { update_print_button_state(); });
}

void PrintSelectPanel::create_detail_view() {
    if (detail_view_built_) {
        // The detail overlay lives under parent_screen_, not panel_, so it
        // survives a panel rebuild. setup() is re-entrant; only the first
        // call constructs the view.
        return;
    }
    ensure_detail_view_model();

    // create() now returns lv_obj_t* per OverlayBase interface
    if (!detail_view_->create(parent_screen_)) {
        spdlog::error("[{}] Failed to create detail view", get_name());
        detail_view_.reset();
        return;
    }
    detail_view_built_ = true;

    detail_view_->set_dependencies(api_, &printer_state_);
    detail_view_->set_visible_subject(&detail_view_visible_subject_);
    detail_view_->set_material_text_subject(&selected_filament_type_subject_);
    detail_view_->set_on_delete_confirmed([this]() { delete_file(); });

    // The detail view's tappable cards (the visible color-requirements swatch
    // card on U1, AND the embedded editable FilamentMappingCard on AFC/CFS) all
    // route their tap here so there is ONE opener and ONE modal instance for
    // every backend — the same entry the preflight "Map Filament…" button uses.
    detail_view_->set_on_remap_requested([this]() { open_remap_modal(); });
    // The card's Set up tap. Same modal the boot-time prompt uses, so a user who
    // dismissed that one still has a way in from the place the refusal is shown.
    detail_view_->set_on_plugin_setup_requested([this]() { show_plugin_install_modal(); });

    if (print_controller_) {
        print_controller_->set_detail_view(detail_view_.get());
    }

    spdlog::debug("[{}] Detail view module initialized", get_name());
}

void PrintSelectPanel::hide_delete_confirmation() {
    if (detail_view_) {
        detail_view_->hide_delete_confirmation();
    }
}

void PrintSelectPanel::handle_resize() {
    if (!panel_initialized_)
        return;

    spdlog::info("[{}] Handling resize event", get_name());

    if (current_view_mode_ == PrintSelectViewMode::CARD && card_view_container_) {
        populate_card_view(true); // Preserve scroll on resize
    }

    if (detail_view_ && parent_screen_) {
        detail_view_->handle_resize(parent_screen_);
    }
}

void PrintSelectPanel::attach_card_click_handler(lv_obj_t* card, size_t file_index) {
    // Store file index in widget user_data
    lv_obj_set_user_data(card, reinterpret_cast<void*>(file_index));
    lv_obj_add_event_cb(card, on_file_clicked_static, LV_EVENT_CLICKED, this);
}

void PrintSelectPanel::attach_row_click_handler(lv_obj_t* row, size_t file_index) {
    lv_obj_set_user_data(row, reinterpret_cast<void*>(file_index));
    lv_obj_add_event_cb(row, on_file_clicked_static, LV_EVENT_CLICKED, this);
}

void PrintSelectPanel::apply_file_selection(const PrintFileData& file) {
    // For filament display, prefer filament_name if available (e.g., "PolyMaker PolyLite ABS")
    // Fallback to short filament_type (e.g., "ABS") if no name provided
    std::string filament_display =
        file.filament_name.empty() ? file.filament_type : file.filament_name;
    set_selected_file(file.filename.c_str(), file.thumbnail_path.c_str(),
                      file.print_time_str.c_str(), file.filament_str.c_str(),
                      file.layer_count_str.c_str(), file.print_height_str.c_str(),
                      file.layer_height_str.c_str(), filament_display.c_str());
    selected_filament_type_ = file.filament_type;
    selected_filament_colors_ = file.filament_colors;
    selected_filament_materials_ = file.filament_types;
    selected_file_size_bytes_ = file.file_size_bytes;
    selected_local_path_ = file.local_path;
    selected_modified_timestamp_ = file.modified_timestamp;
    selected_gcode_end_byte_ = file.gcode_end_byte;
    selected_history_status_ = file.history_status;
    selected_success_count_ = file.success_count;
}

void PrintSelectPanel::handle_file_click(size_t file_index) {
    if (file_index >= file_list_.size()) {
        spdlog::warn("[{}] Ignoring click on stale file index {} (list size {})", get_name(),
                     file_index, file_list_.size());
        return;
    }

    const auto& file = file_list_[file_index];

    if (file.is_dir) {
        // Close detail view before navigating to prevent stale file references
        if (detail_view_open_) {
            spdlog::debug("[{}] Closing detail view before directory navigation", get_name());
            hide_detail_view();
        }

        if (file.filename == "..") {
            // Parent directory - navigate up
            navigate_up();
        } else {
            // Directory clicked - navigate into it
            navigate_to_directory(file.filename);
        }
    } else {
        // File clicked - apply selection state and open the detail view
        apply_file_selection(file);
        show_detail_view();

        // A programmatically- or off-screen-selected file (e.g. "Print Last")
        // may never have had its metadata fetched — the viewport scan only
        // covers visible cards. Its list entry is then empty, so the detail
        // view shows 0 min / 0.0 g and the no-thumbnail placeholder. Trigger the
        // fetch now; process_metadata_result() re-syncs the open detail view via
        // set_selected_file() once the metadata (and real thumbnail) land.
        if (!file_list_[file_index].metadata_fetched) {
            fetch_metadata_range(file_index, file_index + 1);
        }
    }
}

void PrintSelectPanel::on_file_long_pressed(size_t file_index) {
    if (file_index >= file_list_.size()) {
        spdlog::warn("[{}] Ignoring long-press on stale file index {} (list size {})", get_name(),
                     file_index, file_list_.size());
        return;
    }

    const auto& file = file_list_[file_index];
    if (file.is_dir) {
        // Card view already filters directories, but double-check in case the
        // list mutated between the long-press timer starting and firing.
        spdlog::trace("[{}] long-press on directory ignored: {}", get_name(), file.filename);
        return;
    }
    if (!file.local_path.empty()) {
        // No delete for a USB file, the same as its hidden detail-view button.
        spdlog::trace("[{}] long-press on USB file ignored: {}", get_name(), file.filename);
        return;
    }

    spdlog::info("[{}] Long-press delete requested: {}", get_name(), file.filename);

    // Apply the same selection state a normal tap would, so the existing
    // delete_file() path (which reads selected_filename_buffer_ and friends)
    // works unchanged.
    apply_file_selection(file);

    // Reuse the existing confirmation modal. The detail view's
    // show_delete_confirmation() does not require the detail view to be visible.
    show_delete_confirmation();
}

void PrintSelectPanel::start_print(bool force) {
    if (usb_copy_in_flight_) {
        return;
    }
    if (print_button_mode_ == helix::ui::PrintSelectButtonMode::Queue) {
        add_to_queue();
        return;
    }

    if (refuse_start_with_every_object_picked()) {
        return;
    }

    if (!print_controller_) {
        spdlog::error("[{}] Cannot start print - controller not initialized", get_name());
        NOTIFY_ERROR(lv_tr("Cannot start print: internal error"));
        return;
    }

    // Pre-flight gate: filament checks + tools_used are only valid once the file
    // has been scanned. Readiness arrives via EITHER the visual viewer parse
    // (full platforms) OR the headless tools_used scan (runs on ALL platforms,
    // including 2D-only where the viewer skips parsing). Gating on
    // is_preflight_ready() — NOT is_gcode_loaded(), which never becomes true on
    // 2D-only and would hang the print forever (the original bug). If Print is
    // tapped before readiness, defer the attempt; run_when_preflight_ready()
    // carries a safety timeout so a stuck/failed scan can never wedge the print.
    // force=true bypasses (deferred re-entry + "Print Anyway" both call with force).
    // The wait also covers the file scan's printer-stopping command check.
    if (!force && detail_view_ && !detail_view_->is_print_start_ready()) {
        spdlog::debug("[{}] Print tapped before pre-flight ready - deferring", get_name());
        detail_view_->run_when_preflight_ready(
            []() { get_global_print_select_panel().start_print(false); });
        NOTIFY_INFO(lv_tr("Checking filament..."));
        return;
    }

    // Pre-flight check: hard-confirm before printing when the cached
    // PreflightResult reports a definitively-empty required filament slot
    // (has_block(): any tool the gcode references maps to an empty slot).
    // Backend-agnostic — computed for ALL backends in try_extract_gcode_colors().
    // Material mismatch is advisory only (surfaced via the warning icon) and does
    // NOT block here. Bypassed when force=true (user pressed "Print Anyway").
    if (!force && detail_view_) {
        const auto& pf = detail_view_->preflight_result();
        if (pf.has_block()) {
            show_preflight_modal(pf);
            return;
        }
    }

    if (!prepare_archive_start()) {
        return;
    }

    // Everything about the tapped file is read now: a USB copy lands later,
    // by when the user may have opened another file.
    const std::string filename = selected_filename_buffer_;
    std::vector<std::string> colors = selected_filament_colors_;
    std::string thumbnail = selected_detail_thumbnail_buffer_;
    std::vector<std::string> exclude_picks =
        detail_view_ ? detail_view_->exclude_picks() : std::vector<std::string>{};
    // The copy a stick file prints from has another path; its scan is the stick file's.
    std::string scan_key = selected_scan_key();
    if (!selected_local_path_.empty()) {
        copy_usb_file_to_printer([this, colors = std::move(colors),
                                  thumbnail = std::move(thumbnail), exclude_picks,
                                  scan_key](const std::string& dest) {
            dispatch_print(helix::gcode::get_filename_basename(dest), helix::gcode_dir_of(dest),
                           colors, thumbnail, exclude_picks, scan_key);
        });
        return;
    }
    dispatch_print(filename, current_path_, colors, thumbnail, std::move(exclude_picks),
                   std::move(scan_key));
}

bool PrintSelectPanel::prepare_archive_start() {
    auto* prep = print_preparation_manager();
    const std::string path =
        helix::gcode::join_gcode_path(current_path_, selected_filename_buffer_);
    const auto it = std::find_if(file_list_.begin(), file_list_.end(), [this](const auto& f) {
        return !f.is_dir && f.filename == selected_filename_buffer_;
    });
    // A stick file uploads first and starts as the copy it becomes.
    if (it == file_list_.end() || !helix::gcode::is_3mf(it->filename) ||
        !selected_local_path_.empty()) {
        if (prep) {
            prep->set_archive_plate(path, 0);
        }
        return true;
    }
    const print_3mf::RouteInputs inputs = archive_route_inputs(*it, print_3mf::Purpose::Print);
    const print_3mf::Route route = print_3mf::classify(inputs);
    if (route.kind == print_3mf::RouteKind::Refuse) {
        NOTIFY_WARNING(lv_tr(print_3mf::refusal_message(route.refusal)));
        return false;
    }
    if (prep) {
        prep->set_archive_route(path, inputs);
    }
    return true;
}

bool PrintSelectPanel::refuse_start_with_every_object_picked() {
    if (!detail_view_ || !detail_view_->all_objects_picked()) {
        return false;
    }
    NOTIFY_WARNING(lv_tr("Every object is set to skip, so there is nothing to print"));
    return true;
}

std::string PrintSelectPanel::selected_scan_key() const {
    return helix::ui::PrintPreparationManager::scan_key(selected_filename_buffer_, current_path_,
                                                        selected_local_path_);
}

void PrintSelectPanel::dispatch_print(const std::string& filename, const std::string& dir,
                                      const std::vector<std::string>& filament_colors,
                                      const std::string& thumbnail,
                                      std::vector<std::string> exclude_picks,
                                      std::string scan_key) {
    // Pass extracted thumbnail path so USB/embedded thumbnails propagate to print status
    print_controller_->set_file(filename, dir, filament_colors, thumbnail);
    print_controller_->set_scan_key(std::move(scan_key));
    // The picks seen at the tap: a USB copy can land after another file opened.
    print_controller_->set_exclude_picks(std::move(exclude_picks));

    // A Print tap for the pending queued file puts the removal bookkeeping
    // past the reach of hide_detail_view(): from here only a confirmed start
    // (finish_pending_queued_job) or the user opening a different file
    // clears it.
    const std::string composed = helix::gcode::join_gcode_path(dir, filename);
    if (pending_queued_start_ && pending_queued_start_->filename == composed) {
        pending_queued_start_->start_attempted = true;
    }

    // Delegate to the print start controller
    print_controller_->initiate();
}

void PrintSelectPanel::copy_usb_file_to_printer(
    helix::SharedCallback<void(const std::string& dest)> then) {
    if (!api_) {
        NOTIFY_ERROR(lv_tr("Cannot start print: internal error"));
        return;
    }

    UsbCopyRequest req{selected_filename_buffer_, selected_local_path_, selected_file_size_bytes_,
                       ++usb_copy_generation_, std::move(then)};
    usb_copy_in_flight_ = true;
    BusyOverlay::show(lv_tr("Copying from USB..."));

    // BusyOverlay has no cancel and the transport's own timeout is an hour,
    // so a copy that stops making progress is abandoned here instead. One
    // shot, pushed back by every progress report.
    lv_timer_t* watchdog = lv_timer_create(
        [](lv_timer_t* t) {
            auto* self = static_cast<PrintSelectPanel*>(lv_timer_get_user_data(t));
            // LVGL deletes a finished one-shot itself.
            self->usb_copy_watchdog_.release();
            self->abandon_stalled_usb_copy();
        },
        kUsbCopyStallMs, this);
    lv_timer_set_repeat_count(watchdog, 1);
    usb_copy_watchdog_.reset(watchdog);

    // What the copy folder already holds decides the name (choose_usb_copy_target).
    // A listing, not a metadata lookup: one request answers every candidate
    // name, and its sizes come from the filesystem rather than a metascan.
    const std::string dir = kUsbCopyDir;
    auto tok = object_lifetime_.token();
    api_->files().list_files(
        "gcodes", dir, false,
        [this, tok, dir, req](const std::vector<FileInfo>& files) mutable {
            // Some Moonraker versions answer a missing directory with the root
            // listing, so only entries directly under dir count.
            std::map<std::string, uint64_t> existing;
            const std::string prefix = dir + "/";
            for (const auto& f : files) {
                if (!f.is_dir && f.path.rfind(prefix, 0) == 0 &&
                    f.path.find('/', prefix.size()) == std::string::npos) {
                    existing[f.path.substr(prefix.size())] = f.size;
                }
            }
            tok.defer("PrintSelectPanel::usb_copy_listed",
                      [this, req = std::move(req), existing = std::move(existing)]() mutable {
                          if (usb_copy_current(req.generation)) {
                              upload_usb_copy(std::move(req), existing);
                          }
                      });
        },
        [this, tok, req](const MoonrakerError& err) mutable {
            tok.defer("PrintSelectPanel::usb_copy_list_failed",
                      [this, req = std::move(req), err]() mutable {
                          if (!usb_copy_current(req.generation)) {
                              return;
                          }
                          // Moonraker reports a folder that does not exist yet as 404.
                          if (err.code == 404) {
                              upload_usb_copy(std::move(req), {});
                              return;
                          }
                          end_usb_copy();
                          helix::ui::notify_error_tr(TR_NOOP("Could not copy {} from USB: {}"),
                                                     req.filename, err);
                      });
        });
}

void PrintSelectPanel::upload_usb_copy(UsbCopyRequest req,
                                       const std::map<std::string, uint64_t>& existing) {
    const auto target = choose_usb_copy_target(req.filename, req.size, existing);
    const std::string dest = std::string(kUsbCopyDir) + "/" + target.name;
    if (target.reuse) {
        spdlog::info("[{}] gcodes/{} already holds {} ({} bytes); not copying", get_name(), dest,
                     req.local_path, req.size);
        end_usb_copy();
        req.then(dest);
        return;
    }

    const uint64_t size = req.size;
    storage::check_upload_space(
        &api_->get_client(), kUsbCopyDir, size, object_lifetime_.token(),
        [this, req = std::move(req), dest](storage::UploadSpace space) mutable {
            if (!usb_copy_current(req.generation)) {
                return;
            }
            if (space == storage::UploadSpace::TooFull) {
                end_usb_copy();
                helix::ui::notify_error_tr(storage::kNoUploadSpaceMessage);
                return;
            }
            start_usb_upload(std::move(req), dest);
        });
}

void PrintSelectPanel::start_usb_upload(UsbCopyRequest req, const std::string& dest) {
    spdlog::info("[{}] Copying USB file {} to gcodes/{}", get_name(), req.local_path, dest);
    const std::string filename = req.filename;
    const uint64_t generation = req.generation;
    auto tok = object_lifetime_.token();
    api_->transfers().upload_file_from_path(
        "gcodes", dest, req.local_path,
        object_lifetime_.bg_cb("PrintSelectPanel::usb_copy_done",
                               [this, dest, generation, then = std::move(req.then)]() {
                                   if (usb_copy_current(generation)) {
                                       end_usb_copy();
                                       then(dest);
                                   }
                               }),
        [this, tok, generation, filename](const MoonrakerError& err) {
            tok.defer("PrintSelectPanel::usb_copy_failed", [this, generation, filename, err]() {
                if (usb_copy_current(generation)) {
                    end_usb_copy();
                    helix::ui::notify_error_tr(TR_NOOP("Could not copy {} from USB: {}"), filename,
                                               err);
                }
            });
        },
        // Runs per chunk on the transfer thread: only a whole-percent change
        // is worth a trip through the UI queue.
        [this, tok, label = std::string(lv_tr("Copying from USB")),
         last_pct = -1](size_t done, size_t total) mutable {
            const int pct = total > 0 ? static_cast<int>(done * 100 / total) : 0;
            if (pct == last_pct) {
                return;
            }
            last_pct = pct;
            BusyOverlay::queue_progress(label, done, total);
            tok.defer("PrintSelectPanel::usb_copy_progress", [this]() {
                if (lv_timer_t* watchdog = usb_copy_watchdog_.get()) {
                    lv_timer_reset(watchdog);
                }
            });
        });
}

bool PrintSelectPanel::usb_copy_current(uint64_t generation) const {
    return usb_copy_in_flight_ && generation == usb_copy_generation_;
}

void PrintSelectPanel::end_usb_copy() {
    usb_copy_in_flight_ = false;
    usb_copy_watchdog_.reset();
    BusyOverlay::hide();
}

void PrintSelectPanel::abandon_stalled_usb_copy() {
    spdlog::warn("[{}] USB copy made no progress for {}s; abandoning it", get_name(),
                 kUsbCopyStallMs / 1000);
    ++usb_copy_generation_; // a late answer from the abandoned copy is ignored
    end_usb_copy();
    NOTIFY_ERROR(lv_tr("Copying from USB stopped responding"));
}

void PrintSelectPanel::add_to_queue() {
    // One Add in flight at a time: the button is disabled while the request
    // runs, but a hardware double-tap can still land before the subject
    // propagates, and a second add_job would queue the file twice.
    if (queue_add_in_flight_ || usb_copy_in_flight_) {
        return;
    }

    if (!api_ || !get_job_queue_state()) {
        NOTIFY_ERROR(lv_tr("Cannot add to queue: internal error"));
        return;
    }

    // Moonraker addresses queued files the same way started ones: relative to
    // the gcodes root, with any subdirectory prefixed.
    if (!selected_local_path_.empty()) {
        copy_usb_file_to_printer([this, tapped = composed_selected_filename()](
                                     const std::string& dest) { queue_file(dest, tapped); });
        return;
    }
    const std::optional<std::string> queued = queueable_path();
    if (!queued) {
        return;
    }
    queue_file(*queued, composed_selected_filename());
}

std::optional<std::string> PrintSelectPanel::queueable_path() {
    const std::string tapped = composed_selected_filename();
    const auto it = std::find_if(file_list_.begin(), file_list_.end(), [this](const auto& f) {
        return !f.is_dir && f.filename == selected_filename_buffer_;
    });
    if (it == file_list_.end() || !helix::gcode::is_3mf(it->filename)) {
        return tapped;
    }
    // The queue starts a job on the printer's side, naming the file alone.
    const print_3mf::Route route =
        print_3mf::classify(archive_route_inputs(*it, print_3mf::Purpose::Queue));
    switch (route.kind) {
    case print_3mf::RouteKind::Refuse:
        NOTIFY_WARNING(lv_tr(print_3mf::refusal_message(route.refusal)));
        return std::nullopt;
    case print_3mf::RouteKind::ConvertedOutput:
        return route.print_path;
    case print_3mf::RouteKind::AsFile:
    case print_3mf::RouteKind::NativePlate:
    case print_3mf::RouteKind::ExtractPlate:
        break;
    }
    return tapped;
}

void PrintSelectPanel::queue_file(const std::string& filename, const std::string& tapped) {
    auto* jqs = get_job_queue_state();
    if (!api_ || !jqs) {
        NOTIFY_ERROR(lv_tr("Cannot add to queue: internal error"));
        return;
    }

    helix::queue::QueuedJobOptions options;
    options.filename = filename;
    if (detail_view_) {
        options.options = detail_view_->collect_option_states();
    }

    std::vector<std::string> before_ids;
    for (const auto& job : jqs->get_jobs()) {
        before_ids.push_back(job.job_id);
    }

    spdlog::info("[{}] Queueing '{}' ({} option rows)", get_name(), filename,
                 options.options.size());

    queue_add_in_flight_ = true;
    update_print_button_state();

    api_->queue().add_job(
        filename,
        object_lifetime_.bg_cb(
            "PrintSelectPanel::add_to_queue",
            [this, before_ids = std::move(before_ids), options = std::move(options),
             tapped](const JobQueueStatus& status) {
                queue_add_in_flight_ = false;
                update_print_button_state();

                // A queued job carries no picks. Another file opened since the
                // tap keeps its own.
                if (detail_view_ && composed_selected_filename() == tapped &&
                    detail_view_->drop_exclude_picks()) {
                    NOTIFY_INFO(lv_tr("Object picks apply only to prints started now"));
                }

                const auto new_id = helix::queue::find_new_job_id(before_ids, status.queued_jobs);
                if (new_id) {
                    helix::queue::save_queued_job_options(api_, *new_id, options);
                } else {
                    // The job IS queued — only the option
                    // save is skipped, since a guessed id
                    // would attach it to another job.
                    spdlog::warn("[{}] Queue add succeeded but the new job id is "
                                 "ambiguous; options not saved",
                                 get_name());
                }

                int position = static_cast<int>(status.queued_jobs.size());
                for (size_t i = 0; i < status.queued_jobs.size(); ++i) {
                    if (new_id && status.queued_jobs[i].job_id == *new_id) {
                        position = static_cast<int>(i) + 1;
                        break;
                    }
                }
                if (status.queue_state == "paused") {
                    NOTIFY_SUCCESS(lv_tr("Added to queue (position {}) - queue is paused"),
                                   position);
                } else {
                    NOTIFY_SUCCESS(lv_tr("Added to queue (position {})"), position);
                }

                if (auto* jqs_now = get_job_queue_state()) {
                    jqs_now->fetch();
                }
            }),
        object_lifetime_.bg_cb(
            "PrintSelectPanel::add_to_queue_failed", [this](const MoonrakerError& err) {
                spdlog::warn("[PrintSelectPanel] Add to queue failed: {}", err.message);
                queue_add_in_flight_ = false;
                update_print_button_state();
                NOTIFY_ERROR(lv_tr("Could not add to queue"));
            }));
}

std::string PrintSelectPanel::composed_selected_filename() const {
    return helix::gcode::join_gcode_path(current_path_, selected_filename_buffer_);
}

void PrintSelectPanel::start_queued_job(const JobQueueEntry& job) {
    if (helix::queue::refuse_queued_start_while_busy(printer_state_, job.filename)) {
        return;
    }

    pending_queued_start_ = PendingQueuedStart{job.job_id, job.filename, {}, false, false};
    spdlog::info("[{}] Starting queued job {} -> '{}'", get_name(), job.job_id, job.filename);

    // The listing must show the queued file's own directory before
    // try_open_pending_queued_job matches it: the panel may be browsing a
    // subdirectory, USB, or anywhere else, and the match is by basename
    // within current_path_ — composed, it must equal the queued filename.
    if (usb_source_) {
        usb_source_->select_printer_source();
    }
    path_navigator_.reset();
    const std::string job_dir = helix::gcode_dir_of(job.filename);
    for (std::string_view segment : tio::lines(job_dir, '/')) {
        if (!segment.empty()) {
            path_navigator_.navigate_to(std::string(segment));
        }
    }
    current_path_ = path_navigator_.current_path();
    // In-flight metadata callbacks addressed the directory we just left;
    // retargeting without bumping the generation lets them land on files
    // that are no longer listed.
    cancel_archive_reads();
    ++nav_generation_;

    const std::string job_id = job.job_id;
    helix::queue::load_queued_job_options(
        object_lifetime_, api_, job_id,
        object_lifetime_.bg_cb(
            "PrintSelectPanel::queued_options_loaded", [this, job_id](auto saved) {
                if (!pending_queued_start_ || pending_queued_start_->job_id != job_id) {
                    return; // superseded by another start or a back-out
                }
                pending_queued_start_->saved = std::move(saved);
                pending_queued_start_->saved_loaded = true;
                try_open_pending_queued_job();
            }));

    helix::nav::set_active(PanelId::PrintSelect);
    refresh_files(/*force=*/true);
}

void PrintSelectPanel::try_open_pending_queued_job() {
    if (!pending_queued_start_ || !pending_queued_start_->saved_loaded || detail_view_open_ ||
        pending_queued_start_->start_attempted) {
        // After a Print tap the pending start is only the bookkeeping that
        // removes the job on success — the open phase is over, and a later
        // panel-activation refresh must not re-open the file over a view the
        // user just backed out of.
        return;
    }

    // Match by basename against the listing of current_path_ — the retarget
    // in start_queued_job put that path at the queued file's directory, so a
    // hit composes to exactly the queued filename.
    const std::string& queued = pending_queued_start_->filename;
    const std::string name = helix::gcode::get_filename_basename(queued);

    if (select_file_by_name(name)) {
        return; // handle_file_click() opened (and seeded) the detail view
    }

    if (pending_queued_start_->listing_arrived) {
        spdlog::warn("[{}] Queued job {} file '{}' not found in file list", get_name(),
                     pending_queued_start_->job_id, queued);
        NOTIFY_WARNING(lv_tr("File not found: {}"), queued);
        pending_queued_start_.reset();
        return;
    }
    // The listing has not answered yet; on_files_ready retries this.
}

void PrintSelectPanel::finish_pending_queued_job() {
    if (!pending_queued_start_) {
        return;
    }
    const std::string job_id = pending_queued_start_->job_id;
    pending_queued_start_.reset();
    helix::queue::finish_started_queued_job(object_lifetime_, api_, job_id);
}

void PrintSelectPanel::show_preflight_modal(const helix::PreflightResult& pf) {
    // Stack-owned one-shot: Modal::show_owned() hands the instance to
    // ModalStack, which frees it when its entry goes (#1382).
    auto modal = std::make_unique<helix::ui::PreflightCheckModal>();
    modal->set_checks(pf);
    modal->set_on_force([]() { get_global_print_select_panel().start_print(true); });
    modal->set_on_remap([]() { get_global_print_select_panel().on_preflight_remap(); });
    Modal::show_owned(std::move(modal), lv_screen_active());
}

void PrintSelectPanel::on_preflight_remap() {
    open_remap_modal();
}

// ============================================================================
// Unified filament remap
// ============================================================================
//
// ONE opener for every backend. The picker inputs are built UNIFORMLY:
//   - tool_info  from the cached pre-flight checks (each ToolCheck carries the
//                tool index + the gcode's intended color/material), so the modal
//                shows exactly the tools this print uses.
//   - slots      from AmsState::collect_available_slots() (canonical accessor).
//   - mappings   the current effective mappings if the card already holds any
//                (preserves in-progress AFC/CFS edits), else FilamentMapper
//                defaults.
//
// The per-backend difference is ONLY in how the chosen mapping is applied — see
// apply_remap(), dispatched on RemapStrategy. Print-start is likewise already
// strategy-dispatched (PrintStartController), so Native and PrePrintSend both
// read the same shared card store and need no special opener.
void PrintSelectPanel::arm_plugin_prompt_recheck() {
    if (plugin_prompt_timer_) {
        return;
    }
    plugin_prompt_timer_.reset(lv_timer_create(
        [](lv_timer_t* timer) {
            static_cast<PrintSelectPanel*>(lv_timer_get_user_data(timer))
                ->maybe_prompt_plugin_install();
        },
        kPluginPromptRecheckMs, this));
}

void PrintSelectPanel::maybe_prompt_plugin_install() {
    using helix::PluginTurnStep;
    helix::PluginScreenState screen = plugin_screen_state();
    // The startup check may yet find the plugin installed; wait for it like a modal.
    screen.modal_up = screen.modal_up || plugin_self_heal_.checking();
    const PluginTurnStep step = helix::decide_plugin_turn(
        printer_state_.plugin_status_state().helix_plugin_state() == helix::kHelixPluginAbsent,
        job_holds_machine(printer_state_.print_state().get_print_lifecycle()),
        plugin_prompt_wait_ == PluginTurnStep::WaitForJob, screen);

    switch (step) {
    case PluginTurnStep::Stop:
        plugin_prompt_wait_ = step;
        plugin_prompt_timer_.reset();
        return;
    case PluginTurnStep::WaitForJob:
        if (plugin_prompt_wait_ != step) {
            spdlog::info("[{}] helix_print plugin not available; a job holds the machine, so "
                         "the install prompt waits for it to end",
                         get_name());
        }
        plugin_prompt_wait_ = step;
        plugin_prompt_timer_.reset();
        return;
    case PluginTurnStep::WaitForScreen:
        plugin_prompt_wait_ = step;
        arm_plugin_prompt_recheck();
        return;
    case PluginTurnStep::Go:
        // Local or remote cannot be told before the first connection attempt names a
        // URL; guessing remote would offer the wrong modal on the printer itself.
        if (!plugin_installer_.has_moonraker_url()) {
            plugin_prompt_wait_ = PluginTurnStep::WaitForScreen;
            arm_plugin_prompt_recheck();
            return;
        }
        plugin_prompt_wait_ = PluginTurnStep::Stop;
        plugin_prompt_timer_.reset();
        if (plugin_installer_.should_prompt_install()) {
            spdlog::info("[{}] helix_print plugin not available, showing install prompt",
                         get_name());
            helix::HelixPluginInstaller::settle_prompt_for_session();
            show_plugin_install_modal();
        }
        return;
    }
}

helix::PluginScreenState PrintSelectPanel::plugin_screen_state() {
    lv_obj_t* print_status = PrintStatusPanel::get_cached_overlay();
    // The first-run tour's card would sit over the prompt, and it walks panels the
    // prompt would cover.
    return {!ModalStack::instance().empty() || helix::tour::FirstRunTour::instance().is_running(),
            print_status != nullptr && helix::nav::is_in_stack(print_status)};
}

void PrintSelectPanel::show_plugin_install_modal() {
    plugin_install_modal_.set_installer(&plugin_installer_);
    plugin_install_modal_.set_moonraker_restarter(
        [this]() { return helix::ui::request_moonraker_restart_for_plugin(api_); });
    plugin_install_modal_.set_job_gate(
        [this]() { return helix::ui::refuse_plugin_change_during_job(printer_state_); });
    plugin_install_modal_.set_job_check(
        [this]() { return helix::ui::job_blocks_plugin_change(printer_state_); });
    plugin_install_modal_.show(lv_screen_active());
}

void PrintSelectPanel::show_plugin_actions() {
    if (detail_view_) {
        detail_view_->show_plugin_actions();
    }
}

void PrintSelectPanel::show_remap_help() {
    if (detail_view_) {
        detail_view_->show_remap_help_modal();
    }
}

void PrintSelectPanel::open_remap_modal() {
    if (!detail_view_) {
        spdlog::warn("[{}] Remap requested with no detail view", get_name());
        return;
    }

    auto* backend = AmsState::instance().get_backend();
    if (!backend) {
        return;
    }

    // The same answer the card published, asked again here because this opener
    // is reachable from the preflight modal too and a subject is only as fresh
    // as its last publish. Every refusal is already stated on the card, so this
    // is a guard, not a second place to explain anything.
    const auto block = detail_view_->current_remap_block();
    if (block != helix::printer::RemapBlock::None) {
        spdlog::debug("[{}] Remap opener declined: {}", get_name(),
                      helix::printer::remap_block_name(block));
        return;
    }

    // Build picker inputs from the per-tool info of the tools this file uses.
    // Sourced directly from the slicer palette (Moonraker metadata) via the
    // detail view's single assembler — populated on ALL backends, including
    // those whose inline mapping card is hidden (U1 / ACE / 2D-only), where the
    // card instance's tool_info_ is empty.
    auto tool_info = detail_view_->get_used_tool_info();

    // remap_block() already refused an empty job as NothingToRemap, so reaching
    // here with none means the tool set changed between publish and tap.
    if (tool_info.empty()) {
        spdlog::warn("[{}] Remap: no tools in pre-flight result", get_name());
        return;
    }

    auto slots = AmsState::instance().collect_available_slots();

    // The user's picks from the card, over the modal's own suggestions. Where
    // Print carries out no stored pick the card shows each tool on its routed
    // head, while the modal still suggests colour matches: its apply rewrites the
    // job and prints it, so a suggestion there prints as shown.
    auto mappings = helix::remap_modal_mappings(detail_view_->effective_mappings(), tool_info);

    remap_modal_.set_tool_info(tool_info);
    remap_modal_.set_available_slots(slots);
    remap_modal_.set_mappings(mappings);
    remap_modal_.set_on_mappings_updated(
        [this](std::vector<helix::ToolMapping> updated) { apply_remap(updated); });
    auto* prep = detail_view_->get_prep_manager();
    remap_modal_.set_start_macro_note(
        start_macro_remap_note(backend->get_remap_strategy(),
                               prep ? prep->print_start_for(selected_scan_key()) : nullptr));
    remap_modal_.show(lv_screen_active());
}

// A rewrite that moves the body's tool changes but not a start macro's own
// per-tool values can select a head the macro never heated. The line comes
// from the ops scan the detail view runs on every file it opens.
std::string
PrintSelectPanel::start_macro_remap_note(AmsBackend::RemapStrategy strategy,
                                         const helix::gcode::PrintStartCallInfo* start) {
    if (!start) {
        return {};
    }
    const auto keys = helix::printer::start_params_remap_leaves(strategy, start->raw_line);
    if (keys.empty()) {
        return {};
    }
    std::string key_list;
    for (const auto& key : keys) {
        key_list += (key_list.empty() ? "" : ", ") + key;
    }
    return fmt::format(fmt::runtime(lv_tr("Your {} line passes per-tool settings that Filament "
                                          "Mapping does not change ({}). A tool you map filament "
                                          "to may not be heated. See Filament Mapping in the "
                                          "user guide.")),
                       start->macro_name, key_list);
}

// Strategy-dispatched APPLY — the ONLY place the backends diverge in the UI.
void PrintSelectPanel::apply_remap(const std::vector<helix::ToolMapping>& updated) {
    auto* backend = AmsState::instance().get_backend();
    if (!backend) {
        return;
    }

    // @p updated is the modal's copy, taken when it opened. Rows the user did
    // not touch may have followed the printer since, so only the picks are laid
    // over what the card holds now.
    auto store_picks = [this, &updated]() {
        if (!detail_view_) {
            return;
        }
        auto merged = detail_view_->effective_mappings();
        helix::FilamentMapper::apply_picks(merged, updated);
        detail_view_->set_filament_mappings(std::move(merged));
    };

    switch (backend->get_remap_strategy()) {
    case AmsBackend::RemapStrategy::GcodeRewrite: {
        // Rewrite the job's tool numbers (the families GcodeToolRemapper lists)
        // and print the modified copy via the HelixPrint plugin (history stays
        // under the original filename). Plugin presence was already guarded
        // in open_remap_modal(). Taken by a tool changer driving swaps with its
        // own T<n> macros rather than klipper-toolchanger; ACE will take it once
        // its ACE_CHANGE_TOOL family lands, until then ACE stays None.
        const std::map<int, int> remap = helix::printer::gcode_rewrite_remap(updated);

        auto* prep = detail_view_ ? detail_view_->get_prep_manager() : nullptr;
        if (!prep) {
            spdlog::warn("[{}] Gcode remap: no prep manager", get_name());
            NOTIFY_ERROR(lv_tr("Couldn't map filament: internal error"));
            return;
        }

        std::string filename(selected_filename_buffer_);
        std::string file_path = helix::gcode::join_gcode_path(current_path_, filename);

        spdlog::info("[{}] Applying gcode remap: {} tool(s) for {}", get_name(), remap.size(),
                     file_path);
        // The dialog can be confirmed while a paused print, or one started elsewhere since,
        // holds the printer; a start sent now could replace it.
        if (!printer_state_.print_state().can_start_new_print()) {
            NOTIFY_WARNING(lv_tr("Printer is busy with a print"));
            return;
        }
        if (refuse_start_with_every_object_picked()) {
            return;
        }
        // The pipeline guards identity remaps internally (prints the original
        // unmodified when nothing changed). The callback runs once Moonraker
        // confirms the start, from whichever thread answered.
        prep->modify_and_print_with_remap(
            file_path, remap,
            helix::ui::with_pre_start_exclusions(
                // Print status opening over details is leaving the file, which
                // clears its picks.
                object_lifetime_.bg_cb(
                    "PrintSelectPanel::remap_print_started",
                    [this]() { PrintStatusPanel::push_overlay(parent_screen_); }),
                detail_view_ ? detail_view_->exclude_picks() : std::vector<std::string>{}),
            // A start that dies re-decides Print, as a failed tap's does.
            object_lifetime_.bg_cb("PrintSelectPanel::remap_print_done",
                                   [this](bool success, const std::string& /*error*/) {
                                       if (!success) {
                                           update_print_button_state();
                                       }
                                   }));
        break;
    }

    case AmsBackend::RemapStrategy::PrePrintSend: {
        // Log each non-identity choice for on-device confirmation,
        // then push the full vector into the shared card store. The backend send
        // (build_preprint_gcode) happens at print-start
        // through PrintStartController, which reads get_effective_remap() — that
        // identity-filters, so only changed tools emit a line.
        // The same routing get_effective_remap()'s identity filter asks, so this
        // log names exactly the mappings that will actually be emitted rather
        // than a second opinion about which head a tool defaults to.
        const helix::FirmwareRouting routing = AmsState::instance().collect_firmware_routing();
        for (const auto& m : updated) {
            if (m.tool_index >= 0 && m.mapped_slot >= 0 &&
                m.mapped_slot != routing.head(m.tool_index)) {
                spdlog::debug("[{}] pre-print remap applied: tool {} -> slot {}", get_name(),
                              m.tool_index, m.mapped_slot);
            }
        }
        store_picks();
        break;
    }

    case AmsBackend::RemapStrategy::Native:
        // AFC / Happy Hare / CFS / AD5X-IFS / toolchanger: push the chosen
        // mappings into the shared card store. The backend send (set_tool_mapping
        // per changed tool) happens at print-start through PrintStartController,
        // which reads get_filament_mappings(). The card's on_mappings_changed
        // path re-runs the pre-flight gate so a subsequent Print clears the block.
        store_picks();
        break;

    case AmsBackend::RemapStrategy::None:
        break;
    }
}

void PrintSelectPanel::delete_file() {
    if (!selected_local_path_.empty()) {
        hide_delete_confirmation();
        return;
    }
    std::string filename_to_delete(selected_filename_buffer_);
    auto* self = this;
    auto token = object_lifetime_.token();

    if (api_) {
        // Construct full path: gcodes/<current_path>/<filename>
        // Moonraker's delete_file requires the full path including root
        const std::string full_path =
            "gcodes/" + helix::gcode::join_gcode_path(current_path_, filename_to_delete);

        spdlog::info("[{}] Deleting file: {}", get_name(), full_path);

        // Context struct for async callbacks
        struct DeleteFileContext {
            PrintSelectPanel* panel;
            helix::LifetimeToken token;
        };

        api_->files().delete_file(
            full_path,
            // Success callback - dispatch to main thread for LVGL safety
            [self, token]() {
                // === MAIN THREAD: log uses self->get_name(); inner queue_update preserved ===
                token.defer("PrintSelectPanel::delete_file_success", [self, token]() {
                    spdlog::info("[{}] File deleted successfully", self->get_name());
                    struct SuccessContext {
                        PrintSelectPanel* panel;
                        helix::LifetimeToken token;
                    };
                    auto ctx = std::make_unique<SuccessContext>(SuccessContext{self, token});
                    helix::ui::queue_update<SuccessContext>(std::move(ctx), [](SuccessContext* c) {
                        if (c->token.expired()) {
                            return;
                        }
                        c->panel->hide_delete_confirmation();
                        c->panel->hide_detail_view();
                        c->panel->refresh_files();
                    });
                });
            },
            // Error callback - dispatch to main thread for LVGL safety
            [self, token](const MoonrakerError& error) {
                // === MAIN THREAD: log uses self->get_name(); inner queue_update preserved ===
                token.defer("PrintSelectPanel::delete_file_error", [self, token, error]() {
                    LOG_ERROR_INTERNAL("[{}] File delete error: {} ({})", self->get_name(),
                                       error.message, error.get_type_string());
                    struct ErrorContext {
                        PrintSelectPanel* panel;
                        helix::LifetimeToken token;
                    };
                    auto ctx = std::make_unique<ErrorContext>(ErrorContext{self, token});
                    helix::ui::queue_update<ErrorContext>(std::move(ctx), [](ErrorContext* c) {
                        if (c->token.expired()) {
                            return;
                        }
                        NOTIFY_ERROR(lv_tr("Failed to delete file"));
                        c->panel->hide_delete_confirmation();
                    });
                });
            });
    } else {
        NOTIFY_WARNING(lv_tr("Cannot delete file: printer not connected"));
        hide_delete_confirmation();
    }
}

// ============================================================================
// Static Callbacks (trampolines)
// ============================================================================

void PrintSelectPanel::on_scroll_static(lv_event_t* e) {
    auto* self = static_cast<PrintSelectPanel*>(lv_event_get_user_data(e));
    auto* target = static_cast<lv_obj_t*>(lv_event_get_target(e));
    if (self && target) {
        self->handle_scroll(target);
    }
}

void PrintSelectPanel::on_card_container_resized_static(lv_event_t* e) {
    auto* self = static_cast<PrintSelectPanel*>(lv_event_get_user_data(e));
    if (!self || self->card_resize_pending_) {
        return;
    }
    // SIZE_CHANGED arrives inside a layout pass; re-populating there would
    // re-enter the layout and reconfigure pooled cards mid-pass.
    self->card_resize_pending_ = true;
    self->object_lifetime_.defer("PrintSelectPanel::card_container_resized", [self]() {
        self->card_resize_pending_ = false;
        lv_obj_t* c = self->card_view_container_;
        if (!c || !lv_obj_is_valid(c) || self->current_view_mode_ != PrintSelectViewMode::CARD) {
            return;
        }
        // Only a content box the cards were not sized for re-populates, so a
        // re-populate cannot feed its own resize back into another one.
        lv_obj_update_layout(c);
        if (lv_obj_get_content_width(c) == self->sized_for_w_ &&
            lv_obj_get_content_height(c) == self->sized_for_h_) {
            return;
        }
        self->populate_card_view(true);
    });
}

void PrintSelectPanel::on_file_clicked_static(lv_event_t* e) {
    auto* self = static_cast<PrintSelectPanel*>(lv_event_get_user_data(e));
    auto* target = static_cast<lv_obj_t*>(lv_event_get_target(e));
    if (self && target) {
        size_t file_index = reinterpret_cast<size_t>(lv_obj_get_user_data(target));
        self->handle_file_click(file_index);
    }
}

bool PrintSelectPanel::select_file_by_name(const std::string& filename, int archive_plate) {
    // Before the first listing arrives the file cannot be found yet; the
    // listing's completion consumes the pending selection.
    if (!file_list_loaded_) {
        set_pending_file_selection(filename);
        pending_archive_plate_ = archive_plate;
        return true;
    }

    // Search for the file in the current file list
    for (size_t i = 0; i < file_list_.size(); ++i) {
        auto& file = file_list_[i];
        if (!file.is_dir && file.filename == filename) {
            // An archive opens on the plate asked for (a reprint of one): an
            // archive not read yet reads it that way, one already read shows it.
            if (archive_plate > 0) {
                file.archive_plate = archive_plate;
            }
            // Found it - simulate a file click
            spdlog::info("[{}] Programmatically selecting file: {}", get_name(), filename);
            handle_file_click(i);
            if (archive_plate > 0 && i < file_list_.size() && file_list_[i].archive) {
                show_archive_plate(i, archive_plate);
            }
            return true;
        }
    }

    spdlog::warn("[{}] File not found for selection: {}", get_name(), filename);
    return false;
}

void PrintSelectPanel::set_pending_file_selection(const std::string& filename) {
    pending_file_selection_ = filename;
    spdlog::info("[{}] Set pending file selection: '{}'", get_name(), filename);
}

// ============================================================================
// USB Source Methods (delegate to usb_source_ module)
// ============================================================================

void PrintSelectPanel::on_source_printer_clicked() {
    if (!usb_source_) {
        spdlog::warn("[{}] USB source module not initialized", get_name());
        return;
    }
    usb_source_->select_printer_source();
}

void PrintSelectPanel::on_source_usb_clicked() {
    if (!usb_source_) {
        spdlog::warn("[{}] USB source module not initialized", get_name());
        return;
    }
    usb_source_->select_usb_source();
}

void PrintSelectPanel::set_usb_manager(UsbManager* manager) {
    pending_usb_manager_ = manager;
    if (usb_source_) {
        usb_source_->set_usb_manager(manager);
    }
    spdlog::trace("[{}] UsbManager set (usb_source_={})", get_name(), usb_source_ != nullptr);
}

void PrintSelectPanel::on_usb_drive_inserted() {
    if (usb_source_) {
        usb_source_->on_drive_inserted();
    }
}

void PrintSelectPanel::on_usb_drive_removed() {
    if (usb_source_) {
        usb_source_->on_drive_removed();
    }
    // Note: The usb_source_ module handles switching to Printer source if needed,
    // and the on_source_changed callback triggers refresh_files()
}

#if defined(HELIX_PLATFORM_ESP32)
// No disk thumbnail cache on this platform, so the PNG bytes come straight off
// the HTTP lane and are decoded once at the card's size into a PSRAM-backed
// lv_image_dsc_t (see esp_psram_thumbnail.h), the size a prescaled .bin has
// elsewhere. A decode that fails leaves the placeholder until the card is next
// shown (sync_esp_thumbnails).
// The lane calls back on its own worker thread: the callbacks only build the
// image there and defer every member touch to the main thread.
PrintSelectPanel::EspThumbnailFetch
PrintSelectPanel::fetch_esp_thumbnail(size_t index, const std::string& filename,
                                      const std::string& thumb_path) {
    constexpr size_t kEsp32ThumbnailMaxBytes = 512 * 1024;
    // An error reported before the download call returns means nothing was
    // started: either the lane's queue was full, or the request was invalid.
    auto submitting = std::make_shared<std::atomic<bool>>(true);
    auto refused = std::make_shared<std::atomic<bool>>(false);
    auto rejected = std::make_shared<std::atomic<bool>>(false);
    auto tok = object_lifetime_.token();
    spdlog::debug("[{}] Fetching PSRAM thumbnail for {}: {}", get_name(), filename, thumb_path);
    const helix::ThumbnailTarget target = helix::ThumbnailProcessor::get_target_for_display();

    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    auto on_png = [this, tok, index, filename, target, slots = esp_slots_,
                   cancelled](const std::string& png_bytes) {
        helix::ThumbnailDecodeFailure failure{};
        if (cancelled->load()) {
            // Its card left the screen while this was downloading.
            tok.defer("PrintSelectPanel::on_psram_thumbnail_cancelled", [this]() {
                --esp_thumbnails_in_flight_;
                esp_lane_refused_ = false;
                sync_esp_thumbnails(esp_window_first_, esp_window_end_);
            });
            return;
        }
        auto thumb = helix::ui::EspPsramThumbnail::create_decoded(png_bytes, target.width,
                                                                  target.height, slots, failure);
        if (!thumb) {
            // Slots in use against the pool's size, and free PSRAM against
            // the decode floor, say which memory ran out.
            spdlog::warn("[PrintSelectPanel] Could not decode thumbnail {}: {} (slots {}/{} "
                         "in use, PSRAM free {})",
                         filename,
                         failure == helix::ThumbnailDecodeFailure::OutOfMemory
                             ? "out of memory"
                             : "corrupt or too large",
                         slots ? slots->in_use() : 0, slots ? slots->allocated() : 0,
                         heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        }
        tok.defer("PrintSelectPanel::on_psram_thumbnail_fetched",
                  [this, index, filename, cancelled, thumb = std::move(thumb)]() mutable {
                      --esp_thumbnails_in_flight_;
                      esp_lane_refused_ = false; // this fetch's lane slot is free
                      // Kept only while its card is still on screen and this is
                      // still the fetch it wants.
                      if (thumb && !cancelled->load() && index < file_list_.size() &&
                          file_list_[index].filename == filename &&
                          file_list_[index].esp_thumbnail_tried) {
                          file_list_[index].esp_thumbnail = std::move(thumb);
                          if (card_view_) {
                              card_view_->update_thumbnail(index, file_list_[index]);
                          }
                          // A detail view opened before its card's image
                          // arrived shows it now.
                          // Visibility, not detail_view_open_: Back pops the
                          // overlay without clearing that flag.
                          if (detail_view_ && detail_view_->is_visible() &&
                              lv_subject_get_int(&selected_has_thumbnail_subject_) == 0 &&
                              filename == selected_filename_buffer_ &&
                              show_esp_detail_thumbnail(filename.c_str())) {
                              lv_subject_set_int(&selected_has_thumbnail_subject_, 1);
                          }
                      }
                      sync_esp_thumbnails(esp_window_first_, esp_window_end_);
                  });
    };
    auto on_fail = [this, tok, index, filename, cancelled, submitting, refused,
                    rejected](const MoonrakerError& error) {
        if (submitting->load()) {
            if (error.type == MoonrakerErrorType::QUEUE_FULL) {
                refused->store(true);
            } else {
                rejected->store(true);
                spdlog::debug("[PrintSelectPanel] PSRAM thumbnail fetch failed for {}: {}",
                              filename, error.message);
            }
            return;
        }
        spdlog::debug("[PrintSelectPanel] PSRAM thumbnail fetch failed for {}: {}", filename,
                      error.message);
        tok.defer(
            "PrintSelectPanel::on_psram_thumbnail_failed", [this, index, filename, cancelled]() {
                --esp_thumbnails_in_flight_;
                esp_lane_refused_ = false;
                const bool shown = index < file_list_.size() &&
                                   file_list_[index].filename == filename &&
                                   file_list_[index].esp_thumbnail_tried;
                if (helix::card_thumbnail_refetch_after_error(
                        shown, cancelled->load(), shown && file_list_[index].esp_fetch_retried)) {
                    // A stalled or failed download: fetched again below,
                    // not left a placeholder.
                    file_list_[index].esp_thumbnail_tried = false;
                    file_list_[index].esp_fetch_retried = true;
                }
                sync_esp_thumbnails(esp_window_first_, esp_window_end_);
            });
    };
    // A .3mf's render is an entry of its archive, read in one range.
    const PrintFileData& file = file_list_[index];
    const auto* plate =
        file.archive ? helix::three_mf::find_plate(*file.archive, file.archive_plate) : nullptr;
    const helix::zip::ZipEntry* entry = plate ? helix::three_mf::plate_thumbnail(*plate) : nullptr;
    if (entry) {
        api_->transfers().download_file_range(
            "gcodes", helix::gcode::join_gcode_path(current_path_, filename), entry->lh_offset,
            static_cast<size_t>(helix::zip::entry_read_span(*entry)),
            [on_png, e = *entry](const std::string& bytes) {
                // A deflated render inflates through the ROM's tinfl, its
                // state and window in PSRAM: about 43KB beside the PNG.
                helix::zip::ZipError err = helix::zip::ZipError::None;
                std::string png;
                if (!helix::three_mf::entry_payload(bytes, e, kEsp32ThumbnailMaxBytes, png, err)) {
                    png.clear();
                }
                on_png(png);
            },
            on_fail, cancelled);
    } else {
        api_->transfers().download_file_partial("gcodes", thumb_path, kEsp32ThumbnailMaxBytes,
                                                on_png, on_fail, cancelled);
    }
    submitting->store(false);
    if (refused->load()) {
        return EspThumbnailFetch::QueueFull;
    }
    if (rejected->load()) {
        return EspThumbnailFetch::Failed;
    }
    file_list_[index].esp_fetch_cancel = std::move(cancelled);
    ++esp_thumbnails_in_flight_;
    return EspThumbnailFetch::Started;
}

void PrintSelectPanel::cancel_esp_fetch(PrintFileData& f) {
    if (f.esp_fetch_cancel) {
        f.esp_fetch_cancel->store(true);
        f.esp_fetch_cancel.reset();
    }
}

void PrintSelectPanel::publish_esp_detail_thumbnail(
    std::shared_ptr<helix::ui::EspPsramThumbnail> next) {
    helix::republish_held(esp_detail_thumbnail_, std::move(next),
                          [this](const std::shared_ptr<helix::ui::EspPsramThumbnail>& thumb) {
                              lv_subject_set_pointer(
                                  &selected_detail_thumbnail_subject_,
                                  thumb ? const_cast<lv_image_dsc_t*>(thumb->dsc()) : nullptr);
                          });
}

bool PrintSelectPanel::show_esp_detail_thumbnail(const char* filename) {
    for (const PrintFileData& f : file_list_) {
        if (f.esp_thumbnail && f.filename == filename) {
            publish_esp_detail_thumbnail(f.esp_thumbnail);
            return true;
        }
    }
    return false;
}

void PrintSelectPanel::release_esp_detail_thumbnail() {
    if (esp_detail_thumbnail_) {
        lv_subject_set_int(&selected_has_thumbnail_subject_, 0);
        publish_esp_detail_thumbnail(nullptr);
    }
}

void PrintSelectPanel::release_esp_card_thumbnails() {
    release_esp_detail_thumbnail();
    esp_window_first_ = 0;
    esp_window_end_ = 0;
    for (PrintFileData& f : file_list_) {
        cancel_esp_fetch(f);
        f.esp_thumbnail.reset();
        f.esp_thumbnail_tried = false;
        f.esp_fetch_retried = false;
    }
    if (card_view_) {
        card_view_->release_esp_thumbnails();
    }
    esp_slots_.reset();
    esp_lane_refused_ = false;
    esp_lane_retry_timer_.reset();
}

void PrintSelectPanel::sync_esp_thumbnails(size_t first, size_t end, bool keep_off_screen) {
    const helix::ThumbnailTarget target = helix::ThumbnailProcessor::get_target_for_display();
    const size_t estimate = helix::rgb565a8_size({target.width, target.height});
    if (esp_slots_ && esp_slots_->slot_bytes() != estimate) {
        // Thumbnails at the old card size hold the old pool's slots. Kept beside
        // a new pool, the card budget would be spent twice over.
        release_esp_card_thumbnails();
    }
    esp_window_first_ = first;
    esp_window_end_ = end;
    ++esp_show_tick_;

    std::vector<helix::CardThumbnailState> states(file_list_.size());
    for (size_t i = 0; i < file_list_.size(); ++i) {
        PrintFileData& f = file_list_[i];
        if (i >= first && i < end) {
            f.esp_thumbnail_shown = esp_show_tick_;
        }
        const auto* plate =
            f.archive ? helix::three_mf::find_plate(*f.archive, f.archive_plate) : nullptr;
        states[i].fetchable = !f.is_dir && (!f.original_thumbnail_url.empty() ||
                                            (plate && helix::three_mf::plate_thumbnail(*plate)));
        states[i].tried = f.esp_thumbnail_tried;
        states[i].held = f.esp_thumbnail ? f.esp_thumbnail->bytes() : 0;
        states[i].last_shown = f.esp_thumbnail_shown;
    }
    const helix::CardThumbnailPlan plan = helix::plan_card_thumbnails(
        states, first, end, static_cast<size_t>(std::max(esp_thumbnails_in_flight_, 0)), estimate,
        helix::kCardThumbnailBudget, esp_lane_refused_, keep_off_screen);
    if (!plan.fetch.empty() && !esp_slots_) {
        // One slot per card the budget allows.
        esp_slots_ = std::make_shared<helix::ThumbnailSlotPool>(
            estimate, helix::kCardThumbnailBudget / estimate,
            [](size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); },
            [](void* p) { heap_caps_free(p); });
    }

    // A card the plan drops fetches again when it comes back.
    for (size_t i : plan.drop) {
        cancel_esp_fetch(file_list_[i]);
        file_list_[i].esp_thumbnail.reset();
        file_list_[i].esp_thumbnail_tried = false;
        file_list_[i].esp_fetch_retried = false;
    }
    if (!keep_off_screen && esp_slots_) {
        esp_slots_->trim(); // the memory, not just the thumbnails, goes back
    }
    for (size_t i : plan.fetch) {
        PrintFileData& f = file_list_[i];
        f.esp_thumbnail_tried = true;
        if (fetch_esp_thumbnail(i, f.filename, f.original_thumbnail_url) ==
            EspThumbnailFetch::QueueFull) {
            // The lane is full: fetch again once one of ours completes, or
            // after a pause when none is in flight to free a slot.
            f.esp_thumbnail_tried = false;
            esp_lane_refused_ = true;
            if (esp_thumbnails_in_flight_ <= 0 && !esp_lane_retry_timer_) {
                esp_lane_retry_timer_.reset(lv_timer_create(
                    [](lv_timer_t* timer) {
                        auto* self = static_cast<PrintSelectPanel*>(lv_timer_get_user_data(timer));
                        self->esp_lane_retry_timer_.release(); // one-shot: LVGL deletes it
                        self->esp_lane_refused_ = false;
                        self->sync_esp_thumbnails(self->esp_window_first_, self->esp_window_end_);
                    },
                    kEspLaneRetryMs, this));
                lv_timer_set_repeat_count(esp_lane_retry_timer_.get(), 1);
            }
            break;
        }
    }
}
#endif
