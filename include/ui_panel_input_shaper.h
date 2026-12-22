// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_calibration_holds.h"
#include "ui_frequency_response_chart.h"
#include "ui_shaper_sweep_chart.h"
#include "ui_widget_ref.h"

#include "async_lifetime_guard.h"
#include "calibration_types.h" // For InputShaperResult
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "core/timer_guard.h"
#include "input_shaper_calibrator.h"
#include "live_sweep_preview.h"
#include "overlay_base.h"
#include "platform_capabilities.h"
#include "setting_apply.h"
#include "shaper_selection.h"
#include "subject_managed_panel.h"

#include <algorithm>
#include <array>
#include <lvgl.h>
#include <memory>
#include <string>
#include <vector>

namespace helix {
class IMoonrakerClient;
class IMoonrakerAPI;
} // namespace helix

class InputShaperPanelTestAccess; // test-only friend (tests/test_helpers/)

namespace helix {
namespace ui {
struct InputShaperPanelTestAccess; // test-only friend (tests/test_helpers/)
} // namespace ui
} // namespace helix

/**
 * @file ui_panel_input_shaper.h
 * @brief Input Shaper calibration panel for resonance compensation tuning
 *
 * Interactive panel that guides users through SHAPER_CALIBRATE workflow.
 * Allows measuring resonance on X/Y axes, viewing recommendations, and
 * applying optimal shaper settings to reduce ringing/ghosting.
 *
 * ## State Machine:
 * - IDLE: Shows instructions and buttons to start calibration
 * - MEASURING: Calibration running, show spinner and cancel button
 * - RESULTS: Display recommendations, Apply/Dismiss buttons
 * - ERROR: Something went wrong, retry option
 *
 * ## Klipper Commands Used:
 * - MEASURE_AXES_NOISE: Check accelerometer noise level
 * - SHAPER_CALIBRATE AXIS=X/Y: Run resonance test
 * - SET_INPUT_SHAPER: Apply settings for the current session only
 *
 * Saving is NOT SAVE_CONFIG: that would persist whatever SHAPER_CALIBRATE
 * staged (the firmware's own recommendation) and ignore the chip the user
 * picked. Save rewrites [input_shaper] in the printer's config via
 * settings_apply::SettingApplier: a live SET_INPUT_SHAPER when the config already
 * has [input_shaper], otherwise a RESTART that backs the file up and reverts it if
 * Klipper fails to come back.
 *
 * ## Usage:
 * ```cpp
 * InputShaperPanel& panel = get_global_input_shaper_panel();
 * panel.init_subjects();  // Once at startup
 * panel.show(screen);   // Creates on first open
 * ```
 */
class InputShaperPanel : public OverlayBase {
    friend struct helix::ui::InputShaperPanelTestAccess;

  public:
    /**
     * @brief Panel state machine states
     */
    enum class State {
        IDLE,      ///< Ready to start, showing instructions
        MEASURING, ///< SHAPER_CALIBRATE or MEASURE_AXES_NOISE running
        RESULTS,   ///< Showing calibration recommendations
        ERROR      ///< Error occurred
    };

    InputShaperPanel() = default;
    ~InputShaperPanel() override;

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
     * @brief Tear down the owned subjects and expire outstanding async tokens
     *
     * Registered with StaticSubjectRegistry from init_subjects(), so it runs in
     * the ordered subject-shutdown pass rather than waiting for the panel
     * registry to destroy this object. Invalidating both generation guards here
     * — not only in the destructor — is the load-bearing half: subjects can be
     * torn down and re-inited on a LIVE panel, which no destructor hook would
     * catch (prestonbrown/helixscreen#1180, #1146).
     */
    void deinit_subjects();

    /**
     * @brief Create overlay UI from XML
     *
     * @param parent Parent screen widget to attach overlay to
     * @return Root object of overlay, or nullptr on failure
     */
    lv_obj_t* create(lv_obj_t* parent) override;

    /**
     * @brief Get human-readable overlay name
     * @return "Input Shaper"
     */
    /// Freed on close, or kept for a fast reopen (OverlayRetention).
    bool destroy_on_close() const override {
        return true;
    }
    /// The calibration screens run for minutes and are drawn full width beside
    /// the nav bar, with no gap showing the panel beneath. #1178
    [[nodiscard]] bool is_destination() const override {
        return true;
    }

    const char* get_name() const override {
        return "Input Shaper";
    }
    const char* xml_component() const override {
        return "input_shaper_panel";
    }

    /**
     * @brief Called when overlay becomes visible
     *
     * Resets state to IDLE, clears previous results.
     */
    void on_activate() override;

    /**
     * @brief Called when overlay is being hidden
     *
     * Cancels calibration if in progress.
     */
    void on_deactivating(DeactivateReason reason) override;

    /**
     * @brief Clean up resources for async-safe destruction
     */
    void cleanup() override;

    /**
     * @brief Null widget pointers after destroy-on-close
     */
    void on_ui_destroyed() override;

    //
    // Public API
    //

    /**
     * @brief Set Moonraker client and API for G-code commands
     *
     * Creates InputShaperCalibrator instance with the API.
     *
     * @param client helix::IMoonrakerClient (kept for potential future use)
     * @param api IMoonrakerAPI for G-code execution
     */
    void set_api(helix::IMoonrakerClient* client, helix::IMoonrakerAPI* api);

    /**
     * @brief Get current panel state
     * @return Current State
     */
    [[nodiscard]] State get_state() const {
        return state_;
    }

    //
    // Event Handlers (public for XML event_cb callbacks)
    //

    void handle_calibrate_x_clicked();
    void handle_calibrate_y_clicked();
    void handle_calibrate_all_clicked();
    void handle_cancel_clicked();
    void handle_apply_clicked();
    void handle_close_clicked();
    void handle_retry_clicked();
    void handle_save_clicked();
    void handle_print_test_pattern_clicked();
    void handle_help_clicked();
    /// The intro's axis choice: 0 both axes, 1 X only, 2 Y only.
    void handle_axis_choice(int choice);
    /// The intro's primary: measures the chosen axes.
    void handle_measure_clicked();
    void handle_chip_x_clicked(int index);
    void handle_chip_y_clicked(int index);

    /// What a state holds: MEASURING shakes the machine, so the E-stop shows.
    [[nodiscard]] static helix::calibration::StageNeeds stage_needs(State state);

  private:
    helix::calibration::StageHolds holds_;
    friend class InputShaperPanelTestAccess;

    // Subject manager for RAII cleanup
    SubjectManager subjects_;

    // State management
    State state_ = State::IDLE;
    bool demo_inject_pending_ = false;
    void set_state(State new_state);

    // Calibration commands
    void start_calibration(char axis);
    /// Ask the printer for klippy's socket and [resonance_tester] (preview_facts_).
    void query_preview_facts();

    /// The intro's accelerometer line: the [resonance_tester] chip(s), else the sensor count.
    void refresh_accel_detail();
    /// Start `axis`'s live chart in the MEASURING view when live_sweep_target() allows.
    void begin_axis_preview(char axis);
    /// Stop the live chart's stream and hide its host.
    void stop_preview();
    void cancel_calibration();
    void apply_recommendation();
    void save_configuration();
    /// Applies the shaper save; a result that needs a restart asks first.
    void apply_shaper_change(helix::settings_apply::SettingChange change,
                             std::vector<helix::system::ConfigEdit> edits);
    void ask_restart_to_save(helix::settings_apply::SettingChange change,
                             std::vector<helix::system::ConfigEdit> edits);

    // Pre-flight noise check + calibration chain
    void start_with_preflight(char axis);
    /// start_with_preflight() once the bed is known clear.
    void start_once_bed_clear(char axis);
    void proceed_with_preflight(char axis);
    void calibrate_all();
    void on_preflight_complete(float noise_level);
    void on_preflight_error(const std::string& message);
    void continue_calibrate_all_y();

    /**
     * @brief Second half of the X-then-Y apply chain
     *
     * Takes the resolved Y values by value: they are worked out synchronously in
     * apply_recommendation(), before the panel can be reset out from under the
     * X-apply callback (Save closes the panel and clears the results).
     */
    void apply_y_after_x(const std::string& shaper_type, float freq);

    // Live-before snapshot: the config active when the current run began, so
    // the results cards can show what changed. Queried fresh at run start - the
    // config may have changed since the panel opened, and what SAVE_CONFIG
    // later writes can differ from what was live (some forks overwrite the
    // staged X result with Y's values).
    void snapshot_config_before();
    [[nodiscard]] bool get_before_axis(char axis, std::string& type, float& freq) const;
    [[nodiscard]] double before_damping_ratio(char axis) const;

    // Result callbacks (from IMoonrakerAPI)
    void on_calibration_result(const InputShaperResult& result);
    void on_calibration_error(const std::string& message);
    /// Records an applied shaper for the Calibration screen, merged with the other axis.
    void record_applied_shaper(char axis, const std::string& type, float freq);
    /// Error for a run that never started (on_calibration_error ignores errors outside MEASURING).
    void fail_before_start(const std::string& message);

    // UI update helpers
    void populate_current_config(const InputShaperConfig& config);
    /// Fills the intro caption and accelerometer line from history and discovery.
    void refresh_intro_facts();
    void clear_results();

    // Analysis-phase display: spinner + elapsed-seconds step label. Shared
    // cancel_analysis_display() runs from every path that stops showing the
    // analysis (phase transitions out of Analyzing, state changes away from
    // MEASURING, cleanup/deactivate, destructor) so the timer is never left
    // armed on a stale label.
    void begin_analysis_display();
    void cancel_analysis_display();

    // Per-axis result helpers
    static const char* get_shaper_explanation(const std::string& type);
    static int get_vibration_quality(float vibrations);
    static const char* get_quality_description(float vibrations);
    void populate_axis_result(char axis, const InputShaperResult& result);
    void populate_axis_delta(char axis, const InputShaperResult& result);

    /**
     * @brief Write the six result-card display subjects for one axis
     *
     * Split out of populate_axis_result() so the card can also follow a chip
     * selection. Deliberately does NOT touch the comparison table or its
     * recommended-row highlight - that stays pinned to the firmware's pick.
     */
    void update_axis_display(char axis, const std::string& shaper_type, float freq,
                             float vibrations, float max_accel);

    /**
     * @brief Re-render an axis result card from its currently selected chip
     *
     * Resolves the selected CSV curve back to its console entry (which is where
     * vibrations/max_accel live) and falls back to the firmware recommendation
     * when nothing is selected.
     */
    void refresh_axis_display(char axis);

    /// Shaper the user has chosen for an axis, falling back to the firmware recommendation.
    /// Returns false when there is nothing valid to apply.
    bool resolve_shaper_for_apply(char axis, std::string& out_type, float& out_freq) const;

    /// Same resolution as resolve_shaper_for_apply(), keeping the metrics the
    /// config write does not need but the caller may. Invalid when the axis has
    /// no result and no selection.
    [[nodiscard]] helix::calibration::SelectedShaper selected_shaper_for(char axis) const;

    // Widget/client references (overlay_root_ inherited from OverlayBase)
    helix::IMoonrakerClient* client_ = nullptr;
    helix::IMoonrakerAPI* api_ = nullptr;

    // Live sweep chart (MEASURING)
    helix::Subject is_measuring_has_chart_{};
    helix::calibration::LiveSweepFacts preview_facts_;
    helix::ui::ShaperSweepChart sweep_chart_;

    // Private setup helper (called by create())
    void setup_widgets();

    // Per-axis comparison table subjects (up to kMaxShapers rows per axis, bound in XML)
    static constexpr size_t kMaxShapers = 11;
    static constexpr size_t kCmpTypeBuf = 32;
    static constexpr size_t kCmpValueBuf = 24;

    struct ComparisonRow {
        char type_buf[kCmpTypeBuf] = {};
        helix::Subject type{};
        char freq_buf[kCmpValueBuf] = {};
        helix::Subject freq{};
        char vib_buf[kCmpValueBuf] = {};
        helix::Subject vib{};
        char accel_buf[kCmpValueBuf] = {};
        helix::Subject accel{};
    };

    std::array<ComparisonRow, kMaxShapers> x_cmp_;
    std::array<ComparisonRow, kMaxShapers> y_cmp_;

    // Error message subject (replaces imperative lv_label_set_text)
    char is_error_message_buf_[128] = {};
    helix::Subject is_error_message_{};

    // Current config display subjects
    helix::Subject is_shaper_configured_{};
    char is_current_x_type_buf_[32] = {};
    helix::Subject is_current_x_type_{};
    char is_current_x_freq_buf_[32] = {};
    helix::Subject is_current_x_freq_{};
    char is_current_y_type_buf_[32] = {};
    helix::Subject is_current_y_type_{};
    char is_current_y_freq_buf_[32] = {};
    helix::Subject is_current_y_freq_{};
    char is_current_max_accel_buf_[32] = {};
    helix::Subject is_current_max_accel_{};

    // Measuring state labels
    char is_measuring_axis_label_buf_[64] = {};
    helix::Subject is_measuring_axis_label_{};
    char is_measuring_step_label_buf_[64] = {};
    helix::Subject is_measuring_step_label_{};
    helix::Subject is_measuring_progress_{};
    helix::Subject
        is_measuring_has_progress_{}; // 0=indeterminate (spinner), 1=determinate (progress bar)

    // Analysis-phase elapsed label. The analysis reports no percent, so while
    // its spinner is shown a 1 Hz timer refreshes the step label
    // ("Analyzing data... Ns") from the tick stored when the phase began.
    // ElapsedLabelTimer (core/timer_guard.h) owns the timer; its destructor and
    // cancel() are both cancel-safe from every teardown path.
    helix::ui::ElapsedLabelTimer analysis_elapsed_;

    // Per-axis result subjects
    helix::Subject is_results_has_x_{};
    helix::Subject is_results_has_y_{};

    // Intro: the axis choice, its duration badge, the caption under the
    // current shapers and the accelerometer line.
    helix::Subject is_axis_choice_{};
    char is_intro_duration_buf_[128] = {};
    helix::Subject is_intro_duration_{};
    char is_intro_caption_buf_[128] = {};
    helix::Subject is_intro_caption_{};
    char is_accel_detail_buf_[96] = {};
    helix::Subject is_accel_detail_{};

    // Recommended row index per axis (for table highlight)
    helix::Subject is_x_recommended_row_{};
    helix::Subject is_y_recommended_row_{};

    // Number of shapers per axis (controls table row visibility)
    helix::Subject is_x_num_shapers_{};
    helix::Subject is_y_num_shapers_{};
    /// Chart chips actually backed by a curve, per axis. The XML declares a
    /// fixed kMaxShapers of them, so the surplus must be hidden or they render
    /// as empty outlines. Separate from num_shapers: the chips come from the CSV
    /// curves, the table from the console output, and those two lists can
    /// legitimately differ in length and order.
    helix::Subject is_x_num_chips_{};
    helix::Subject is_y_num_chips_{};

    // X axis result display
    char is_result_x_shaper_buf_[48] = {};
    helix::Subject is_result_x_shaper_{};
    char is_result_x_explanation_buf_[128] = {};
    helix::Subject is_result_x_explanation_{};
    char is_result_x_vibration_buf_[96] = {};
    helix::Subject is_result_x_vibration_{};
    char is_result_x_max_accel_buf_[32] = {};
    helix::Subject is_result_x_max_accel_{};
    helix::Subject is_result_x_quality_{};

    // Y axis result display
    char is_result_y_shaper_buf_[48] = {};
    helix::Subject is_result_y_shaper_{};
    char is_result_y_explanation_buf_[128] = {};
    helix::Subject is_result_y_explanation_{};
    char is_result_y_vibration_buf_[96] = {};
    helix::Subject is_result_y_vibration_{};
    char is_result_y_max_accel_buf_[32] = {};
    helix::Subject is_result_y_max_accel_{};
    helix::Subject is_result_y_quality_{};

    // Live-before delta display per axis: the was -> measured line and the old
    // setting's residual-vibration verdict against the freshly measured PSD.
    // Each row is gated by a has-subject so it hides when the inputs are
    // missing (no before-config, no PSD data, or an unported shaper type).
    char is_x_delta_buf_[64] = {};
    helix::Subject is_x_delta_text_{};
    char is_y_delta_buf_[64] = {};
    helix::Subject is_y_delta_text_{};
    helix::Subject is_x_has_delta_{};
    helix::Subject is_y_has_delta_{};
    char is_x_verdict_buf_[96] = {};
    helix::Subject is_x_verdict_text_{};
    char is_y_verdict_buf_[96] = {};
    helix::Subject is_y_verdict_text_{};
    helix::Subject is_x_has_verdict_{};
    helix::Subject is_y_has_verdict_{};

    // Firmware overwrote the staged X result with Y's values during the Y run
    // (1 = show the warning row on the X results card)
    helix::Subject is_x_fw_overwrite_warn_{};

    // Low-RAM warning modal before resonance calibration (see memory_utils.h)
    helix::ui::WidgetRef low_ram_warn_dialog_;
    char pending_calib_axis_ = 'X';

    // Calibrate All flow tracking
    bool calibrate_all_mode_ = false; ///< True when doing X+Y sequential calibration
    InputShaperResult x_result_; ///< Last X axis result (also the stored half of Calibrate All)
    InputShaperResult y_result_; ///< Last Y axis result

    /// True when the Y run reported the firmware's copy_TestAxis_y_to_x
    /// marker: the saved X value is Y's, and the measured X result the X card
    /// shows was discarded by the firmware.
    bool x_saved_value_overwritten_ = false;
    helix::AsyncLifetimeGuard
        calibration_lifetime_; ///< Generation guard to discard stale calibration callbacks

    // Live-before configuration snapshot (see snapshot_config_before())
    InputShaperConfig config_before_{};
    bool has_config_before_ = false;

    // Results data
    char current_axis_ = 'X';
    /// MEASURING and not yet past the sweep: the live chart has data to stream.
    bool sweeping_ = false;
    char last_calibrated_axis_ = 'X'; ///< Axis most recently calibrated (for apply)
    std::string recommended_type_;
    float recommended_freq_ = 0.0f;

    // Frequency response chart data per axis
    struct AxisChartData {
        std::vector<std::pair<float, float>> freq_response; // (freq, psd)
        std::vector<ShaperResponseCurve> shaper_curves;
        ui_frequency_response_chart_t* chart = nullptr;
        int raw_series_id = -1;
        int shaper_series_ids[kMaxShapers]; // initialized to -1 in constructor
        int selected_shaper = -1;           ///< index into shaper_curves, -1 = none selected
        bool shaper_visible[kMaxShapers] = {};
        int old_setting_series_id = -1; ///< Muted overlay of the live-before shaper curve

        AxisChartData() {
            std::fill(shaper_series_ids, shaper_series_ids + kMaxShapers, -1);
        }
    };

    AxisChartData x_chart_;
    AxisChartData y_chart_;

    /// Saves [input_shaper] to the printer's config and applies it: live where the
    /// config already has the section, with a restart (backup + revert) where it
    /// does not. A member of the panel, not of what is on screen: the verdict still
    /// arrives, and toasts, after the panel has been closed.
    helix::settings_apply::SettingApplier applier_;

    /// How long a restart waits for Klipper to come back before the file is
    /// reverted. Tests shorten it so the health monitor reaches its verdict in
    /// about a second.
    uint32_t save_restart_timeout_ms_ = 30000;

    // Freq data availability subjects (gating chart visibility in XML)
    helix::Subject is_x_has_freq_data_{};
    helix::Subject is_y_has_freq_data_{};

    // Chip label subjects (dynamically set from shaper names)
    static constexpr size_t kChipLabelBuf = 20;
    struct ChipRow {
        char label_buf[kChipLabelBuf] = {};
        helix::Subject label{};
        helix::Subject active{}; // 0=off, 1=on
    };
    std::array<ChipRow, kMaxShapers> x_chips_;
    std::array<ChipRow, kMaxShapers> y_chips_;

    // Legend subjects (shaper name label, updated on chip toggle)
    char is_x_legend_shaper_label_buf_[kChipLabelBuf] = {};
    helix::Subject is_x_legend_shaper_label_{};
    char is_y_legend_shaper_label_buf_[kChipLabelBuf] = {};
    helix::Subject is_y_legend_shaper_label_{};

    // Legend dot widget pointers (for programmatic color updates)
    lv_obj_t* legend_x_shaper_dot_ = nullptr;
    lv_obj_t* legend_y_shaper_dot_ = nullptr;

    // Chart management helpers
    void populate_chart(char axis, const InputShaperResult& result);
    void clear_chart(char axis);

    /**
     * @brief Make one shaper overlay the active selection for an axis
     *
     * True radio behaviour: the previously selected curve is hidden, the new one
     * shown, and the result card follows the selection. Clicking the already
     * selected chip is a no-op - there is always exactly one shaper chosen.
     */
    void select_shaper_overlay(char axis, int index);
    void create_chart_widgets();
    void update_legend(char axis);

    // Calibrator for delegating operations
    std::unique_ptr<helix::calibration::InputShaperCalibrator> calibrator_;

  public:
    /**
     * @brief Request demo results injection after next on_activate()
     *
     * Sets a pending flag so that on_activate() will call inject_demo_results()
     * after finishing its normal reset. Call before show().
     */
    void request_demo_inject() {
        demo_inject_pending_ = true;
    }

    /**
     * @brief Inject demo results for screenshot/demo mode
     *
     * Populates the panel with realistic input shaper calibration results
     * for both X and Y axes, including frequency response chart data.
     * Values match mock backend.
     */
    void inject_demo_results();

    /**
     * @brief Get calibrator for testing
     * @return Pointer to calibrator, or nullptr if not created yet
     */
    [[nodiscard]] helix::calibration::InputShaperCalibrator* get_calibrator() const {
        return calibrator_.get();
    }

    /**
     * @brief Test seam: raw handle of the analysis elapsed timer
     *
     * The unit-test harness (lv_timer_handler_safe) only executes timers with
     * a finite repeat count, so the 1 Hz elapsed timer - periodic by design -
     * never fires there. Tests use this handle to lend the timer a temporary
     * finite repeat count so the harness can run it, restoring -1 afterwards.
     * Mirrors PIDCalibrationPanel::eta_timer_for_test().
     */
    [[nodiscard]] lv_timer_t* analysis_elapsed_timer_for_test() const {
        return analysis_elapsed_.timer_for_test();
    }
};

// Global instance accessor
// Defined out of line: the ESP32 build, which excludes this panel, supplies its own.
InputShaperPanel& get_global_input_shaper_panel();

/// Gives a panel that is not on screen the app's API (and so its calibrator).
void wire_input_shaper_panel(InputShaperPanel& panel, helix::IMoonrakerClient* client,
                             helix::IMoonrakerAPI* api);

/// Opens the panel wired to @p client and @p api: the one way in for every entry point.
void open_input_shaper_panel(lv_obj_t* parent_screen, helix::IMoonrakerClient* client,
                             helix::IMoonrakerAPI* api);

/**
 * @brief Register XML event callbacks for input shaper panel
 *
 * Call this once at startup before creating any input_shaper_panel XML.
 * Registers callbacks for all button events (calibrate_x, calibrate_y, etc.).
 */
void ui_panel_input_shaper_register_callbacks();

/**
 * @brief Initialize row click callback for opening from Advanced panel
 *
 * Must be called during app initialization before XML creation.
 * Registers "on_input_shaper_row_clicked" callback.
 */
void init_input_shaper_row_handler();
