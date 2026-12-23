// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file print_preview_controller.h
 * @brief What the print-status preview shows for the running print.
 *
 * Owns the two "what is on screen" markers (thumbnail and G-code geometry), the
 * debounced G-code load, the viewer hand-off and the per-tool colors. The panel
 * keeps the widget tree and the view-mode decision; this reconciles the preview
 * widgets against PrinterState's effective print filename and asks the panel to
 * switch view modes through Host.
 *
 * @threading Main thread only.
 */

#pragma once

#include "ui_widget_ref.h"

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "gcode_preview_fetcher.h"
#include "lvgl.h"
#include "print_lifecycle_state.h"

#if defined(HELIX_PLATFORM_ESP32)
#include "esp_psram_thumbnail.h"
#endif

#include <functional>
#include <memory>
#include <string>

namespace helix {
class PrinterState;
} // namespace helix

namespace helix::ui {

class PrintPreviewController {
  public:
    /// What the panel does on the controller's behalf.
    struct Host {
        /// Switch between the thumbnail and the G-code viewer.
        std::function<void(bool show_viewer)> show_viewer;
        /// The viewer finished loading a parsed file; re-derive whatever reads it.
        std::function<void()> parsed_file_loaded;
        /// Is the panel on screen? A G-code load is only queued while it is.
        std::function<bool()> is_active;
    };

    PrintPreviewController(std::string log_tag, PrinterState& printer_state,
                           PrintLifecycleState& lifecycle, Host host);
    ~PrintPreviewController();

    PrintPreviewController(const PrintPreviewController&) = delete;
    PrintPreviewController& operator=(const PrintPreviewController&) = delete;

    void set_api(IMoonrakerAPI* api) {
        api_ = api;
        fetcher_.set_api(api);
    }

    /// Point the controller at the panel's preview widgets. Any may be null.
    /// @p checklist_thumbnail is the pre-print checklist's picture: it binds
    /// the thumbnail path itself, and is written here only on firmware, where
    /// the image is a PSRAM buffer no path names.
    void attach_widgets(lv_obj_t* thumbnail, lv_obj_t* viewer,
                        lv_obj_t* checklist_thumbnail = nullptr);

    /// Forget the widgets before their tree is deleted: the viewer must not
    /// report a load into a controller whose widgets are gone.
    void detach_widgets();

    /// The widget tree is gone: drop the widgets, every pending load and both
    /// markers, so the next open reloads everything.
    void on_tree_destroyed();

    /// The tree is being re-created at once (a layout change): park the parsed
    /// G-code the viewer holds, so the new tree's load adopts it instead of
    /// downloading and parsing the file again. Call before on_tree_destroyed().
    void park_for_new_tree();

    /// Reconcile the thumbnail and the G-code viewer against the effective
    /// print. Reads the ACTUAL widget state, so it is safe and idempotent to
    /// call at any time and self-heals after a destroy-on-close.
    void ensure_current();

    /// Drop parsed G-code, parked or in the viewer, when preview_viewer_enabled() is false.
    void release_if_viewer_disabled();

    /// The print's filename changed: drop whichever marker is stale, then
    /// reconcile.
    void on_filename_changed();

    /// The shared thumbnail subject published @p path.
    void on_thumbnail_published(const char* path);

    /// Re-apply the thumbnail we already hold to a freshly built tree.
    void restore_cached_thumbnail();

    /// Point a blank thumbnail widget at the image we hold, if any.
    void reapply_thumbnail_if_blank();

#if defined(HELIX_PLATFORM_ESP32)
    /// Pull the PSRAM thumbnail from PrinterState and show it, or release the
    /// held one when PrinterState has cleared it.
    void apply_psram_thumbnail();
    void release_psram_thumbnail();
#endif

    /// Fetch @p filename's G-code and load it into the viewer.
    void load_for_viewing(const std::string& filename);

    /// Load the local file @p file_path into the viewer as print @p print_filename's
    /// G-code. @p layer_index_sidecar: the plugin's layer index for it, or empty.
    void load_file(const char* file_path, const std::string& print_filename,
                   std::string layer_index_sidecar = {});

    /// Re-color the viewer's extrusion with the AMS lane colors.
    bool apply_tool_colors();

    /// The viewer lost its geometry (memory reclaim, leaving a finished print):
    /// the next reconcile must reload it. The thumbnail survives.
    void forget_gcode() {
        gcode_displayed_file_.clear();
    }

    /// The print ended: drop pending loads, the copy on disk and the held image.
    void on_print_ended();

    /// Delete a queued debounced load.
    void cancel_pending_load();

    /// Whether the G-code loads, and its render keeps up, while the panel is
    /// hidden: a viewer whose frames can be shared (gcode_viewer_shares_frames),
    /// while a job holds the machine and a print_render_view exists to show
    /// it. A 3D viewer on a constrained device never does (frames_shareable).
    bool load_while_hidden() const;

    /// Keep the shared render current: a tick that advances the hidden
    /// viewer's render and republishes it to ActivePrintRender. Runs while
    /// background_pump_wanted(); stops itself otherwise.
    void ensure_background_pump();

    /// Stop that tick. Safe from a destructor and from inside lv_timer_handler.
    void cancel_background_pump();

    /// One tick: sync a paused viewer to the print's layer, advance its
    /// render (gcode_viewer_pump_offscreen_progress), and republish it. The panel forwards layers
    /// only while shown.
    void pump_background_render();

    /// The tick is armed.
    bool background_pump_running() const {
        return background_pump_timer_ != nullptr;
    }

    /// Delete the G-code copy this controller downloaded.
    void discard_file() {
        fetcher_.discard_file();
    }

    /// File whose image is in the thumbnail widget.
    const std::string& displayed_file() const {
        return displayed_file_;
    }
    /// File whose geometry is in the viewer.
    const std::string& gcode_displayed_file() const {
        return gcode_displayed_file_;
    }
    /// Path most recently accepted from the shared thumbnail subject.
    const std::string& cached_thumbnail_path() const {
        return cached_thumbnail_path_;
    }

  private:
    bool is_load_for_effective_print(const std::string& print_filename) const;
    /// load_while_hidden() and the viewer holds a loaded file.
    bool background_pump_wanted() const;
    bool try_adopt_handoff(const std::string& filename);
    void schedule_deferred_load();
    static void on_viewer_loaded(lv_obj_t* viewer, void* user_data, bool success);

    std::string log_tag_;
    PrinterState& printer_state_;
    PrintLifecycleState& lifecycle_;
    Host host_;
    IMoonrakerAPI* api_ = nullptr;
    GcodePreviewFetcher fetcher_;

    helix::ui::WidgetRef print_thumbnail_;
    helix::ui::WidgetRef gcode_viewer_;
    helix::ui::WidgetRef checklist_thumbnail_;

    std::string displayed_file_;
    std::string gcode_displayed_file_;
    /// Print whose G-code the viewer's current load is for. load_file() writes
    /// it in the same call that starts the viewer load, and the viewer reports
    /// only its newest load, so the load callback always reads the name of the
    /// load it is reporting.
    std::string gcode_load_filename_;
    std::string cached_thumbnail_path_;

    /// File to load once the debounce timer fires.
    std::string pending_gcode_filename_;
    /// One-shot debounce for the G-code load: a longer delay while the printer
    /// is still homing and heating keeps the download out of that memory spike.
    lv_timer_t* gcode_load_timer_ = nullptr;

    /// Repeating tick of the shared render (kBackgroundPumpMs).
    lv_timer_t* background_pump_timer_ = nullptr;
    /// ActivePrintRender's view count: a tile appearing restarts the hidden render.
    ObserverGuard views_observer_;

#if defined(HELIX_PLATFORM_ESP32)
    /// PSRAM-resident thumbnail shown in print_thumbnail_. There is no cache
    /// file on this platform; this reference keeps the image buffer alive.
    /// Main-thread only (its destructor drops the LVGL image cache entry).
    std::shared_ptr<EspPsramThumbnail> esp_thumbnail_;
#endif

    AsyncLifetimeGuard lifetime_;
};

} // namespace helix::ui
