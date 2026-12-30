// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/subject.h"
#include "json_fwd.h"
#include "recent_peak.h"
#include "subject_managed_panel.h"

#include <lvgl.h>
#include <optional>

namespace helix {

/**
 * @brief Kinematic envelope from `toolhead.axis_minimum` / `axis_maximum` (mm)
 *
 * Has-bits distinguish "Klipper hasn't sent us this yet" from "Klipper said 0".
 * Only valid for the duration of a connection — reset on reconnect.
 */
struct AxisBounds {
    float x_min = 0.0f, x_max = 0.0f;
    float y_min = 0.0f, y_max = 0.0f;
    float z_min = 0.0f, z_max = 0.0f;
    bool has_x = false;
    bool has_y = false;
    bool has_z = false;
};

/// Resolution of the stored gcode_position subjects: centimillimetres,
/// truncated, so a reading sits up to this far below the real position.
inline constexpr double kPositionResolutionMm = 0.01;

/// Clamps stop this far inside the G-code envelope. Klipper adds the offset to
/// a target in doubles and range-checks the sum, so a target exactly at a
/// shifted edge can land a hair past the machine limit and be refused (Z
/// 274.94 + 0.06 on a Snapmaker U1); and a relative jog computed from a
/// truncated reading can overshoot by up to kPositionResolutionMm.
inline constexpr double kGcodeEdgeMarginMm = 2 * kPositionResolutionMm;

/// Shrink each axis's range by `margin` from both ends. Has-bits are untouched.
inline AxisBounds inset_bounds(const AxisBounds& b, double margin) {
    AxisBounds r = b;
    r.x_min = static_cast<float>(b.x_min + margin);
    r.x_max = static_cast<float>(b.x_max - margin);
    r.y_min = static_cast<float>(b.y_min + margin);
    r.y_max = static_cast<float>(b.y_max - margin);
    r.z_min = static_cast<float>(b.z_min + margin);
    r.z_max = static_cast<float>(b.z_max - margin);
    return r;
}

/// Shift machine-space bounds into G-code space. machine = gcode + homing_origin
/// (SET_GCODE_OFFSET, saved Z offset, toolchanger tool offsets), so the valid
/// G-code range per axis is [min - origin, max - origin]. Has-bits are untouched.
inline AxisBounds to_gcode_space(const AxisBounds& machine, double ox, double oy, double oz) {
    AxisBounds g = machine;
    g.x_min = static_cast<float>(machine.x_min - ox);
    g.x_max = static_cast<float>(machine.x_max - ox);
    g.y_min = static_cast<float>(machine.y_min - oy);
    g.y_max = static_cast<float>(machine.y_max - oy);
    g.z_min = static_cast<float>(machine.z_min - oz);
    g.z_max = static_cast<float>(machine.z_max - oz);
    return g;
}

/**
 * @brief Manages motion-related subjects for printer state
 *
 * One of PrinterState's domain sub-states.
 *
 * Position storage (all in centimillimeters, use from_centimm() for mm):
 * - position_x/y/z: toolhead.position - actual physical position (includes mesh compensation)
 * - gcode_position_x/y/z: gcode_move.position - commanded position (what user requested)
 *
 * Z-offset stored as microns.
 */
class PrinterMotionState {
  public:
    PrinterMotionState() = default;
    ~PrinterMotionState() = default;

    PrinterMotionState(const PrinterMotionState&) = delete;
    PrinterMotionState& operator=(const PrinterMotionState&) = delete;

    /**
     * @brief Initialize motion subjects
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
        axis_bounds_ = AxisBounds{};
        motion_y_max_.reset();
    }

    /**
     * @brief Update motion state from Moonraker status JSON
     * @param status JSON object containing "toolhead" and/or "gcode_move" keys
     */
    void update_from_status(const nlohmann::json& status);

    // Toolhead position accessors - actual physical position (centimillimeters)
    lv_subject_t* get_position_x_subject() {
        return &position_x_;
    }
    lv_subject_t* get_position_y_subject() {
        return &position_y_;
    }
    lv_subject_t* get_position_z_subject() {
        return &position_z_;
    }

    // Gcode position accessors - commanded position (centimillimeters)
    lv_subject_t* get_gcode_position_x_subject() {
        return &gcode_position_x_;
    }
    lv_subject_t* get_gcode_position_y_subject() {
        return &gcode_position_y_;
    }
    lv_subject_t* get_gcode_position_z_subject() {
        return &gcode_position_z_;
    }

    // Live position accessors - where the nozzle physically is mid-move
    // (centimillimeters, from motion_report.live_position: includes bed mesh
    // and z-offset, updates during moves)
    lv_subject_t* get_live_position_x_subject() {
        return &live_position_x_;
    }
    lv_subject_t* get_live_position_y_subject() {
        return &live_position_y_;
    }
    lv_subject_t* get_live_position_z_subject() {
        return &live_position_z_;
    }

    lv_subject_t* get_homed_axes_subject() {
        return &homed_axes_;
    }

    // Speed/flow factor accessors (percentage, 100 = 100%)
    lv_subject_t* get_speed_factor_subject() {
        return &speed_factor_;
    }
    lv_subject_t* get_flow_factor_subject() {
        return &flow_factor_;
    }

    // Actual speed/velocity accessors
    lv_subject_t* get_max_velocity_subject() {
        return &max_velocity_;
    }
    /// The acceleration limit in force (mm/s²), 0 until Klipper reports one. A slicer's
    /// M204 or SET_VELOCITY_LIMIT moves it; it is not a measured acceleration.
    lv_subject_t* get_max_accel_subject() {
        return &max_accel_;
    }
    lv_subject_t* get_live_extruder_velocity_subject() {
        return &live_extruder_velocity_;
    }
    lv_subject_t* get_live_velocity_subject() {
        return &live_velocity_;
    }

    /// The print's own recent top toolhead speed (mm/s), scaled to a 100% speed factor: what a
    /// speed change in mm/s is a share of. Only moves that extrude count, so travel does not.
    /// Empty when nothing has printed in the last minute.
    std::optional<double> recent_print_speed_at_100() {
        return print_speed_peak_.value(lv_tick_get());
    }
    /// The same for filament speed (mm/s of filament), scaled to a 100% flow factor.
    std::optional<double> recent_extrude_speed_at_100() {
        return extrude_speed_peak_.value(lv_tick_get());
    }

    /// Whether the printer has reported gcode_move.homing_origin since connecting:
    /// until it has, get_gcode_z_offset_subject() holds a default, not a reading.
    bool z_offset_reported() const {
        return z_offset_reported_;
    }

    /// gcode_move.homing_origin[2] in microns, set by each report the printer
    /// sends and by nothing else. get_gcode_z_offset_subject() also takes the
    /// value a baby-step expects before the printer confirms it; a run that
    /// must know what the printer actually holds observes this one.
    lv_subject_t* get_reported_z_offset_subject() {
        return &reported_z_offset_;
    }

    // Z-offset accessors (microns)
    lv_subject_t* get_gcode_z_offset_subject() {
        return &gcode_z_offset_;
    }
    lv_subject_t* get_pending_z_offset_delta_subject() {
        return &pending_z_offset_delta_;
    }
    lv_subject_t* get_persisted_z_offset_subject() {
        return &persisted_z_offset_;
    }
    lv_subject_t* get_persisted_z_offset_valid_subject() {
        return &persisted_z_offset_valid_;
    }

    // Pending Z-offset methods
    void add_pending_z_offset_delta(int delta_microns);
    int get_pending_z_offset_delta() const;
    bool has_pending_z_offset_adjustment() const;
    void clear_pending_z_offset_delta();

    /// Envelope (mm) that motion planned anywhere on the bed may use:
    /// toolhead.axis_minimum/axis_maximum, with Y capped at the print area on
    /// firmware that widens axis_maximum for a service zone past it
    /// (include/motion_envelope.h). has_x/y/z is false until the first
    /// subscription update arrives.
    [[nodiscard]] AxisBounds get_axis_bounds() const {
        AxisBounds b = axis_bounds_;
        if (motion_y_max_ && b.has_y && b.y_max > *motion_y_max_) {
            b.y_max = *motion_y_max_;
        }
        return b;
    }

    /// toolhead.axis_minimum/axis_maximum as Klipper reports them, service zone
    /// included. Only moves that deliberately enter the service zone (the
    /// filament chute calibration) may plan against these.
    [[nodiscard]] AxisBounds get_kinematic_axis_bounds() const {
        return axis_bounds_;
    }

    /// The envelope in G-code coordinates: the machine envelope shifted by
    /// minus gcode_move.homing_origin. Everything the motion panel compares
    /// against gcode_move.gcode_position (jog clamps, keypad limits, Z-button
    /// blocking) must use these, not the machine bounds.
    [[nodiscard]] AxisBounds get_gcode_axis_bounds() const {
        return to_gcode_space(get_axis_bounds(), homing_origin_x_, homing_origin_y_,
                              homing_origin_z_);
    }

  private:
    SubjectManager subjects_;
    bool subjects_initialized_ = false;

    // Toolhead position subjects (actual physical position)
    helix::Subject position_x_{};
    helix::Subject position_y_{};
    helix::Subject position_z_{};

    // Gcode position subjects (commanded position)
    helix::Subject gcode_position_x_{};
    helix::Subject gcode_position_y_{};
    helix::Subject gcode_position_z_{};

    // Live position subjects (physical position mid-move, motion_report)
    helix::Subject live_position_x_{};
    helix::Subject live_position_y_{};
    helix::Subject live_position_z_{};

    helix::Subject homed_axes_{};
    char homed_axes_buf_[8]{};

    // Speed/flow subjects
    helix::Subject speed_factor_{};
    helix::Subject flow_factor_{};

    // Actual speed/velocity subjects
    helix::Subject max_velocity_{};           // mm/s (from toolhead.max_velocity)
    helix::Subject max_accel_{};              // mm/s² (from toolhead.max_accel)
    helix::Subject live_extruder_velocity_{}; // centimm/s (from motion_report, ×100 for precision)
    helix::Subject live_velocity_{};          // mm/s, measured toolhead speed (from motion_report)
    RecentPeak print_speed_peak_;             // mm/s at a 100% speed factor
    RecentPeak extrude_speed_peak_;           // mm/s of filament at a 100% flow factor

    // Z-offset subjects
    helix::Subject gcode_z_offset_{};
    helix::Subject reported_z_offset_{};
    helix::Subject pending_z_offset_delta_{};
    // Firmware-persisted z-offset (ZMOD save_variables.gcode_offsets.z). Valid
    // flag is separate because 0 is a legitimate stored offset, so it cannot
    // double as "nothing stored".
    helix::Subject persisted_z_offset_{};
    helix::Subject persisted_z_offset_valid_{};

    // Kinematic envelope (not subjects — read on demand by jog clamping etc.)
    AxisBounds axis_bounds_{};
    /// Print-area Y limit from the firmware's service-zone guard, if it has one
    std::optional<float> motion_y_max_;

    // gcode_move.homing_origin per axis (mm): machine = gcode + origin
    double homing_origin_x_ = 0.0;
    double homing_origin_y_ = 0.0;
    double homing_origin_z_ = 0.0;
    bool z_offset_reported_ = false;
};

} // namespace helix
