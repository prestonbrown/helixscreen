// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_calibration_holds.h"

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "core/operation_timeout_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "helix/xml/indexed_subject_pool.h"
#include "moonraker_error.h"
#include "overlay_base.h"
#include "save_config_restart.h"
#include "subject_managed_panel.h"
#include "tool_offset_calibration.h"

#include <lvgl.h>
#include <string>

/**
 * @file ui_panel_calibration_tool_offset.h
 * @brief Automatic tool offset calibration overlay for tool changers
 *
 * Shown from the Controls / Advanced calibration entry points when the
 * printer is a tool changer that defines klipper-toolchanger's
 * CALIBRATE_TOOL_OFFSETS macro (helix::tool_offset_calibration::resolve_procedure).
 * The macro owns the whole procedure - heating, selecting each tool, probing
 * it on the sensor, writing the result into the tool's gcode_x/y/z_offset -
 * so this panel runs it, follows it, and offers the one thing the macro does
 * not do: the SAVE_CONFIG that persists the result.
 *
 * ## What the rows show
 *
 * One row per tool. Every row shows the tool's current X/Y/Z offset - the
 * same numbers ToolState carries for the tune overlay and the save path, read
 * off the `tool T<n>` objects through helix::tool_offsets, never parsed off
 * the console. Which tool the others are measured against, how the nozzles
 * are heated and what the sensor is are the macro's business: nothing here
 * assumes a reference tool, and no sensor position is shown.
 *
 * A run is one blocking gcode, and its completion is the only progress this
 * screen follows: the status line reads Calibrating until the rpc answers,
 * and the rows keep showing the offsets as the macro writes them (ToolState
 * publishes every write). No row says which tool is under the probe: status
 * only says which tool is mounted, and the tool the macro measures the
 * others against is mounted without being probed, so the two differ.
 *
 * ## Subject Bindings
 *
 * - tool_cal_status (string) - one-line status
 * - tool_cal_hint (string) - the macro's `description:`, or a built-in note
 * - tool_cal_active (int) - a run is in flight
 * - tool_cal_tool_count (int) - rows the <repeat> builds, one per head
 * - tool_cal_x_N / _y_N / _z_N (string) - the head's offsets, mm
 * - tool_cal_label_N (string) - the head's name; tool_cal_mounted_N (int) its mount
 *
 * Save binds ToolState's own any_tool_offset_dirty: an offset the macro wrote
 * (or anything else changed at runtime) that printer.cfg does not yet hold.
 *
 * ## Stopping
 *
 * The macro blocks Klipper's gcode queue, so there is no clean cancel: Stop
 * is M112 + FIRMWARE_RESTART, with the disconnect it causes suppressed as an
 * expected one. The restart re-reads printer.cfg, so the offsets measured
 * before the stop are discarded with it - as the bed mesh and PID panels
 * discard an interrupted run.
 */
namespace helix::ui {

class ToolOffsetCalibrationPanel : public OverlayBase {
  public:
    /// Ceiling on the calibration rpc. Moonraker never times out
    /// printer.gcode.script, so this is ours alone. The macro heats each tool
    /// before probing it, one after another: ~30 s to measure and up to ~2 min
    /// to heat from cold per tool, so a cold four-tool run is ~10 min. Expiry
    /// does not fail the run while Klipper still reports busy - see
    /// on_run_rpc_error().
    static constexpr uint32_t kCalibrationTimeoutMs = 900000; // 15 min

    ~ToolOffsetCalibrationPanel() override;

    // OverlayBase Interface
    void init_subjects() override;
    lv_obj_t* create(lv_obj_t* parent) override;
    void register_callbacks() override;
    const char* xml_component() const override {
        return "calibration_tool_offset_panel";
    }
    /// Freed on close, or kept for a fast reopen (OverlayRetention).
    bool destroy_on_close() const override {
        return true;
    }
    const char* get_name() const override {
        return "Tool Offset Calibration";
    }
    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;
    void cleanup() override;
    void on_ui_destroyed() override;

    /// Whether the connected printer can run the calibration at all.
    static bool printer_supports_calibration();

    /// Confirm, then run CALIBRATE_TOOL_OFFSETS (no-op while a run is in flight)
    void start_calibration();
    /// The run confirmation, which also stands for "the bed is clear".
    void confirm_calibration();
    /// The run itself, once the user has confirmed
    void begin_run();
    /// The rpc failed. A TIMEOUT while Klipper still reports idle_timeout
    /// "Printing" is not a failure: the macro is still running, so the run
    /// completes on the busy->idle edge instead (public so a test can feed the
    /// timeout without waiting one out).
    void on_run_rpc_error(const MoonrakerError& err);
    /// Stop a run: M112 + firmware restart. Returns false if nothing was running.
    bool abort_in_progress_calibration();
    /// Confirm, then persist every unsaved tool offset (restarts Klipper)
    void save_offsets();
    /// The save itself, once the user has accepted the restart
    void send_save();

    // State access for tests
    [[nodiscard]] bool is_calibration_active() const {
        return run_active_;
    }
    lv_subject_t* get_status_subject() {
        return &status_;
    }
    lv_subject_t* get_active_subject() {
        return &active_;
    }
    lv_subject_t* get_tool_count_subject() {
        return &tool_count_;
    }
    lv_subject_t* get_hint_subject() {
        return &hint_;
    }

    /// The macro printed its own refusal during the run ("Nothing was done"): the rpc will
    /// still answer as a success, so the run fails with @p text instead. No-op without a run.
    void on_run_refused(const std::string& text);

  private:
    void on_run_finished(bool ok, const std::string& error);

    /// Settle a run that did not succeed: the status line and a dismissible alert.
    void on_run_failed(const std::string& error);
    /// The run flag, its subject and the E-stop hold, together.
    void set_run_active(bool active);
    /// Repaint every row from ToolState
    void refresh_rows();
    void refresh_row_values(int head_index);
    /// Light the row of the head the mounted tool prints through.
    void refresh_mounted();
    /// ToolState's tools changed: the rows follow its offsets
    void on_tools_changed();
    /// The rpc timed out under a still-busy printer: finish on the idle edge,
    /// with one more ceiling as the backstop
    void begin_idle_wait();
    void finish_idle_wait();
    /// The confirmation text: heat, probe, what to check first
    std::string start_prompt() const;

    /// A calibration rpc is in flight (or being waited out, see
    /// begin_idle_wait). Cleared by its completion, a failure, or Stop.
    bool run_active_ = false;
    helix::calibration::StageHolds holds_;
    /// Text of the failure that ended the last run or save; empty when it
    /// succeeded. on_activate() shows it, so a failure survives leaving the
    /// panel and coming back.
    std::string last_error_;
    /// A refusal the macro printed during the current run, empty when none.
    std::string run_refusal_;
    /// True between create() and on_ui_destroyed(): the row pools back a
    /// <repeat> that exists only while the widgets do.
    bool ui_alive_ = false;

    char status_buffer_[160] = "";
    char hint_buffer_[320] = "";
    helix::Subject status_{};
    helix::Subject hint_{};
    helix::Subject active_{};
    /// Drives the XML <repeat>: one row per tool, however many the printer
    /// has. Published LAST by refresh_rows(), after the pools below hold every
    /// row's values, so a rebuild binds to populated subjects (the macros
    /// panel's rule for its own list).
    helix::Subject tool_count_{};

    // Per-row subject pools (grow-only; reclaimed when the UI goes)
    helix::xml::IndexedSubjectPool row_x_{"tool_cal_x",
                                          helix::xml::IndexedSubjectPool::Type::String, 16};
    helix::xml::IndexedSubjectPool row_y_{"tool_cal_y",
                                          helix::xml::IndexedSubjectPool::Type::String, 16};
    helix::xml::IndexedSubjectPool row_z_{"tool_cal_z",
                                          helix::xml::IndexedSubjectPool::Type::String, 16};
    /// Each row's head as the screen names it (head_label_in_form(), Code).
    helix::xml::IndexedSubjectPool row_label_{"tool_cal_label",
                                              helix::xml::IndexedSubjectPool::Type::String, 32};
    /// 1 on the row whose head is mounted, the one a run is measuring.
    helix::xml::IndexedSubjectPool row_mounted_{"tool_cal_mounted",
                                                helix::xml::IndexedSubjectPool::Type::Int, 0};

    SubjectManager subjects_;
    /// Follows ToolState's tools_version so the values track the printer.
    ObserverGuard tools_observer_;
    ObserverGuard active_tool_observer_;
    helix::ui::SaveConfigWatch save_watch_;
    /// The wait for the busy->idle edge after the rpc ceiling expired under a
    /// macro that was still running (see on_run_rpc_error).
    bool idle_wait_active_ = false;
    OperationTimeoutGuard idle_wait_backstop_;
    ObserverGuard idle_wait_observer_;
};

/// Register the Advanced-panel row click callback ("on_tool_offset_row_clicked")
void init_tool_offset_row_handler();

/// Singleton accessor (lazily created, destroyed via StaticPanelRegistry)
// Defined out of line: the ESP32 build, which excludes this panel, supplies its own.
ToolOffsetCalibrationPanel& get_global_tool_offset_cal_panel();

/// Open the tool offset calibration panel over @p parent_screen.
void open_tool_offset_cal_panel(lv_obj_t* parent_screen);

/// The silence backstop of the printer-prompt run the screen is following, or
/// nullptr when it follows none. Test observability only: a test fires it with
/// lv_timer_ready() instead of waiting out kRunSilenceLimit. Main thread only.
lv_timer_t* prompt_run_backstop_for_test();

} // namespace helix::ui
