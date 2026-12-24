// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_calibration_holds.h"
#include "ui_widget_ref.h"

#include "calibration_types.h" // For ScrewTiltResult
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"

#include <array>
#include <string>
#include <vector>

namespace helix {
class IMoonrakerClient;
class IMoonrakerAPI;
} // namespace helix

/**
 * @file ui_panel_screws_tilt.h
 * @brief Screws Tilt Adjust panel for manual bed leveling
 *
 * Interactive panel that guides the user through the SCREWS_TILT_CALCULATE
 * workflow. Shows a visual bed diagram with screw positions and adjustment
 * indicators, supporting an iterative probe-adjust-reprobe workflow.
 *
 * ## State Machine:
 * - IDLE: Shows instructions and Start button
 * - PROBING: Waiting for SCREWS_TILT_CALCULATE to complete
 * - RESULTS: Showing bed diagram and adjustment values (with success banner if all level)
 * - ERROR: Something went wrong
 *
 * ## Usage:
 * ```cpp
 * helix::ui::open_screws_tilt_panel(parent_screen); // set_client() + show()
 * ```
 */
class ScrewsTiltPanel : public OverlayBase {
  public:
    /**
     * @brief Panel state machine states
     */
    enum class State {
        IDLE,    ///< Ready to start, showing instructions
        PROBING, ///< SCREWS_TILT_CALCULATE running
        RESULTS, ///< Showing adjustment results (with optional success banner)
        ERROR    ///< Error occurred
    };

    ScrewsTiltPanel() = default;
    ~ScrewsTiltPanel() override;

    //
    // OverlayBase Interface
    //

    /**
     * @brief Initialize subjects for reactive XML bindings
     *
     * Must be called BEFORE XML creation (from register_callbacks).
     * Subject bindings are resolved at XML parse time.
     */
    void init_subjects() override;

    /**
     * @brief Deinitialize subjects to disconnect observers before destruction
     */
    void deinit_subjects();

    /**
     * @brief Create overlay UI from XML
     *
     * @param parent Parent screen widget to attach overlay to
     * @return Root object of overlay, or nullptr on failure
     */
    lv_obj_t* create(lv_obj_t* parent) override;

    const char* xml_component() const override {
        return "screws_tilt_panel";
    }
    bool destroy_on_close() const override {
        return true;
    }

    const char* get_name() const override {
        return "Screws Tilt Adjust";
    }

    /**
     * @brief Called when overlay becomes visible
     *
     * Resets probe count and state to IDLE, except on a wake from the
     * screensaver, which keeps the session and redraws its results.
     */
    void on_activate() override;

    /**
     * @brief Called when overlay is being hidden
     *
     * Aborts a running probe unless the overlay is only suspended (screensaver),
     * and clears the drawn results; screw_results_ stays for the wake.
     */
    void on_deactivating(DeactivateReason reason) override;

    /**
     * @brief Clean up resources for async-safe destruction
     */
    void cleanup() override;

    //
    // Public API
    //

    /**
     * @brief Set Moonraker client and API references
     *
     * @param client Moonraker client for sending commands
     * @param api Moonraker API for calculate_screws_tilt()
     */
    void set_client(helix::IMoonrakerClient* client, helix::IMoonrakerAPI* api) {
        client_ = client;
        api_ = api;
    }

    /**
     * @brief Get current panel state
     * @return Current State
     */
    [[nodiscard]] State get_state() const {
        return state_;
    }

    /**
     * @brief Called when screws tilt calculation completes successfully
     * @param results Vector of screw adjustment results
     */
    void on_screws_tilt_results(const std::vector<ScrewTiltResult>& results);

    /**
     * @brief Called when screws tilt calculation fails
     * @param message Error message
     */
    void on_screws_tilt_error(const std::string& message);

    //
    // Event Handlers (public for XML event_cb callbacks)
    //

    void handle_start_clicked();
    void handle_cancel_clicked();
    void handle_reprobe_clicked();
    void handle_done_clicked();
    void handle_retry_clicked();

    /// Open the share modal: full result set as text + QR for a phone.
    void handle_share_clicked();

    /// What a state holds: PROBING moves the machine; RESULTS waits on the user
    /// turning screws, so the screen stays awake.
    [[nodiscard]] static helix::calibration::StageNeeds stage_needs(State state);

  private:
    helix::calibration::StageHolds holds_;
    // State management
    State state_ = State::IDLE;
    void set_state(State new_state);

    // Command helpers
    void start_probing();
    /// start_probing() once the bed is known clear.
    void probe_once_bed_clear();
    void start_screws_tilt_command();
    void cancel_probing();

    // UI setup (called by create())
    void setup_widgets();

    // UI update helpers
    void populate_results(const std::vector<ScrewTiltResult>& results);
    void clear_results();
    void update_screw_diagram();
    void create_tilt_surface();
    void create_screw_indicator(size_t index, const ScrewTiltResult& screw, bool in_spec,
                                bool is_worst);
    [[nodiscard]] lv_color_t get_adjustment_color(const ScrewTiltResult& screw, bool in_spec,
                                                  bool is_worst_screw) const;

    /**
     * @brief Ask Klipper for the bed screw thread so the tolerance is pitch-aware
     *
     * Reads `configfile.settings.screws_tilt_adjust.screw_thread`. There is no
     * cached configfile, so this issues its own printer.objects.query. Falls
     * back to Klipper's own M3 default when the section is absent.
     */
    void query_screw_thread();

    /// The intro's "last checked" caption and time line, in the current language.
    void refresh_intro();

    // Widget references
    // Note: overlay_root_ inherited from OverlayBase
    helix::IMoonrakerClient* client_ = nullptr;
    helix::IMoonrakerAPI* api_ = nullptr;

    // Results UI elements
    lv_obj_t* bed_diagram_container_ = nullptr;
    lv_obj_t* results_instruction_ = nullptr;

    // Bed surface shaded by height, beneath the indicators
    helix::ui::WidgetRef tilt_surface_;

    // Dynamic screw indicators (bed diagram only - positions vary)
    std::vector<helix::ui::WeakWidget> screw_indicators_;

    // Screw row dot widgets (for color updates - XML handles text via subjects)
    std::array<lv_obj_t*, 4> screw_dots_ = {nullptr, nullptr, nullptr, nullptr};

    void on_ui_destroyed() override {
        bed_diagram_container_ = nullptr;
        results_instruction_ = nullptr;
        screw_dots_.fill(nullptr);
    }

    // Subjects for reactive screw list (4 slots max)
    static constexpr size_t kMaxScrews = 4;
    static constexpr size_t kScrewNameBufSize = 32;
    static constexpr size_t kScrewAdjBufSize = 24; // "Tighten ¼ turn" etc.

    std::array<helix::Subject, kMaxScrews> screw_visible_subjects_{};
    std::array<helix::Subject, kMaxScrews> screw_name_subjects_{};
    std::array<helix::Subject, kMaxScrews> screw_adjustment_subjects_{};

    // Fixed char arrays for string subjects (LVGL requires stable buffers)
    char screw_name_bufs_[kMaxScrews][kScrewNameBufSize] = {};
    char screw_adj_bufs_[kMaxScrews][kScrewAdjBufSize] = {};

    // Subjects for status labels
    static constexpr size_t kProbeCountBufSize = 64;
    static constexpr size_t kErrorMsgBufSize = 256;
    helix::Subject state_subject_{}; ///< 0=IDLE, 1=PROBING, 2=RESULTS, 3=ERROR
    helix::Subject probe_count_subject_{};
    helix::Subject error_message_subject_{};
    helix::Subject recenter_hint_subject_{};   ///< Alternative that turns fewer screws
    helix::Subject recenter_hint_available_{}; ///< 1 when the hint is worth showing
    helix::Subject results_is_leveled_subject_{};
    helix::Subject tilt_spread_subject_{}; ///< "Corners differ by 0.23 mm"
    static constexpr size_t kTiltSpreadBufSize = 64;
    char tilt_spread_buf_[kTiltSpreadBufSize] = {};
    char probe_count_buf_[kProbeCountBufSize] = {};
    char error_message_buf_[kErrorMsgBufSize] = {};
    static constexpr size_t kRecenterHintBufSize = 160;
    char recenter_hint_buf_[kRecenterHintBufSize] = {};

    // The intro: what printer.cfg says about the screws, and when they were last checked
    helix::Subject intro_screw_count_{}; ///< screwN entries in the config; 0 until known
    helix::Subject intro_thread_{};      ///< screw_thread as configured ("CW-M3")
    helix::Subject intro_caption_{};
    helix::Subject intro_time_{};
    helix::Subject intro_plate_off_{};    ///< 1 when the probing needs the build plate off the bed
    helix::Subject intro_step_nums_[3]{}; ///< numbers of the three steps, after the plate step
    char intro_thread_buf_[24] = {};
    char intro_caption_buf_[128] = {};
    char intro_time_buf_[96] = {};
    char intro_step_num_bufs_[3][4] = {};

    // Screw data
    std::vector<ScrewTiltResult> screw_results_;

    /// Level verdict for screw_results_, recomputed on every probe.
    ScrewLevelReport level_report_;

    /// Bed screw pitch from configfile; Klipper's M3 default until the query lands.
    float screw_pitch_mm_ = kScrewPitchDefaultMm;

    // Tracking
    int probe_count_ = 0;

    // RAII subject manager for automatic cleanup
    SubjectManager subjects_;
};

// Global instance accessor
// Defined out of line: the ESP32 build, which excludes this panel, supplies its own.
ScrewsTiltPanel& get_global_screws_tilt_panel();

namespace helix::ui {
/// Open the Screws Tilt panel over @p parent_screen, wired to the active API.
void open_screws_tilt_panel(lv_obj_t* parent_screen);
} // namespace helix::ui

/**
 * @brief Register XML event callbacks for screws tilt panel
 *
 * Call this once at startup before creating any screws_tilt_panel XML.
 * Registers callbacks for all button events (start, cancel, done, reprobe, retry,
 * share), then initializes the panel's subjects.
 */
void ui_panel_screws_tilt_register_callbacks();

/**
 * @brief Initialize row click callback for opening from Advanced panel
 *
 * Must be called during app initialization before XML creation.
 * Registers "on_screws_tilt_row_clicked" callback.
 */
void init_screws_tilt_row_handler();
