// tests/test_helpers/zoffset_calibration_test_access.h
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_panel_calibration_zoffset.h"

// Friend-class shim for ZOffsetCalibrationPanel (declared as
// `friend class ZOffsetCalibrationTestAccess;` in the panel header). The
// calibration gcode sends are private and normally reached only through XML
// event callbacks on a fully created overlay; these accessors drive the two
// that need no widget tree or state-machine transition, so a test can assert
// on what actually went out over the wire.
class ZOffsetCalibrationTestAccess {
  public:
    /// Sends the strategy-dependent Z nudge (TESTZ, or G91/G1/G90 under
    /// FIRMWARE_MANAGED). Reads the strategy from the process-wide PrinterState.
    static void adjust_z(ZOffsetCalibrationPanel& panel, float delta) {
        panel.adjust_z(delta);
    }

    /// Arms the "we warmed the bed" latch so turn_off_bed() actually sends.
    static void mark_bed_warmed(ZOffsetCalibrationPanel& panel) {
        panel.heat_.own("heater_bed", 0);
    }

    static helix::CalibrationOwnedHeat& heat(ZOffsetCalibrationPanel& panel) {
        return panel.heat_;
    }

    /// The warm-up path a run takes with the warm-bed toggle on.
    static void begin_calibration(ZOffsetCalibrationPanel& panel) {
        panel.begin_calibration();
    }

    /// Sends M140 S0 when the latch above is armed.
    static void turn_off_bed(ZOffsetCalibrationPanel& panel) {
        panel.turn_off_bed_if_needed();
    }

    /// Seeds the accumulated jog distance so send_accept() has a value to
    /// persist, without driving the deferred G1-success bookkeeping.
    static void set_cumulative_delta(ZOffsetCalibrationPanel& panel, float delta) {
        panel.cumulative_z_delta_ = delta;
    }

    /// Fires the accept button's send path. Transitions the panel to SAVING and
    /// back via the mock's synchronous script handler; safe on a bare panel
    /// (widget pointers are null-guarded).
    static void send_accept(ZOffsetCalibrationPanel& panel) {
        panel.send_accept();
    }

    /// The abort button's send path.
    static void send_abort(ZOffsetCalibrationPanel& panel) {
        panel.send_abort();
    }

    /// The API the panel sends through; null until something opens it.
    static helix::IMoonrakerAPI* api(ZOffsetCalibrationPanel& panel) {
        return panel.api_;
    }

    /// The Start button's path: the reference-tool check, then warm-up or probing.
    static void start_calibration(ZOffsetCalibrationPanel& panel) {
        panel.start_calibration();
    }

    /// Sends the strategy's start sequence (approach move plus calibrate
    /// command), skipping the warm-bed wait.
    static void begin_probe_sequence(ZOffsetCalibrationPanel& panel) {
        panel.begin_probe_sequence();
    }

    /// Drops the panel straight into a phase. Assigns the member rather than
    /// calling set_state(), which also pushes subjects and touches widgets a
    /// bare panel does not have.
    static void force_state(ZOffsetCalibrationPanel& panel, ZOffsetCalibrationPanel::State state) {
        panel.state_ = state;
    }

    /// Whether a state's timeout (warming, probing, saving) is armed.
    static bool timeout_armed(const ZOffsetCalibrationPanel& panel) {
        return panel.operation_guard_.pending_timer() != nullptr;
    }

    /// The result page's three choices.
    static void result_save(ZOffsetCalibrationPanel& panel) {
        panel.handle_result_save();
    }
    static void result_keep(ZOffsetCalibrationPanel& panel) {
        panel.handle_result_keep();
    }
    static void result_discard(ZOffsetCalibrationPanel& panel) {
        panel.handle_result_discard();
    }

    /// What the Z adjuster's step chips and Raise / Lower pair call.
    static void pick_step(ZOffsetCalibrationPanel& panel, int index) {
        panel.handle_step_pick(index);
    }
    static void nudge(ZOffsetCalibrationPanel& panel, int direction) {
        panel.handle_nudge(direction);
    }
};
