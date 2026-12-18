// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_heater_icon_binder.h"
#include "ui_runout_guidance_modal.h"
#include "ui_widget_ref.h"

#include "async_lifetime_guard.h"
#include "core/coalesced_timer.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "panel_widget.h"
#include "print_history_manager.h"
#include "print_lifecycle_state.h" // PrintState, job_holds_machine
#include "src/ui/panel_widgets/print_status_widget_layout.h"
#include "src/ui/panel_widgets/tip_line.h"
#include "subject_managed_panel.h"
#if defined(HELIX_PLATFORM_ESP32)
#include "esp_psram_thumbnail.h"
#endif

#include <atomic>
#include <cstdint>
#include <ctime>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace helix {

class PrinterState;

/// The idle tile's text for the newest reprintable print.
struct LastPrintText {
    std::string filename;
    std::string when;
    std::string meta;
};

/// Decides the idle tile's text for `job`. `now_s` is the current Unix time in
/// seconds, passed in so every branch is reachable from a test.
[[nodiscard]] LastPrintText describe_last_print(const PrintHistoryJob& job, double now_s);

/// "Good morning" from 5:00, "Good afternoon" from 12:00, "Good evening" from 17:00
/// until 5:00, for a local @p hour of 0 to 23.
[[nodiscard]] const char* greeting_for_hour(int hour);

/// Print Status home tile. Idle it offers the file list and a reprint of the last
/// print; while a job holds the machine it shows the progress, the finish time and
/// Pause and Stop. What shows at each size is decide_print_status_widget_layout().
class PrintStatusWidgetTestAccess;

class PrintStatusWidget : public PanelWidget {
    friend class PrintStatusWidgetTestAccess;

  public:
    explicit PrintStatusWidget(const std::string& instance_id);
    ~PrintStatusWidget() override;

    void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) override;
    void detach() override;
    void on_activate() override;
    void on_deactivate() override;
    void set_config(const nlohmann::json& config) override;
    bool has_edit_configure() const override {
        return true;
    }
    /// Flips whether the idle tile shows tips, saves it and asks for a rebuild.
    bool on_edit_configure() override;
    void on_size_changed(int colspan, int rowspan, int width_px, int height_px) override;
    /// Refuses a box that holds neither the idle tile's buttons nor the
    /// printing tile's progress line.
    bool fits_at(int width_px, int height_px) const override;
    /// Factory-registration key. Callers scanning a widget list match on id()
    /// and static_cast: the firmware builds -fno-rtti.
    static constexpr const char* kWidgetId = "print_status";
    /// Config key: the idle tile shows a rotating tip and a greeting. On unless set false.
    static constexpr const char* kConfigIdleTips = "idle_tips";

    /// Re-check runout condition after wizard completion
    void trigger_idle_runout_check();

    /// The layout this copy last published.
    [[nodiscard]] const PrintStatusWidgetLayoutVerdict& verdict() const {
        return verdict_;
    }

    static void print_card_clicked_cb(lv_event_t* e);
    static void print_files_cb(lv_event_t* e);
    static void reprint_cb(lv_event_t* e);

    /// Whether a history entry is the active print. Moonraker records the name
    /// print_stats reported (@p raw_file), which for a rewritten copy differs
    /// from the print's identity (@p identity_file); either one matches.
    [[nodiscard]] static bool history_job_is_active_print(const std::string& history_file,
                                                          const std::string& raw_file,
                                                          const std::string& identity_file);

    /// Whether the idle tile shows the active print's thumbnail rather than
    /// resolving one from history. The thumbnail must have been loaded for the
    /// print (@p thumbnail_file == @p identity_file). While print_stats says
    /// complete that print is the finished one; otherwise the history head
    /// (@p history_file, "" when history has none) has to name it.
    [[nodiscard]] static bool idle_card_shows_active_thumbnail(PrintState state,
                                                               const std::string& history_file,
                                                               const std::string& raw_file,
                                                               const std::string& identity_file,
                                                               const std::string& thumbnail_file);

  protected:
    void on_hooked_root_deleted() override;

  private:
    void publish_tile_subjects();
    /// Wires what the printing branch needs from C++ (the heater glyph tints, the
    /// bar's pause ticks), once each time the branch is built.
    void bind_active_branch();

    enum class TileState { Idle, Printing, Preparing };
    /// Printing covers paused; preparing is a job in its pre-print phases.
    [[nodiscard]] TileState tile_state() const;
    /// The print has objects to skip, so the control row adds Skip.
    [[nodiscard]] bool skip_offered() const;
    /// @p skip: the control row carries Skip as a third button. @p tips: the idle tile
    /// shows its tip and greeting; off for fits_at(), which the tip never decides.
    [[nodiscard]] PrintStatusWidgetLayoutVerdict decide(int width_px, int height_px,
                                                        TileState state, bool big_tile, bool skip,
                                                        bool tips = false) const;
    void schedule_refresh();
    void refresh();

    void handle_print_card_clicked();
    void handle_print_files();
    void handle_reprint();
    void on_print_state_changed(PrintState state);
    static void update_idle_text();
    /// Runs the tip line and holds the lifetime totals exactly while the idle
    /// tile with tips is on screen; stops both otherwise.
    void sync_idle_tips();
    /// The greeting for the time of day and the lifetime totals line.
    void update_greeting();

    [[nodiscard]] std::string get_last_print_thumbnail_path() const;
    /// Source gcode mtime for the history entry get_last_print_thumbnail_path()
    /// resolved from, or 0 when history is unavailable or Moonraker omitted it.
    /// Feeds ThumbnailRequest::source_modified so a re-slice under the same
    /// filename invalidates the cached render instead of being served forever.
    [[nodiscard]] time_t get_last_print_source_modified() const;
    /// The larger of the idle pictures' boxes, which sizes the render fetched.
    void idle_thumb_box(int& w, int& h) const;
    /// The image widgets showing the active print and the idle print.
    [[nodiscard]] std::vector<lv_obj_t*> active_thumbs() const;
    [[nodiscard]] std::vector<lv_obj_t*> idle_thumbs() const;
#if defined(HELIX_PLATFORM_ESP32)
    /// Pull the current PSRAM thumbnail from PrinterState, hold a reference,
    /// and point the active thumbs at its descriptor. Main thread only.
    void apply_esp_psram_thumbnail();
    /// Point every thumb still showing @p dsc back at the placeholder, so the
    /// buffer behind it can be released. lv_image stores a variable source as
    /// the raw pointer.
    void unpoint_thumbs_from(const void* dsc);
    /// Show the active print's PSRAM thumbnail on the idle thumbs when the
    /// history head is that print, which is how a finished print looks. False
    /// when it is not available, leaving the history resolve.
    bool show_finished_print_image();
#endif
    void reset_print_card_to_idle();
    /// Publish one resolved idle thumbnail to every idle picture.
    void set_thumb_on_widgets(const char* src);
    void publish_idle_render(const std::string& key, time_t source_modified,
                             const std::string& src);
    // Schedule reset_print_card_to_idle() on the next LVGL tick. Required when
    // called from UpdateQueue::process_pending() contexts (subject observers,
    // token.defer bodies): it does a synchronous lv_image_set_src which cascades
    // into lv_obj_update_layout up to the page grid; if populate_page is
    // mid-rebuild, grid_update reads freed track data and SIGSEGVs.
    void defer_reset_print_card_to_idle();
    // Same next-tick escape for the active-print thumbnail.
    void defer_apply_active_thumbnail();
    void apply_active_thumbnail();

    void check_and_show_idle_runout_modal();
    void show_idle_runout_modal();
    /**
     * @brief Dispatch the idle runout dialog's "Load filament" action.
     *
     * Goes through the shared plan_load() ladder: AMS backend, then the
     * configured LOAD_FILAMENT macro, then raw gcode. It does not navigate to
     * the Filament panel: that leaves the user to find the Load button
     * themselves. ParamPolicy::Suppress, and a refusal never navigates. Main
     * thread only.
     */
    void dispatch_load();

    helix::ui::WidgetRef widget_obj_;
    helix::ui::WidgetRef parent_screen_;
    PrinterState& printer_state_;

    // Per-copy subjects, published as <prefix>_tile_<name>; instance_subjects() owns them.
    lv_subject_t* rung_subject_ = nullptr;
    lv_subject_t* active_subject_ = nullptr;
    lv_subject_t* show_thumb_subject_ = nullptr;
    lv_subject_t* show_detail_subject_ = nullptr;
    lv_subject_t* show_controls_subject_ = nullptr;
    lv_subject_t* labelled_subject_ = nullptr;
    lv_subject_t* show_up_next_subject_ = nullptr;
    lv_subject_t* show_temps_subject_ = nullptr;
    lv_subject_t* skip_subject_ = nullptr;
    lv_subject_t* show_tip_subject_ = nullptr;
    lv_subject_t* show_greeting_subject_ = nullptr;
    lv_subject_t* greeting_full_subject_ = nullptr;
    lv_subject_t* greeting_subject_ = nullptr;
    lv_subject_t* lifetime_subject_ = nullptr;

    bool idle_tips_ = true;
    bool on_screen_ = false;
    bool tips_running_ = false;
    TipLine tip_line_;
    std::function<void()> totals_listener_;

    bool is_active_ = false;
    int granted_w_ = 0;
    int granted_h_ = 0;
    bool big_tile_ = false;
    PrintStatusWidgetLayoutVerdict verdict_{};

    ObserverGuard print_state_observer_;
    ObserverGuard print_thumbnail_path_observer_;
    ObserverGuard start_phase_observer_;
    ObserverGuard job_queue_count_observer_;
    ObserverGuard objects_observer_;
    ObserverGuard language_observer_;
    ObserverGuard filament_runout_observer_;
    ObserverGuard connection_observer_;
#if defined(HELIX_PLATFORM_ESP32)
    ObserverGuard print_psram_thumb_observer_;
    /// PSRAM-resident thumbnail the active thumbs show, and the idle thumbs
    /// while they show the finished print. There is no cache file on this
    /// platform, so this shared_ptr is what keeps the image src's buffer alive.
    std::shared_ptr<helix::ui::EspPsramThumbnail> esp_thumbnail_;
#endif

    helix::AsyncLifetimeGuard lifetime_;

    // Per copy: a recycled successor's binders are its own, so a late
    // LV_EVENT_DELETE on this tree cannot disturb them.
    helix::ui::HeaterIconBinder nozzle_icon_binder_;
    helix::ui::HeaterIconBinder bed_icon_binder_;
    helix::ui::HeaterIconBinder chamber_icon_binder_;
    helix::ui::WidgetRef wired_temps_; ///< the temperature row the binders tint
    helix::ui::WidgetRef wired_bar_;   ///< the progress bar carrying pause ticks

    // Supersedes in-flight idle thumbnail loads; per copy, so two tiles resolve
    // independently instead of cancelling each other's fetch.
    std::atomic<uint32_t> idle_thumb_generation_{0};

    // The last-print render this copy last published: its cache key, the source
    // stamp it was validated against and the image path. Empty key while the
    // placeholder is up. A re-resolve of that same render that misses the cache
    // refetches behind it instead of putting the placeholder back, as long as
    // the image file is still there.
    struct ShownIdleThumb {
        std::string key;
        time_t source_modified = 0;
        std::string src;
    };
    ShownIdleThumb shown_idle_thumb_;

    helix::ui::CoalescedTimer idle_reset_timer_{0};
    helix::ui::CoalescedTimer active_apply_timer_{0};
    helix::ui::CoalescedTimer refresh_timer_{0};

    helix::HistoryChangedCallback history_changed_cb_;

    RunoutGuidanceModal runout_modal_;
    bool runout_modal_shown_ = false;
    /// Set once this widget has seen the runout sensor report filament present.
    /// It separates the two ways the sensor can read empty while idle: an edge
    /// this widget watched happen, and a state it found on arrival.
    bool saw_filament_present_ = false;
};

/// The tile's sizes the layout tests and the widget share: the theme's
/// measurements of each part panel_widget_print_status.xml draws.
struct PrintStatusTileParts {
    RungNeeds idle;
    RungNeeds active;
    RungNeeds preparing; ///< the pre-print phase block in the progress line's place
    PrintTileRow idle_detail;
    PrintTileRow active_detail;
    int control_button_w = 0;          ///< one icon-only Pause/Stop/Skip button
    int control_labelled_button_w = 0; ///< one such button with its caption
    int control_gap = 0;
    int controls_h = 0; ///< the row, its gap above included
    int idle_labelled_w = 0;
    PrintTileRow up_next;
    PrintTileRow temps;
    int thumb_min_h = 0;
};
[[nodiscard]] PrintStatusTileParts measure_print_status_tile_parts();

void register_print_status_widget();

} // namespace helix
