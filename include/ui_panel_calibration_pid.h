// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_calibration_holds.h"
#include "ui_calibration_result.h"
#include "ui_head_picker.h"
#include "ui_temp_graph.h"

#include "calibration_run.h"
#include "core/observer_guard.h"
#include "core/operation_timeout_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "moonraker_advanced_api.h"
#include "overlay_base.h"
#include "pid_progress_tracker.h"
#include "save_config_restart.h"
#include "setting_apply.h"
#include "subject_managed_panel.h"

#include <array>
#include <lvgl.h>
#include <memory>
#include <string>
#include <vector>

namespace helix {
class IMoonrakerAPI;
}
class MoonrakerAdvancedAPI;
class TemperatureService;

/**
 * @file ui_panel_calibration_pid.h
 * @brief PID Tuning Calibration Panel
 *
 * Interactive calibration using Klipper's PID_CALIBRATE command.
 * Supports both extruder and heated bed PID tuning.
 *
 * ## Klipper Commands Used:
 * - `PID_CALIBRATE HEATER=extruder TARGET=<temp>` - Extruder tuning
 * - `PID_CALIBRATE HEATER=heater_bed TARGET=<temp>` - Bed tuning
 * - `SAVE_CONFIG` - Persist results (restarts Klipper)
 *
 * ## State Machine:
 * IDLE → CALIBRATING → SAVING → COMPLETE
 *                   ↘ ERROR
 *
 * ## Typical Duration:
 * - Extruder: 3-5 minutes
 * - Heated Bed: 5-10 minutes (larger thermal mass)
 */
namespace helix {
namespace ui {
struct PIDCalibrationPanelTestAccess; // test-only friend (tests/test_helpers/)
} // namespace ui
} // namespace helix

class PIDCalibrationPanel : public OverlayBase {
    friend struct helix::ui::PIDCalibrationPanelTestAccess;

  public:
    /**
     * @brief Calibration state machine states
     */
    enum class State {
        IDLE,        ///< Ready to start, heater selection shown
        CALIBRATING, ///< PID/MPC calibration running, showing progress
        SAVING,      ///< SAVE_CONFIG running, Klipper restarting
        COMPLETE,    ///< Calibration successful, showing results
        ERROR,       ///< Something went wrong
        MIGRATING,   ///< Updating config for PID->MPC migration
        REVIEW       ///< The result, with Save to Config / Keep for Now / Discard
    };

    /**
     * @brief Which heater is being calibrated
     */
    enum class Heater { EXTRUDER, BED };

    /**
     * @brief Calibration method
     */
    enum class CalibMethod { PID, MPC };

    /**
     * @brief What the heater's config currently says, as opposed to the method
     *        the user has selected
     *
     * UNKNOWN until the firmware answers a control-type query. Firmware without
     * MPC support never answers, so UNKNOWN also means "no MPC".
     */
    enum class ControlType { UNKNOWN, PID, MPC };

    /**
     * @brief Whether switching to @p target requires rewriting the config
     *
     * Only a known control type can disagree with the target: an unanswered
     * query must not make the panel offer to rewrite a config it never read.
     */
    [[nodiscard]] static bool needs_control_migration(ControlType current, CalibMethod target);

    /**
     * @brief Config edits that move a heater section to @p target
     *
     * MPC needs `heater_power` to model the heater. PID clears the MPC keys the
     * section may carry, which Klipper would reject once no MPC object reads
     * them. Calibration results live in the autosave block and are left alone.
     *
     * MPC also names the part fan as `cooling_fan`, which Kalico's model needs to
     * measure fan heat loss, unless the section already names a fan of its own.
     *
     * @param heater_wattage Heater power in watts, used only for MPC
     * @param cooling_fan Klipper object of the fan cooling this heater ("fan",
     *        "fan_generic <name>"), used only for MPC; empty for none
     */
    [[nodiscard]] static std::vector<helix::system::ConfigEdit>
    build_control_migration_edits(CalibMethod target, int heater_wattage,
                                  const std::string& cooling_fan = "");

    /**
     * @brief Whether to offer naming a part fan on a heater already running MPC
     *
     * @param names_cooling_fan Whether the heater's section already has a cooling_fan
     * @param part_fan Klipper object of the fan reaching this heater; empty for none
     */
    /// Whether a confirmed config rewrite may still run: the state the dialog
    /// promised has to hold when Continue is tapped.
    [[nodiscard]] static bool migration_still_valid(bool promised_fan, bool adding_fan,
                                                    bool needs_migration) {
        return promised_fan ? adding_fan : needs_migration;
    }

    [[nodiscard]] static bool offers_cooling_fan(ControlType current, CalibMethod target,
                                                 bool names_cooling_fan,
                                                 const std::string& part_fan);

    /// The edit naming @p cooling_fan, which leaves a fan the user already named.
    [[nodiscard]] static std::vector<helix::system::ConfigEdit>
    build_cooling_fan_edits(const std::string& cooling_fan);

    /// Whether the panel may move a heater between PID and MPC: the firmware has
    /// MPC and does not own the configuration.
    [[nodiscard]] bool offers_control_switch() const;
    /// The method a heater calibrates with unless Advanced changes it: MPC for a
    /// nozzle where the firmware has it, otherwise whatever the heater runs today
    /// (a bed stays on PID).
    [[nodiscard]] static CalibMethod default_method(Heater heater, ControlType current,
                                                    bool supports_mpc);

    /// What a state holds: CALIBRATING heats, so the E-stop shows.
    [[nodiscard]] static helix::calibration::StageNeeds stage_needs(State state);

    /// What a heater card says will happen to its control.
    enum class HeaterNote { StaysPid, StaysMpc, SwitchesToMpc, SwitchesToPid };
    [[nodiscard]] static HeaterNote heater_note(ControlType current, CalibMethod target);

    /// Heater powers the switch page offers as one tap, in watts; a fourth chip
    /// opens a stepper for any other value.
    static constexpr std::array<int, 3> kPowerChoicesW = {40, 50, 60};
    static constexpr int kPowerPickOther = 4;

    /// The idle pages, published as pid_page.
    enum class Page { INTRO = 0, SWITCH_MPC = 1, ADVANCED = 2 };

    PIDCalibrationPanel();
    ~PIDCalibrationPanel() override;

    //
    // OverlayBase Interface
    //

    /**
     * @brief Initialize LVGL subjects for XML data binding
     *
     * Call once at startup before any panel instances are created.
     * Registers the pid_cal_state subject and all XML event callbacks.
     */
    void init_subjects() override;

    /**
     * @brief Deinitialize LVGL subjects for clean shutdown
     *
     * Disconnects all observers and deinitializes subjects.
     * Called automatically by destructor, but can be called earlier
     * for explicit cleanup before LVGL deinit.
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
     * @return "PID Calibration"
     */
    const char* get_name() const override {
        return "PID Calibration";
    }
    const char* xml_component() const override {
        return "calibration_pid_panel";
    }

    /**
     * @brief Called when overlay becomes visible
     *
     * Resets state to IDLE, refreshes UI to defaults.
     */
    void on_activate() override;

    /**
     * @brief Called when overlay is being hidden
     *
     * Cancels pending timers, aborts calibration if in progress.
     */
    void on_deactivating(DeactivateReason reason) override;

    /**
     * @brief Clean up resources for async-safe destruction
     */
    void cleanup() override;

    /// Freed on close, or kept for a fast reopen (OverlayRetention). A run is aborted on the way
    /// out and its state lives in the subjects and members, never the widgets.
    bool destroy_on_close() const override {
        return true;
    }
    /// The calibration screens run for minutes and are drawn full width beside
    /// the nav bar, with no gap showing the panel beneath. #1178
    [[nodiscard]] bool is_destination() const override {
        return true;
    }

    //
    // Public API
    //

    /**
     * @brief Set the Moonraker API for high-level operations
     *
     * @param api IMoonrakerAPI for PID calibrate and save_config
     */
    void set_api(helix::IMoonrakerAPI* api) {
        api_ = api;
    }

    /**
     * @brief Get current state
     */
    State get_state() const {
        return state_;
    }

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
     * Populates the panel with realistic PID calibration results
     * matching mock backend values, then transitions to COMPLETE state.
     */
    void inject_demo_results();

    /**
     * @brief Set TemperatureService for graph registration
     *
     * @param tcp TemperatureService that manages temperature graph updates
     */
    void set_temp_control_panel(TemperatureService* tcp);

    /**
     * @brief Called when calibration completes with results
     *
     * @param success True if calibration succeeded
     * @param kp Proportional gain (only valid if success)
     * @param ki Integral gain (only valid if success)
     * @param kd Derivative gain (only valid if success)
     * @param error_message Error description (only valid if !success)
     */
    void on_calibration_result(bool success, float kp = 0, float ki = 0, float kd = 0,
                               const std::string& error_message = "");

    /// Test-only: arm the ETA refresh timer without running a calibration, so the
    /// teardown paths that must cancel it can be exercised directly.
    void arm_eta_timer_for_test();

    /// Test-only: the armed ETA timer, or nullptr when none is armed.
    lv_timer_t* eta_timer_for_test() const {
        return eta_update_timer_;
    }

  private:
    helix::calibration::StageHolds holds_;
    helix::calibration::CalibrationResultView result_view_{"pid_result"};
    std::unique_ptr<helix::calibration::RunFinisher> discarder_;
    /// This run rewrote the heater's control first, so its result must be saved.
    bool run_switched_control_ = false;
    // Client/API references
    // Note: overlay_root_ inherited from OverlayBase
    helix::IMoonrakerAPI* api_ = nullptr;

    /// Owns the SAVE_CONFIG contract: absorbs the rpc the restart drops
    /// and reports success only once Klipper is back.
    helix::ui::SaveConfigWatch save_watch_;

    // State
    State state_ = State::IDLE;
    Heater selected_heater_ = Heater::EXTRUDER;
    /// Which extruder an EXTRUDER calibration heats, on a printer with several
    helix::ui::HeadPicker heads_;
    ObserverGuard active_tool_observer_;
    /// The heater and extruder a run calibrates, fixed when it begins: the tool
    /// list can rebuild mid-run, and its results must land under the heater
    /// that was heated.
    std::string run_heater_;
    std::string run_extruder_;
    /// M106 went out for this run, so it is owed an M107.
    bool fan_sent_ = false;

    /// Guards the run's own callbacks (calibrate result, error and progress,
    /// migration). It outlives the screensaver, which leaves the run going on
    /// the printer, and is invalidated when the user really leaves the panel.
    helix::AsyncLifetimeGuard run_lifetime_;
    /// A migrated run waiting for the client to see Klipper ready, and the
    /// ceiling on that wait.
    ObserverGuard klippy_ready_observer_;
    OperationTimeoutGuard klippy_ready_wait_;
    /// The klippy state has changed since the wait began.
    bool klippy_ready_moved_ = false;
    /// Bumped by each run's start and by Abort, so an earlier run's late
    /// answer (its collector still listening) never lands on a later run.
    uint32_t run_generation_ = 0;
    /// A run entered CALIBRATING behind the screensaver: the wake starts its
    /// progress tracking instead of resuming one.
    bool tracking_starts_on_wake_ = false;
    int target_temp_ = 200;         // Default for extruder
    int fan_speed_ = 0;             // Part cooling fan speed for extruder PID
    std::string selected_material_; // Active material preset name

    // Temperature limits
    static constexpr int kExtruderMinTemp = 150;
    static constexpr int kExtruderMaxTemp = 280;
    static constexpr int kExtruderDefaultTemp = 200;
    static constexpr int kBedMinTemp = 40;
    static constexpr int kBedMaxTemp = 110;
    static constexpr int kBedDefaultTemp = 60;

    // Wattage limits
    static constexpr int kWattageMin = 20;
    static constexpr int kWattageMax = 1000;
    static constexpr int kWattageStep = 5;
    static constexpr int kWattageDefaultExtruder = 50;
    static constexpr int kWattageDefaultBed = 400;

    // Fan breakpoint presets
    static constexpr int kFanBpQuick = 3;
    static constexpr int kFanBpDetailed = 5;
    static constexpr int kFanBpThorough = 7;

    // Demo mode: inject results after on_activate() resets state
    bool demo_inject_pending_ = false;

    // PID results
    float result_kp_ = 0;
    float result_ki_ = 0;
    float result_kd_ = 0;

    // Previous PID values (fetched before calibration starts)
    float old_kp_ = 0;
    float old_ki_ = 0;
    float old_kd_ = 0;
    bool has_old_values_ = false;

    // MPC state
    CalibMethod selected_method_ = CalibMethod::PID;
    int heater_wattage_ = kWattageDefaultExtruder;
    int fan_breakpoints_ = kFanBpQuick;
    bool needs_migration_ = false;
    bool supports_mpc_ = false;
    ControlType current_control_ = ControlType::UNKNOWN;
    bool heater_names_cooling_fan_ = true;

    // MPC results
    MoonrakerAdvancedAPI::MPCResult mpc_result_;

    // KlipperConfigEditor for migration
    helix::settings_apply::SettingApplier applier_;
    /// How long a control migration's FIRMWARE_RESTART has to come back READY
    /// with the new control before the edit is reverted.
    int migration_restart_timeout_ms_ = 30000;

    // Subject manager for automatic cleanup
    SubjectManager subjects_;

    // String subjects and buffers for reactive text updates
    helix::Subject subj_temp_display_{};
    char buf_temp_display_[16];

    helix::Subject subj_temp_hint_{};
    char buf_temp_hint_[64];

    helix::Subject subj_calibrating_heater_{};
    char buf_calibrating_heater_[32];

    helix::Subject subj_pid_kp_{};
    char buf_pid_kp_[32];

    helix::Subject subj_pid_ki_{};
    char buf_pid_ki_[32];

    helix::Subject subj_pid_kd_{};
    char buf_pid_kd_[32];

    helix::Subject subj_result_summary_{};
    char buf_result_summary_[128];

    helix::Subject subj_error_message_{};
    char buf_error_message_[256];

    // Int subject for showing/hiding extruder-only sections
    helix::Subject subj_heater_is_extruder_{};

    // MPC result string subjects and buffers
    helix::Subject subj_mpc_heat_capacity_{};
    char buf_mpc_heat_capacity_[32];
    helix::Subject subj_mpc_sensor_resp_{};
    char buf_mpc_sensor_resp_[32];
    helix::Subject subj_mpc_ambient_transfer_{};
    char buf_mpc_ambient_transfer_[32];
    helix::Subject subj_mpc_fan_transfer_{};
    char buf_mpc_fan_transfer_[64];

    // Fan speed display subject and buffer
    helix::Subject subj_fan_speed_text_{};
    char buf_fan_speed_text_[8];

    // Wattage display subject and buffer
    helix::Subject subj_wattage_display_{};
    char buf_wattage_display_[16];

    // MPC-related int subjects
    helix::Subject subj_supports_mpc_{};      // int 0/1
    helix::Subject subj_method_is_mpc_{};     // int 0/1
    helix::Subject subj_show_wattage_{};      // int 0/1
    helix::Subject subj_needs_migration_{};   // int 0/1
    helix::Subject subj_show_fan_config_{};   // int 0/1
    helix::Subject subj_offer_cooling_fan_{}; // int 0/1
    helix::Subject subj_add_cooling_fan_{};   // int 0/1
    helix::Subject subj_fan_is_quick_{};      // int 0/1
    helix::Subject subj_fan_is_detailed_{};   // int 0/1
    helix::Subject subj_fan_is_thorough_{};   // int 0/1
    helix::Subject subj_show_pid_fan_{};      // 1 when extruder + PID method

    // Int subject: 1 when not idle (disables the primary action)
    helix::Subject subj_cal_not_idle_{};
    helix::Subject subj_nozzle_locked_{};
    helix::Subject subj_bed_locked_{};
    helix::Subject subj_selected_locked_{};

    // Intro, switch page and Advanced
    Page page_ = Page::INTRO;
    helix::Subject subj_page_{}; // int Page
    /// What each heater's config runs today, by Heater index; the selected
    /// heater's is also current_control_.
    std::array<ControlType, 2> heater_control_{ControlType::UNKNOWN, ControlType::UNKNOWN};
    std::array<std::string, 2> heater_control_name_;
    helix::Subject subj_nozzle_today_{};
    char buf_nozzle_today_[96];
    helix::Subject subj_bed_today_{};
    char buf_bed_today_[96];
    helix::Subject subj_nozzle_note_{};
    char buf_nozzle_note_[64];
    helix::Subject subj_bed_note_{};
    char buf_bed_note_[64];
    helix::Subject subj_nozzle_note_warn_{}; // int 0/1
    helix::Subject subj_bed_note_warn_{};    // int 0/1
    std::array<helix::Subject, 4> subj_preset_deg_{};
    char buf_preset_deg_[4][16];
    helix::Subject subj_preset_sel_{}; // int slot, -1 for a typed temperature
    helix::Subject subj_duration_text_{};
    char buf_duration_text_[128];
    helix::Subject subj_heats_to_text_{};
    char buf_heats_to_text_[32];
    helix::Subject subj_method_text_{};
    char buf_method_text_[32];
    helix::Subject subj_cta_text_{};
    char buf_cta_text_[32];
    helix::Subject subj_restart_note_{};
    char buf_restart_note_[96];
    helix::Subject subj_fan_row_shown_{}; // int 0/1
    helix::Subject subj_fan_locked_{};    // int 0/1: the heater already names its fan
    helix::Subject subj_power_known_{};   // int 0/1: heater power from the printer database
    helix::Subject subj_power_pick_{};    // int 0 none, 1..3 kPowerChoicesW, 4 other
    helix::Subject subj_switch_ready_{};  // int 0/1: a heater power is known or picked
    helix::Subject subj_power_source_{};
    char buf_power_source_[96];
    std::array<helix::Subject, 4> subj_power_chip_{};
    char buf_power_chip_[4][16];
    helix::Subject subj_switch_step_gets_{};
    char buf_switch_step_gets_[32];
    helix::Subject subj_switch_step_power_{};
    char buf_switch_step_power_[48];
    helix::Subject subj_switch_run_text_{};
    char buf_switch_run_text_[96];
    ObserverGuard history_observer_;
    ObserverGuard language_observer_;

    // Progress tracking for calibration
    helix::Subject subj_pid_progress_{}; // int 0-100
    helix::Subject subj_pid_progress_text_{};
    char buf_pid_progress_text_[64];
    helix::Subject subj_pid_eta_{};
    char buf_pid_eta_[32];
    int pid_estimated_total_ = 3;      // Dynamic estimate, starts at 3
    bool has_sample_progress_ = false; // True once first sample callback arrives

    // Tick (lv_tick_get) when the current CALIBRATING run began; 0 when not calibrating.
    // Drives the "taking longer than expected" backstop (#988): once a run exceeds a
    // generous per-heater threshold the status text reassures the user and points at the
    // existing Abort button, rather than hard-failing on the RPC timeout.
    uint32_t cal_start_tick_ms_ = 0;

    // Phase-aware progress tracker
    PidProgressTracker progress_tracker_;

    // Temperature observer for progress tracking
    ObserverGuard progress_temp_observer_;
    SubjectLifetime progress_temp_lifetime_; // for dynamic extruder subject

    // ETA update timer (fires every ~3 seconds to refresh ETA display)
    lv_timer_t* eta_update_timer_ = nullptr;

    void start_progress_tracking();
    /// Follow the run's heater and refresh the ETA, keeping what the tracker
    /// has measured so far: a wake from the screensaver resumes a run.
    void attach_progress_tracking();
    /// The temperature subject of the heater this run calibrates, or nullptr.
    lv_subject_t* progress_temp_subject();
    void stop_progress_tracking();

    /// Cancel the ETA refresh timer. Safe to call when none is armed, and safe
    /// from the destructor — unlike stop_progress_tracking(), it touches only
    /// the timer, not the observer guards.
    void cancel_eta_timer();
    void on_progress_temperature(int temp_tenths);
    void update_progress_display();
    static void on_eta_timer_tick(lv_timer_t* timer);

    // Progress handler (called from UI thread via queue)
    void on_pid_progress(int sample, float tolerance);

    // Persist measured calibration rates for future ETA estimates
    void save_calibration_history();

    void on_ui_destroyed() override;

    // Widget references
    lv_obj_t* fan_slider_ = nullptr;

    // Temperature graph for calibrating state
    TemperatureService* temp_control_panel_ = nullptr;
    ui_temp_graph_t* pid_graph_ = nullptr;
    SeriesId pid_graph_series_id_ = SeriesId::None;

    // State management
    void set_state(State new_state);

    // Fan control
    void turn_off_fan();

    // UI setup (called by create())
    void setup_widgets();

    // Temperature graph management
    void setup_pid_graph();
    void teardown_pid_graph();

    // UI updates
    void update_fan_slider(int speed);
    void update_temp_display();
    void update_temp_hint();

    // G-code commands
    void send_pid_calibrate();
    void send_mpc_calibrate();
    void send_save_config();
    void fetch_old_pid_values();

    // MPC-specific methods
    /**
     * @brief Query the firmware for the selected heater's control type
     *
     * @param preselect_mpc Select MPC once the answer arrives. Activation wants
     *        this; a re-read triggered by the MPC button has already selected
     *        it, and a late answer must not override a PID choice made since.
     */
    void detect_heater_control_type(bool preselect_mpc = true);
    void start_migration(CalibMethod target, bool adding_fan);
    void confirm_migration();
    void begin_calibration(CalibMethod method);
    /// Begin @p method once the API's own klippy state reads READY. The config
    /// editor's printer.info poll sees Klipper ready after the migration's
    /// restart a moment before notify_klippy_ready reaches the client, and the
    /// API refuses gcode until it does.
    void begin_calibration_when_ready(CalibMethod method);
    void cancel_klippy_ready_wait();
    /// End the wait in ERROR, asking for a fresh start.
    void fail_klippy_ready_wait(const char* why);
    void update_migration_notice();
    void set_page(Page page);
    void show_switch_page();
    /// Re-renders every string this panel formats with lv_tr(): first show and a language switch.
    void refresh_translated_text();
    void refresh_switch_text();
    void update_switch_ready();
    void refresh_heater_controls();
    void update_heater_cards();
    /// The firmware refuses to calibrate this heater.
    [[nodiscard]] bool heater_locked(Heater heater) const;
    void update_badges();
    void update_cta();
    void select_preset(int slot);
    [[nodiscard]] int preset_temp(int slot) const;
    void refresh_preset_temps();
    /// The part-fan switch is shown and off: the user declined fan measurement.
    [[nodiscard]] bool fan_declined() const;
    void on_mpc_result(const MoonrakerAdvancedAPI::MPCResult& result);
    void on_mpc_progress(int phase, int total_phases, const std::string& desc);

    // Format a PID value with optional delta percentage against old value
    void format_pid_value(char* buf, size_t buf_size, float new_val, float old_val);
    /// Records the tuned heater for the Calibration screen once its result is kept.
    void record_kept_result();

    // Update the wattage display subject from heater_wattage_
    void update_wattage_display();

    // Fan section visibility — single source of truth for both subjects
    void update_fan_section_visibility();

    /// The Klipper heater the selected heater calibrates: the picked head's
    /// heater, or "heater_bed".
    std::string heater_name() const;
    /// The nozzle heater the Nozzle card means, whichever heater is selected.
    std::string nozzle_heater_name() const;
    /// The extruder object of the picked head, which keys its temperature.
    std::string extruder_name() const;
    /// Part-fan gcode (M106/M107) drives the active tool's fan, so it only
    /// cools the heater being tuned when that heater is the active tool's.
    bool part_fan_reaches_heater() const;
    /// The Klipper fan object that cools the heater being tuned, or "" where
    /// no part fan reaches it or discovery did not find that object.
    std::string mpc_cooling_fan() const;
    /// The user took the offer to name a part fan on a heater already on MPC.
    bool adding_cooling_fan();
    /// build_control_migration_edits() for the selected heater.
    std::vector<helix::system::ConfigEdit> control_migration_edits(CalibMethod target) const;
    /// The catalog's minutes for the selected heater at the picked temperature,
    /// with the part-fan row as shown: the intro's footer and the switch page read it.
    [[nodiscard]] int estimated_minutes(CalibMethod method) const;
    /// The part fan a config rewrite names: none when the owner switched it off.
    [[nodiscard]] std::string migration_cooling_fan() const;
    /// The filament system refuses to heat the selected nozzle: warns and
    /// answers true. A bed is never refused.
    [[nodiscard]] bool nozzle_heat_refused() const;

    // Event handlers
    void handle_heater_extruder_clicked();
    void handle_heater_bed_clicked();
    void handle_head_clicked(int head);
    void on_active_tool_changed();
    void handle_temp_up();
    void handle_temp_down();
    void handle_start_clicked();
    void handle_abort_clicked();
    void handle_done_clicked();
    void handle_result_save();
    void handle_result_keep();
    void handle_result_discard();
    /// Reads what Klipper staged, then shows the result page with its choices; a run
    /// that switched the heater's control saves at once instead.
    void show_review(std::vector<helix::calibration::ResultRow> rows);
    /// This run's result in @p pending (configfile.save_config_pending_items).
    [[nodiscard]] helix::calibration::ResultFacts result_facts(const nlohmann::json& pending) const;
    /// The staged result vanished (a Klipper restart): ERROR, saying so.
    void fail_result_lost();
    void handle_retry_clicked();
    void handle_preset_clicked(int temp, const char* material_name);
    void handle_method_pid_clicked();
    void handle_method_mpc_clicked();
    void handle_wattage_up();
    void handle_wattage_down();
    void handle_fan_quick_clicked();
    void handle_fan_detailed_clicked();
    void handle_fan_thorough_clicked();
    void handle_back_clicked();
    void handle_measure_fan_row_clicked();
    void handle_power_pick(int pick);
    void handle_power_change();
    void handle_keep_pid_clicked();
    void handle_switch_mpc_clicked();

    static void on_fan_slider_changed(lv_event_t* e);
    // Material preset callbacks
    // One handler per heater; the preset slot is parsed from the clicked
    // button's name ("btn_preset_mN" / "btn_preset_bed_mN") and resolved to a
    // material through helix::presets.
    static void on_pid_preset_material(lv_event_t* e);
};

// Global instance accessor
// Defined out of line: the ESP32 build, which excludes this panel, supplies its own.
PIDCalibrationPanel& get_global_pid_cal_panel();
