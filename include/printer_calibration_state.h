// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "calibration_types.h"
#include "core/subject.h"
#include "idle_timeout_busy.h"
#include "json_fwd.h"
#include "state/volatile_subjects.h"
#include "subject_managed_panel.h"

#include <atomic>
#include <lvgl.h>
#include <mutex>
#include <optional>

namespace helix {

/**
 * @brief Manages calibration and configuration subjects for printer state
 *
 * Tracks firmware retraction settings, manual probe state, and motor enabled state.
 * These subjects are used by calibration panels and Z-offset workflows.
 *
 * One of PrinterState's domain sub-states.
 *
 * ## Firmware Retraction (4 subjects)
 * - retract_length_: Length in centimillimeters (0.8mm stored as 80)
 * - retract_speed_: Speed in mm/s (integer)
 * - unretract_extra_length_: Extra length in centimillimeters
 * - unretract_speed_: Speed in mm/s (integer)
 *
 * ## Manual Probe (2 subjects)
 * - manual_probe_active_: 0=inactive, 1=active (during PROBE_CALIBRATE)
 * - manual_probe_z_position_: Z position in microns (0.125mm stored as 125)
 *
 * ## Motor State (1 subject)
 * - motors_enabled_: 0=disabled (Idle), 1=enabled (Ready/Printing)
 *
 * @note Thread safety: update_from_status() should be called from the main thread
 *       (typically deferred there by PrinterState)
 */
class PrinterCalibrationState {
  public:
    PrinterCalibrationState() = default;
    ~PrinterCalibrationState() = default;

    PrinterCalibrationState(const PrinterCalibrationState&) = delete;
    PrinterCalibrationState& operator=(const PrinterCalibrationState&) = delete;

    /**
     * @brief Initialize calibration subjects
     * @param register_xml If true, register subjects with LVGL XML system
     */
    void init_subjects(bool register_xml = true);

    /**
     * @brief Deinitialize subjects (called by SubjectManager automatically)
     */
    void deinit_subjects();

    /// Forget the printer this state described: the plain members that
    /// deinit_subjects() leaves alone. PrinterState::clear_printer_data() runs it.
    void clear_data() {
        busy_queue_toast_shown_.store(false, std::memory_order_relaxed);
        if (subjects_initialized_) {
            lv_subject_set_int(&load_cell_calibrated_, -1);
        }
        // The debounced view of idle_timeout.printing is not a subject; latched,
        // it makes is_blocking_operation_active() read true for the next printer.
        idle_timeout_busy_.set_printing(false);
        std::lock_guard<std::mutex> lock(applied_shaper_mutex_);
        applied_shaper_.reset();
    }

    /// The input shaper a live SET_INPUT_SHAPER put in force. Klipper reports no shaper
    /// object and its config readback still holds the file as of the last start, so this
    /// is what the printer runs until it restarts. Any thread.
    void note_input_shaper_applied(const InputShaperConfig& config) {
        std::lock_guard<std::mutex> lock(applied_shaper_mutex_);
        applied_shaper_ = config;
    }

    /// The shaper noted since Klipper last restarted, if any. Any thread.
    [[nodiscard]] std::optional<InputShaperConfig> applied_input_shaper() const {
        std::lock_guard<std::mutex> lock(applied_shaper_mutex_);
        return applied_shaper_;
    }

    /**
     * @brief Update calibration state from Moonraker status JSON
     *
     * Parses firmware_retraction, manual_probe, and idle_timeout sections.
     *
     * @param status JSON status object from Moonraker
     */
    void update_from_status(const nlohmann::json& status);

    // Subject Accessors

    /**
     * @brief Get manual probe active subject
     * @return Integer subject: 0=inactive, 1=active
     */
    lv_subject_t* get_manual_probe_active_subject() {
        return &manual_probe_active_;
    }

    /**
     * @brief Get manual probe Z position subject
     * @return Integer subject: Z position in microns
     */
    lv_subject_t* get_manual_probe_z_position_subject() {
        return &manual_probe_z_position_;
    }

    /// The load cell probe's is_calibrated: -1 none reported, 0 no, 1 yes.
    lv_subject_t* get_load_cell_calibrated_subject() {
        return &load_cell_calibrated_;
    }

    /// The same value; -1 before the subjects exist. Main thread only.
    [[nodiscard]] int load_cell_calibrated() const {
        auto* self = const_cast<PrinterCalibrationState*>(this);
        return subjects_initialized_ ? lv_subject_get_int(&self->load_cell_calibrated_) : -1;
    }

    /**
     * @brief Get motors enabled subject
     * @return Integer subject: 0=disabled, 1=enabled
     */
    lv_subject_t* get_motors_enabled_subject() {
        return &motors_enabled_;
    }

    /**
     * @brief Get idle_timeout "Printing" subject
     *
     * Returns 1 when Klipper's idle_timeout.state == "Printing" — its canonical
     * busy flag, true for the full duration of any blocking operation (G28,
     * BED_MESH_CALIBRATE, QGL, PROBE_ACCURACY, long macro) as well as during a
     * real file print. 0 for "Ready"/"Idle". Consumers combine this with the
     * print-job state to isolate blocking non-print operations.
     *
     * @return Integer subject: 1 if idle_timeout.state == "Printing", else 0
     */
    lv_subject_t* get_idle_timeout_printing_subject() {
        return &idle_timeout_printing_;
    }

    /// Lifetime-token overload: observers on the idle subject must hold the
    /// token because deinit_subjects() (printer switch, test re-init) frees
    /// the subject under them.
    lv_subject_t* get_idle_timeout_printing_subject(std::shared_ptr<bool>& lifetime) {
        lifetime = idle_timeout_printing_lifetime_;
        return &idle_timeout_printing_;
    }

    /**
     * @brief Debounced busy flag for the blocking-operation guard
     *
     * The subject above is the literal Klipper state and flips on every burst of
     * executing gcode, housekeeping delayed_gcode included. Callers deciding
     * whether to refuse or queue gcode want this instead — see IdleTimeoutBusy
     * for why the raw flag is not usable as a gate.
     */
    IdleTimeoutBusy& idle_timeout_busy() {
        return idle_timeout_busy_;
    }

    /**
     * @brief Get retract length subject
     * @return Integer subject: length in centimillimeters
     */
    lv_subject_t* get_retract_length_subject() {
        return &retract_length_;
    }

    /**
     * @brief Get retract speed subject
     * @return Integer subject: speed in mm/s
     */
    lv_subject_t* get_retract_speed_subject() {
        return &retract_speed_;
    }

    /**
     * @brief Get unretract extra length subject
     * @return Integer subject: length in centimillimeters
     */
    lv_subject_t* get_unretract_extra_length_subject() {
        return &unretract_extra_length_;
    }

    /**
     * @brief Get unretract speed subject
     * @return Integer subject: speed in mm/s
     */
    lv_subject_t* get_unretract_speed_subject() {
        return &unretract_speed_;
    }

    /**
     * @brief Claim the "printer is busy — your change will queue" toast for the
     *        current blocking episode.
     *
     * The discretionary-gcode busy guard lets benign commands (fan/temp/LED) queue
     * behind a blocking op instead of rejecting them, and wants to tell the user
     * ONCE per episode rather than once per command (a burst of benign commands
     * would otherwise stack back-to-back toasts). Returns true for the first caller after the
     * blocking op started, false thereafter, until PrinterState re-arms it via
     * arm_busy_queue_toast() once the composite blocking condition clears.
     *
     * Both claim and re-arm normally run on the main thread (status parsing is
     * queued to it, and NOTIFY_INFO self-defers). The flag is atomic purely so a
     * background caller of execute_gcode remains safe against the concurrent
     * re-arm; it is a lone flag with no data published alongside it, so relaxed
     * ordering is sufficient.
     */
    bool claim_busy_queue_toast() {
        return !busy_queue_toast_shown_.exchange(true, std::memory_order_relaxed);
    }

    /// Re-arm the once-per-episode busy-queue toast so the next blocking episode
    /// announces itself again. Called by PrinterState::update_from_status when the
    /// COMPOSITE blocking condition (is_blocking_operation_active) is clear — not on
    /// any single subject's falling edge, which would re-toast mid-episode (#1108).
    void arm_busy_queue_toast() {
        busy_queue_toast_shown_.store(false, std::memory_order_relaxed);
    }

    /**
     * @brief Restore subjects invalidated by a Klipper restart to their defaults.
     *
     * Called by PrinterState on any Klippy state transition. Klipper reports these
     * as DELTA-only fields, so a value cached before a restart otherwise persists
     * until the field next changes, so a freshly-restarted idle printer would
     * look busy and wedge discretionary G-code (#1129).
     */
    void reset_klippy_volatile() {
        volatile_.reset_all();
        // The debounced view is not a subject and so is not in volatile_, but it
        // caches the same delta-only field and would otherwise keep reporting a
        // pre-restart operation as still running — the exact #1129 wedge, just
        // one layer down.
        idle_timeout_busy_.set_printing(false);
        std::lock_guard<std::mutex> lock(applied_shaper_mutex_);
        applied_shaper_.reset();
    }

  private:
    mutable std::mutex applied_shaper_mutex_;
    std::optional<InputShaperConfig> applied_shaper_;

    SubjectManager subjects_;
    helix::subjects::VolatileSubjects volatile_;
    bool subjects_initialized_ = false;

    // Firmware retraction settings (from firmware_retraction Klipper module)
    // Lengths stored as centimillimeters (x100) to preserve 0.01mm precision with integers
    helix::Subject retract_length_{};         // centimm (e.g., 80 = 0.8mm)
    helix::Subject retract_speed_{};          // mm/s (integer, e.g., 35)
    helix::Subject unretract_extra_length_{}; // centimm (e.g., 0 = 0.0mm)
    helix::Subject unretract_speed_{};        // mm/s (integer, e.g., 35)

    // Manual probe subjects (for Z-offset calibration)
    helix::Subject manual_probe_active_{};     // 0=inactive, 1=active (PROBE_CALIBRATE running)
    helix::Subject manual_probe_z_position_{}; // Z position * 1000 (for 0.001mm resolution)

    helix::Subject load_cell_calibrated_{}; // -1 none, 0 uncalibrated, 1 calibrated

    // Motor enabled state (from idle_timeout.state)
    helix::Subject motors_enabled_{}; // 0=disabled (Idle), 1=enabled (Ready/Printing)

    // idle_timeout.state == "Printing" flag (Klipper's canonical busy indicator)
    helix::Subject idle_timeout_printing_{}; // 0=not printing/busy, 1=state == "Printing"
    /// False once deinit_subjects() frees the subject. Handed to observers so
    /// their removal can tell a live subject from a freed one.
    std::shared_ptr<bool> idle_timeout_printing_lifetime_;

    // Debounced view of the same flag, used by the blocking-op guard. The subject
    // above stays the literal Klipper state; this one waits for it to settle.
    IdleTimeoutBusy idle_timeout_busy_;

    // Latches the once-per-blocking-episode "your change will queue" toast. Claimed
    // by the busy guard, re-armed on the blocking op's falling edge in
    // PrinterState::update_from_status; atomic for a background execute_gcode
    // caller (see claim_busy_queue_toast()).
    std::atomic<bool> busy_queue_toast_shown_{false};
};

} // namespace helix
