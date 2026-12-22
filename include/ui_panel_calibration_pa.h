// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_types.h"
#include "calibration_owned_heat.h"
#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "i_moonraker_api.h"
#include "overlay_base.h"
#include "pa_calibration.h"
#include "pa_calibration_run.h"
#include "pa_result_store.h"
#include "spoolman_types.h"
#include "subject_managed_panel.h"

#include <functional>
#include <lvgl.h>
#include <optional>
#include <string>
#include <utility>

/**
 * @file ui_panel_calibration_pa.h
 * @brief Automatic pressure-advance calibration overlay
 *
 * Sits beside Z Calibration and Tool Offsets. Pick a tool and a nozzle
 * temperature, let the printer measure pressure advance on its own, then read
 * the number off the screen and type it into a slicer.
 *
 * ## Why this screen can exist at all
 *
 * Stock Klipper cannot do this: its documented method is TUNING_TOWER plus a
 * human judging a printed part. Only firmwares that measure extrusion
 * back-pressure themselves can, and helix::pacal owns which those are. When no
 * provider matches, `printer_has_pa_cal` stays 0 and the entry point is hidden
 * - the screen never claims a capability the machine lacks.
 *
 * ## The run
 *
 * The firmware command assumes a hot nozzle, so the panel owns the heat-up and
 * the procedure owns the measurement. That is also why the wait is presented as
 * two phases rather than one spinner: heating is two minutes of a rising
 * number, measuring is half a minute of the machine extruding, and they feel
 * nothing alike.
 *
 *   IDLE --(Start, confirmed)--> HEATING --(at target)--> MEASURING
 *        <-------------------- COMPLETE / ERROR <--------'
 *
 * ## What happens to the number
 *
 * This panel never sends SET_PRESSURE_ADVANCE or SAVE_CONFIG; whether the
 * printer keeps the value is the firmware's own behaviour, stated on the
 * result. The panel records it in Moonraker for other clients and, when
 * Spoolman names the spool it belongs to, offers Save to Spool: the filament
 * then carries its K to every printer that activates it. Re-measure stays the
 * quiet button.
 *
 * ## Subject bindings
 *
 * - pa_cal_state (int) - State below; drives which stage card is visible
 * - pa_cal_multi_tool / pa_cal_tool_count (int) - tool row shape
 * - pa_cal_tool_selected_N / pa_cal_tool_sub_N - per-tool chip
 * - pa_cal_inputs_live (int) - 1 while the target column is editable
 * - pa_cal_temp_display / pa_cal_temp_note (string)
 * - pa_cal_preset_selected_N (int) / pa_cal_preset_temp_N (string)
 * - pa_cal_progress (int 0-100), pa_cal_phase_label / _big / _big_sub /
 *   _remaining / _prog_foot (string)
 * - pa_cal_phase_state_N (int 0=pending,1=now,2=done), _phase_name_N,
 *   _phase_meta_N (string)
 * - pa_cal_result / _result_sanity (string), pa_cal_result_plausible (int)
 * - pa_cal_spool_text (string), pa_cal_can_save_spool (int)
 * - pa_cal_error_title / _detail / _hint (string)
 * - pa_cal_action_text (string), pa_cal_action_is_stop (int)
 * - intro: pa_cal_has_filament / pa_cal_filament_color (int), pa_cal_filament_name /
 *   _filament_sub / _intro_heat (string)
 */
namespace helix::ui {

class PACalibrationPanel : public OverlayBase {
  public:
    /// Fixed subject slots. Chips beyond the printer's tool count are never
    /// built - <repeat> is driven by pa_cal_tool_count.
    static constexpr int kMaxTools = 8;

    /// Preset slots, mirroring helix::presets::kPresetCount.
    static constexpr int kPresetSlots = 4;

    /// The two phases of a run, in order. Heating is nearly the whole wait.
    static constexpr int kPhaseHeat = 0;
    static constexpr int kPhaseMeasure = 1;
    static constexpr int kPhaseCount = 2;

    /// Everything the stage looks like follows from this one int.
    enum State : int {
        IDLE = 0,      ///< target editable, explanation (and last value) shown
        HEATING = 1,   ///< bringing the nozzle to target; the long phase
        MEASURING = 2, ///< the firmware command is running
        COMPLETE = 3,  ///< a number exists and is the whole stage
        ERROR = 4      ///< refused or failed; nothing changed
    };

    /// Nozzle bounds for the stepper. Deliberately the same span the brief
    /// states, not the heater's absolute maximum: this is a printing
    /// temperature, not a stress test.
    static constexpr int kTempMin = 170;
    static constexpr int kTempMax = 300;
    static constexpr int kTempStep = 5;
    static constexpr int kTempDefault = 245;
    /// target_temp_ while neither a preset nor the loaded spool gives one.
    static constexpr int kTempNotChosen = 0;

    /// Considered "at target" once within this many degrees. Klipper settles
    /// slowly and the firmware command does its own final wait.
    static constexpr float kAtTargetToleranceC = 2.0f;

    /// Rough cost of the measurement itself, for the remaining-time clock.
    /// Heating dominates; this only has to stop the clock reading 0:00 for the
    /// last half-minute.
    static constexpr int kMeasureSecondsEstimate = 40;

    ~PACalibrationPanel() override;

    void init_subjects() override;
    void deinit_subjects();

    void register_callbacks() override;

    const char* get_name() const override {
        return "PA Calibration";
    }
    const char* xml_component() const override {
        return "calibration_pa_panel";
    }
    /// Freed on close, or kept for a fast reopen (OverlayRetention).
    bool destroy_on_close() const override {
        return true;
    }
    /// The calibration screens run for minutes and are drawn full width beside
    /// the nav bar, with no gap showing the panel beneath. #1178
    [[nodiscard]] bool is_destination() const override {
        return true;
    }

    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;
    void cleanup() override;

    void set_api(IMoonrakerAPI* api) {
        api_ = api;
    }

    State get_state() const {
        return state_;
    }

    /// The measured value, or 0 when no run has completed this session.
    float last_result() const {
        return result_k_;
    }

    /// The nozzle temperature to measure a filament at: the middle of its
    /// spool's range when the slot states one, else its material's
    /// recommendation, on the panel's step and inside its limits.
    static int temp_for_filament(const std::string& material, int nozzle_temp_min,
                                 int nozzle_temp_max);

    /// Ready the panel for the filament at the nozzle: its temperature, and
    /// its material on the result. The run still starts from Start.
    void prepare_for_filament(const std::string& material, int nozzle_temp_min,
                              int nozzle_temp_max);
    /// Opened for no filament in particular: the result names a preset or nothing.
    void clear_filament() {
        filament_material_.clear();
    }

    /// Ends a run while the client can still send, turning its heat off. Shutdown
    /// and printer switches reach the panel only after the client is gone.
    void before_disconnect();

    /// Whether this printer can measure pressure advance at all. The Controls
    /// entry is bound to the same capability through `printer_has_pa_cal`.
    static bool printer_supports_calibration();

    //
    // Test seams
    //

    /// Drive the state machine directly, without a printer.
    void begin_run_for_test() {
        begin_run();
    }
    bool heater_held_for_test() const {
        return heat_.held();
    }
    void stop_run_for_test(bool user_requested) {
        stop_run(user_requested);
    }
    bool owed_off_settling_for_test() const {
        return heat_.settle_timer_armed();
    }
    void flush_owed_off_for_test() {
        heat_.flush_owed();
    }
    lv_timer_t* run_timer_for_test() const {
        return run_timer_;
    }
    void fire_run_timer_for_test() {
        handle_run_timer();
    }
    void set_state_for_test(State s) {
        set_state(s);
    }
    void on_result_for_test(float k) {
        on_result(k);
    }
    void on_error_for_test(const std::string& message) {
        on_error(message);
    }
    void save_to_spool_for_test() {
        save_to_spool();
    }
    int target_temp_for_test() const {
        return target_temp_;
    }
    int selected_tool_for_test() const {
        return selected_tool_;
    }
    lv_timer_t* eta_timer_for_test() const {
        return eta_timer_;
    }
    void arm_eta_timer_for_test() {
        arm_eta_timer();
    }

  private:
    /// The nozzle heating alone never takes this long on a working machine.
    static constexpr uint32_t kHeatDeadlineMs = 600000;
    /// Past the firmware command's own limit, so a late result still lands.
    static constexpr uint32_t kMeasureDeadlineGraceMs = 60000;

    // run control
    void confirm_and_start();
    /// confirm_and_start() once the bed is known clear.
    void confirm_once_bed_clear();
    void begin_run();
    void begin_measure();
    void stop_run(bool user_requested);
    /// A run that stopped short gives its heat back. Skipped for a preheat the
    /// run did not start; owed until reconnect when the link is down.
    void abandon_run_heat();
    /// Normal endings, where a preheat the run began on is cleared too.
    void finish_run_heat();
    static void send_heater_off(const std::string& heater);
    /// Typical minutes for a run on this printer, for the pre-run copy.
    int estimate_minutes() const;
    void on_result(float k);
    void on_error(const std::string& message);
    void on_attempt(const helix::pacal::Attempt& attempt);
    /// Stop the run in progress, if any, and forget it.
    void stop_measurement();

    // state / display
    void set_state(State s);
    /// Repaint the tool chips. `adopt_active` seeds the selection from the
    /// tool currently on the carriage - true only when the screen opens. On a
    /// plain refresh the selection is the USER's, and must not be dragged back
    /// to the mounted tool: a toolchange takes ~20s to confirm (and on some
    /// backends never reports at all), so following it would snap the chip back
    /// under the finger and read as a dead button.
    void refresh_tools(bool adopt_active = false);
    void refresh_presets();
    void update_temp_display();
    void update_action_button();
    void update_phase_rows();
    void update_progress_display();
    /// The intro's filament card (the selected tool's filament and the last K)
    /// and its heat badge.
    void refresh_intro();
    /// Selects the preset that fits the measured filament and its temperature.
    /// Without one, no preset and the spool's own temperature, or none.
    void adopt_loaded_preset();
    /// adopt_loaded_preset() when another lane's filament is measured than the
    /// preset was last chosen for. The preset is left alone while a run or its
    /// result is on screen, and where a slot's Calibrate PA chose the filament.
    void follow_measured_lane();
    /// One tap on a temperature arrow, from the default when none is chosen.
    void step_temp(int delta);
    /// The lane whose filament a run extrudes: the picked tool's where there is a
    /// picker, else the lane in the nozzle. Nullopt when the filament system names none.
    [[nodiscard]] std::optional<SlotInfo> measured_lane() const;
    /// Find the spool the result belongs to, record the result for other
    /// clients, and offer Save to Spool when the spool can hold it.
    void store_result(const std::string& provider_id);
    void save_to_spool();
    /// The line under Save to Spool: what the spool lookup found, and the lane it also writes to.
    std::string spool_status_text(std::optional<helix::pa::SpoolLookup> found) const;

    /// Split a firmware refusal into a short title and the verbatim detail.
    /// The machine's own sentence is the most valuable text on the screen when
    /// it appears, so it is never truncated into a title.
    void show_error(const std::string& message);

    // heating
    void start_heat_tracking();
    void stop_heat_tracking();
    void on_nozzle_temp(int temp_deci);
    /// Cancel the ETA timer. Safe with none armed and safe from the
    /// destructor, which is why it is separate from stop_heat_tracking().
    void cancel_eta_timer();
    /// The run's deadline while one is live.
    void cancel_run_timer();
    void arm_run_timer(uint32_t ms);
    void handle_run_timer();
    static void on_run_timer(lv_timer_t* timer);
    /// Start the once-a-second remaining-time tick, replacing any armed one.
    void arm_eta_timer();
    static void on_eta_tick(lv_timer_t* timer);

    /// Klipper name of the heater behind the selected tool.
    std::string selected_heater() const;

    /// Mount `tool` on the carriage, when the printer is a tool changer and
    /// that tool is not already the active one. A real toolchange: it moves the
    /// machine, so it is refused outright while a run owns it.
    void select_tool(int tool);

    IMoonrakerAPI* api_ = nullptr;

    State state_ = IDLE;
    int selected_tool_ = 0;
    int target_temp_ = kTempDefault;
    int selected_preset_ = -1;
    float result_k_ = 0.0f;
    bool have_result_ = false;
    /// Tool and temperature the stored result came from. A K with no material
    /// or temperature attached to it is nearly useless a week later.
    /// The lane measured, as it was when the result came. Nullopt when none fed
    /// the nozzle, and then no lane takes the result.
    std::optional<SlotInfo> result_lane_;
    int result_temp_ = 0;
    std::string result_material_;
    /// The material of the filament the panel was opened for, named on the
    /// result when no preset chip is selected.
    std::string filament_material_;
    /// The spool the result belongs to, when Spoolman named one.
    std::optional<SpoolInfo> result_spool_;
    /// The lane Save to Spool writes to, when one feeds the measured tool and holds a spool.
    std::optional<helix::pa::LaneTarget> lane_target_;

    /// The run in progress, whatever kind the printer needs. Its stop() ends it
    /// at the next safe point and sends what the printer is owed.
    std::shared_ptr<helix::pacal::Run> run_;

    /// Target the nozzle already had when the run began. Nonzero means someone
    /// else's heat, which shutdown leaves alone.
    int prior_target_c_ = 0;

    helix::CalibrationOwnedHeat heat_{"PACalibration", &PACalibrationPanel::send_heater_off};

    /// Ticks when the current phase began, for the remaining-time clock.
    uint32_t phase_start_tick_ms_ = 0;
    float heat_start_temp_ = 0.0f;
    int attempts_seen_ = 0;
    int attempts_expected_ = 0;

    SubjectManager subjects_;

    helix::Subject state_subject_{};
    helix::Subject multi_tool_{};
    helix::Subject tool_count_{};
    helix::Subject inputs_live_{};
    helix::Subject progress_{};
    helix::Subject result_plausible_{};
    helix::Subject action_is_stop_{};
    helix::Subject has_filament_{};
    helix::Subject filament_color_{};

    helix::Subject tool_selected_[kMaxTools]{};
    helix::Subject tool_sub_[kMaxTools]{};
    char tool_sub_buf_[kMaxTools][32] = {};

    helix::Subject preset_selected_[kPresetSlots]{};
    helix::Subject preset_temp_[kPresetSlots]{};
    char preset_temp_buf_[kPresetSlots][16] = {};

    helix::Subject phase_state_[kPhaseCount]{};
    helix::Subject phase_name_[kPhaseCount]{};
    helix::Subject phase_meta_[kPhaseCount]{};
    char phase_name_buf_[kPhaseCount][32] = {};
    char phase_meta_buf_[kPhaseCount][32] = {};

    helix::Subject temp_display_{};
    char temp_display_buf_[16] = {};
    helix::Subject temp_note_{};
    char temp_note_buf_[48] = {};

    helix::Subject phase_label_{};
    char phase_label_buf_[32] = {};
    helix::Subject big_{};
    char big_buf_[16] = {};
    helix::Subject big_sub_{};
    char big_sub_buf_[24] = {};
    helix::Subject remaining_{};
    char remaining_buf_[16] = {};
    helix::Subject prog_foot_{};
    char prog_foot_buf_[192] = {};

    helix::Subject result_{};
    char result_buf_[16] = {};
    helix::Subject result_sanity_{};
    char result_sanity_buf_[256] = {};
    helix::Subject keep_note_{};
    char keep_note_buf_[384] = {};

    helix::Subject error_title_{};
    char error_title_buf_[64] = {};
    helix::Subject error_detail_{};
    char error_detail_buf_[320] = {};
    helix::Subject error_hint_{};
    char error_hint_buf_[160] = {};

    helix::Subject action_text_{};
    char action_text_buf_[24] = {};

    /// Where Save to Spool writes, or why it cannot.
    helix::Subject spool_text_{};
    char spool_text_buf_[96] = {};
    helix::Subject can_save_spool_{};

    helix::Subject filament_name_{};
    char filament_name_buf_[64] = {};
    helix::Subject filament_sub_{};
    char filament_sub_buf_[96] = {};
    helix::Subject intro_heat_{};
    char intro_heat_buf_[32] = {};

    /// Follows the printer's own active tool, so the chips show what is
    /// actually mounted rather than what was last tapped.
    ObserverGuard active_tool_observer_;
    ObserverGuard current_slot_observer_;
    ObserverGuard filament_loaded_observer_;
    /// The measured lane and its material the preset was last chosen for.
    std::pair<int, std::string> preset_lane_{-1, {}};

    // Heat-up tracking
    ObserverGuard temp_observer_;
    SubjectLifetime temp_lifetime_;
    lv_timer_t* eta_timer_ = nullptr;
    lv_timer_t* run_timer_ = nullptr;
};

/// Singleton accessor (lazily created, destroyed via StaticPanelRegistry)
inline PACalibrationPanel& get_global_pa_cal_panel() {
    return lazy_global<PACalibrationPanel>("PACalibrationPanel");
}

/// Open the PA calibration panel over @p parent_screen, wired to the active API.
void open_pa_cal_panel(lv_obj_t* parent_screen);

/// Open it ready to measure the filament at the nozzle (a slot's Calibrate PA).
void open_pa_cal_panel_for_filament(lv_obj_t* parent_screen, const std::string& material,
                                    int nozzle_temp_min, int nozzle_temp_max);

} // namespace helix::ui
