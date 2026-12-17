// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl/lvgl.h"

#include <cstdint>

namespace helix {
struct BufferHealth;
}

namespace helix::ui {

/// The presentations `clog_meter_mode` selects between. Populated by
/// AmsState::update_clog_meter_subjects(); 0 means no detection backend is
/// available and the meter hides itself.
enum class ClogMeterMode : int {
    None = 0,
    Encoder = 1,   ///< 0..100 clog percentage, gradient safe -> clogged
    Flowguard = 2, ///< -100..+100, tangle at one end and clog at the other
    Buffer = 3,    ///< 0..100 buffer fault proximity
    /// A Klipper filament_motion_sensor: a state, not a gauge. `value` is one
    /// of the kMotion*Value constants below (#1823).
    Motion = 4,
};

/// The three readings a filament motion sensor can give. Moving is an empty
/// fill, jammed a full one (always with the warning flag set), and disarmed
/// sits below the scale, so a linear renderer clamps it to empty too.
constexpr int kMotionMovingValue = 0;
constexpr int kMotionJammedValue = 100;
constexpr int kMotionDisarmedValue = -1;

/// A one-ended gauge's reading while its detector is not counting: below the
/// scale, so a linear renderer clamps it to empty and the status reads Off.
constexpr int kClogMeterOffValue = -1;

/// The kMotion*Value a filament motion sensor's reading lands on. Klipper reports
/// `filament_detected` false whenever the encoder has not seen movement, but that
/// is a jam only while a print runs: outside one there is nothing to move, and a
/// sensor some backends run as a presence switch reads empty with an empty head.
int motion_sensor_value(bool armed, bool filament_moving, bool print_running);

/// Whether a mode reports a state rather than a measurement, so it has no
/// danger band and no peak to draw.
bool clog_meter_is_state(int mode);

/// Whether a mode's reading runs out from a centre rather than up from nothing,
/// so its two ends mean opposite faults.
bool clog_meter_is_symmetrical(int mode);

/// Indicator colour as two design-token names plus a mix fraction, rather than
/// a resolved `lv_color_t`.
///
/// The rule is shared by the arc and the bar and is worth testing on its own,
/// but resolving a token needs a loaded theme. Naming the tokens keeps the
/// decision pure — the caller does `lv_color_mix(get(a), get(b), mix_a)`, which
/// is what LVGL's own argument order means: `mix_a` of 0 yields all `b`.
struct ClogMeterTint {
    const char* a;
    const char* b;
    uint8_t mix_a;
};

/// Which colour the indicator takes for a given mode/value/warning triple.
///
/// A warning is unconditional danger whatever the mode. Otherwise the linear
/// modes ramp primary -> warning -> danger across their 0..100 range, and
/// Flowguard stays primary: its extremes are already labelled at both ends of
/// the scale, so tinting the middle of a symmetrical range says nothing.
ClogMeterTint clog_meter_tint(int mode, int value, int warning);

/// Severity of the current reading, as `clog_meter_status` carries it to the
/// status glyph. Ordered, so a renderer can compare rather than switch.
enum class ClogMeterStatus : int {
    Off = -1,    ///< The detector is present but not armed: it would not catch a fault
    Ok = 0,      ///< Below the danger threshold, or nothing to report
    Warning = 1, ///< At or past the threshold, but the backend has not tripped
    Fault = 2,   ///< The backend is reporting a warning: clogged, tangled, faulted
};

/// Which severity a mode/value/warning/threshold quadruple lands on.
///
/// The backend's own warning flag is authoritative — it is the thing that
/// pauses a print — so it always reads as a fault. Below that, a reading that
/// has reached the danger threshold is a warning even though nothing has
/// tripped yet, which is the whole point of showing a threshold at all.
/// `value` is compared by magnitude so Flowguard's tangle side counts. A
/// one-ended reading below its scale (a disarmed motion sensor, an encoder
/// detector that is not counting) is Off.
ClogMeterStatus clog_meter_status(int mode, int value, int warning, int danger_pct);

/// Severity of an AFC buffer's fault countdown, the decision the clog meter
/// and the path canvas's buffer box both draw. Ok while fault detection is off
/// or the countdown is not tracking.
ClogMeterStatus buffer_fault_status(const BufferHealth& health);

/// What the one-line note under the clog meter says. Ordered by precedence.
enum class ClogNote : int {
    None = 0,          ///< Nothing to say: the line is hidden
    TripReason = 1,    ///< The detector tripped and gave a reason (shown verbatim)
    TangleBoosted = 2, ///< Tangle prevention is boosting the gate stepper
    TangleActive = 3,  ///< Tangle prevention is armed
};

/// A trip with a reason outranks tangle prevention, which outranks silence;
/// a trip with no reason falls through, since there is nothing to show for it.
ClogNote clog_meter_note(bool tripped, bool has_reason, bool tangle_active, bool tangle_boosted);

/// How far a buffer may sit from a rail and still be worked normally. A buffer away from
/// its center is normal operation, so where a reading sits only ever warns, and only once it
/// is at or near an end stop: a bias of kBufferEndStopPct either way (`|bias| * 100`), or a
/// compression-only pressure at kBufferEndStopPct or more, or at 100 - kBufferEndStopPct or
/// less with filament loaded. Danger comes from a fault the backend reports, never from where
/// the reading sits.
constexpr int kBufferEndStopPct = 90;

/// The buffer slider's dashed window around center, `|bias| * 100` either way: where the
/// thumb sits while the buffer is near its target. Drawn only; it judges nothing.
constexpr int kBufferTargetWindowPct = 30;

/// How far a compression-only reading may sit from its set point, in points
/// either way, and still read as on target.
constexpr int kPressureTargetDeadbandPct = 5;

/// Severity of a compression-only reading (0..100) by kBufferEndStopPct. @p loaded is
/// whether the lane has filament, which is what makes an empty gauge a problem.
ClogMeterStatus fill_pressure_status(int pct, bool loaded);

/// Where a compression-only reading sits against its set point.
enum class PressureTargetSide : int { At, Above, Below };
PressureTargetSide pressure_target_side(int pct, int target_pct);

/// Severity of a buffer reading, `bias * 100` (-100..+100), by kBufferEndStopPct.
ClogMeterStatus pressure_status(int pct);

/// pressure_status() of a buffer bias (-1..+1, clamped; NaN reads as 0).
ClogMeterStatus pressure_status_of_bias(float bias);

/// The design token a buffer reading of this severity is drawn in: neutral in normal
/// operation, warning at an end stop, danger on a reported fault.
const char* buffer_status_token(ClogMeterStatus s);

/// Which way a buffer bias (-1..+1) leans. Negative is tension (the extruder
/// pulling harder than the feeder pushes), positive is compression.
enum class BufferLean : int { Balanced, Tight, Loose };
BufferLean buffer_lean(float bias);

/// Whether the reading means "nothing to report" rather than "zero danger".
///
/// AFC reports a buffer distance it is not currently tracking as zero, and a
/// distance at or beyond the fault threshold collapses to zero as well
/// (`BufferHealth::danger_value()`). Neither is a measurement, so both
/// renderers stand a check icon in place of the reading instead of drawing an
/// empty scale. A motion sensor seeing filament move has nothing to report
/// either.
///
/// This is not the same as `ClogMeterMode::None`: mode 0 means there is no
/// detection hardware at all and the whole widget hides itself from XML.
bool clog_meter_is_safe(int mode, int value);

/// One coherent read of the five `clog_meter_*` subjects, plus everything the
/// renderers have to agree about.
///
/// The arc and the bar draw the same quantity in two shapes, and every time one
/// of them decided something for itself the two drifted: the arc treated an
/// untracked AFC buffer as "nothing to report" while the bar drew an empty
/// track, and each spelled "this mode is symmetrical" as its own `mode == 2`.
/// Anything both presentations must answer the same way belongs here.
struct ClogMeterSample {
    int mode = 0;
    int value = 0;
    int warning = 0;
    int danger_pct = 0;
    int peak_pct = 0;
    /// The symmetrical mode's worst reading toward its low end (FlowGuard's
    /// tangle), a magnitude; peak_pct is then the high end's. Unused otherwise.
    int peak_lo_pct = 0;

    [[nodiscard]] ClogMeterMode kind() const {
        return static_cast<ClogMeterMode>(mode);
    }

    /// Nothing to report, as opposed to a measured zero. Both renderers stand
    /// a check icon in for this.
    [[nodiscard]] bool is_safe() const {
        return clog_meter_is_safe(mode, value);
    }

    /// The reading runs out from a centre rather than up from nothing, so the
    /// two ends mean opposite faults. The arc encodes this as an LVGL
    /// symmetrical range and the bar as centre-out geometry; the *decision* is
    /// this one.
    [[nodiscard]] bool is_symmetrical() const {
        return clog_meter_is_symmetrical(mode);
    }

    [[nodiscard]] ClogMeterStatus status() const {
        return clog_meter_status(mode, value, warning, danger_pct);
    }
};

/// Width of the value marker and the peak tick, in px. Both are deliberately
/// thin: the fill carries the reading, and these two only say "here" and
/// "worst so far". clog_bar_geometry() keeps both inside the track by this
/// width, and clog_bar_body.xml authors the same figure.
constexpr int kClogBarTickW = 2;

/// Pixel geometry of the horizontal FlowGuard bar, in track-local coordinates.
///
/// Every field is an x/width pair inside a track `track_w` px wide. A zero
/// width means "draw nothing" — the caller hides that piece rather than
/// drawing a degenerate rectangle.
struct ClogBarGeometry {
    int fill_x = 0;
    int fill_w = 0;
    /// Leading edge of the fill, where the value marker sits.
    int marker_x = 0;
    int peak_x = 0;
    /// The low end's peak tick, in a symmetrical mode only.
    int peak_lo_x = 0;
    /// Danger shading. Symmetrical modes shade both ends, linear modes only
    /// the far one, in which case `lo_w` is 0.
    int danger_lo_x = 0;
    int danger_lo_w = 0;
    int danger_hi_x = 0;
    int danger_hi_w = 0;
};

/// Lay the bar out for one sample.
///
/// `value` is the raw `clog_meter_value` — signed for symmetrical modes, 0..100
/// otherwise. `danger_pct` is the magnitude at which the reading is
/// dangerous, and `peak_pct` the worst magnitude seen this print. In the
/// symmetrical mode each end keeps its own worst: `peak_pct` the high end's,
/// `peak_lo_pct` the low end's, both magnitudes.
ClogBarGeometry clog_bar_geometry(int mode, int value, int danger_pct, int peak_pct, int track_w,
                                  int peak_lo_pct = 0);

} // namespace helix::ui
