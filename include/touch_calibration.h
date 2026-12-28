// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#pragma once

#include "board_identity.h"
#include "core/text_io.h"
#include "env_knobs.h"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helix {

/**
 * @brief Check if detailed touch calibration debug logging is enabled
 *
 * When HELIX_DEBUG_TOUCH=1 is set, forces detailed calibration logging
 * at WARN level so it appears regardless of the configured log level.
 * Useful for diagnosing resistive touchscreen calibration issues.
 */
inline bool is_touch_debug_enabled() {
    static const bool enabled = env_flag("HELIX_DEBUG_TOUCH");
    return enabled;
}

/**
 * @brief Parsed ABS capabilities from sysfs capabilities/abs hex string
 *
 * Distinguishes between single-touch (ABS_X/ABS_Y, bits 0-1) and multitouch
 * (ABS_MT_POSITION_X/ABS_MT_POSITION_Y, bits 53-54) capabilities.
 * Some touchscreens (e.g., Goodix gt9xxnew_ts) only report MT axes without
 * legacy single-touch axes.
 */
struct AbsCapabilities {
    bool has_single_touch = false; ///< ABS_X (bit 0) + ABS_Y (bit 1)
    bool has_multitouch = false;   ///< ABS_MT_POSITION_X (bit 53) + ABS_MT_POSITION_Y (bit 54)
};

/**
 * @brief Parse the sysfs ABS capabilities hex string
 *
 * Reads /sys/class/input/eventN/device/capabilities/abs format:
 * space-separated hex words, rightmost = lowest bits, leftmost = highest bits.
 *
 * The kernel prints words using `%lx`, which is 32-bit on armhf (AD5M) and
 * 64-bit on aarch64 (Pi).  Rather than relying on sizeof(unsigned long) at
 * compile time, the parser infers the word width from the longest hex token
 * in the input so it correctly handles sysfs strings from any platform.
 *
 * @param caps_hex Raw hex string from sysfs (e.g., "265000000000000",
 *                 "600003", "600000 3", "0")
 * @return Parsed capabilities indicating single-touch and/or multitouch support
 */
inline AbsCapabilities parse_abs_capabilities(const std::string& caps_hex) {
    AbsCapabilities result;

    if (caps_hex.empty()) {
        return result;
    }

    // Split on spaces into tokens and parse hex values
    std::vector<unsigned long long> words;
    for (std::string_view token : helix::text_io::split_ws(caps_hex)) {
        auto word = helix::text_io::parse_int<unsigned long long>(token, 16);
        if (!word) {
            return result;
        }
        words.push_back(*word);
    }

    if (words.empty()) {
        return result;
    }

    // Determine bits-per-word from the values themselves.
    // The kernel prints with %lx: 32-bit words on armhf, 64-bit on aarch64.
    // If any value exceeds what fits in 32 bits, it must be a 64-bit word.
    bool is_64bit = false;
    for (auto v : words) {
        if (v > 0xFFFFFFFFULL) {
            is_64bit = true;
            break;
        }
    }
    int bits_per_word = is_64bit ? 64 : 32;

    // Words are in order: highest bits first, lowest bits last.
    // Reverse so index 0 = lowest bits, matching ABS code numbering.
    std::reverse(words.begin(), words.end());

    // Test a specific ABS bit across the word array.
    auto test_bit = [&](int bit) -> bool {
        int word_idx = bit / bits_per_word;
        int bit_pos = bit % bits_per_word;
        return word_idx < static_cast<int>(words.size()) &&
               (words[word_idx] & (1ULL << bit_pos)) != 0;
    };

    // ABS_X=0, ABS_Y=1
    result.has_single_touch = test_bit(0) && test_bit(1);

    // ABS_MT_POSITION_X=0x35(53), ABS_MT_POSITION_Y=0x36(54)
    result.has_multitouch = test_bit(53) && test_bit(54);

    return result;
}

/**
 * @brief Test the sysfs input properties bitmap for INPUT_PROP_DIRECT
 *
 * Reads /sys/class/input/eventN/device/properties, whose format matches the ABS
 * capabilities file: space-separated hex words, rightmost = lowest bits.  The
 * property codes in linux/input-event-codes.h are BIT NUMBERS, not masks, so
 * INPUT_PROP_DIRECT (0x01) is bit 1 and its mask is 0x2.  Bit 0 is
 * INPUT_PROP_POINTER, which marks the opposite kind of device: a touchpad or
 * pointing stick that moves a cursor rather than being touched directly.
 *
 * A touchscreen therefore reports "2", not "1".
 *
 * @param props_hex Raw hex string from sysfs (e.g. "2", "0", "" when unreadable)
 * @return true when the device is marked as direct input
 */
inline bool parse_input_prop_direct(const std::string& props_hex) {
    if (props_hex.empty()) {
        return false;
    }

    // Lowest bits live in the rightmost word, and INPUT_PROP_DIRECT is bit 1,
    // so only that word can carry it.
    size_t last_space = props_hex.rfind(' ');
    std::string low_word =
        (last_space != std::string::npos) ? props_hex.substr(last_space + 1) : props_hex;

    const auto props = helix::text_io::parse_leading<unsigned long long>(low_word, 16);
    return props && (*props & (1ULL << 1)) != 0;
}

struct Point {
    int x = 0;
    int y = 0;
};

struct TouchCalibration {
    bool valid = false;
    float a = 1.0f, b = 0.0f, c = 0.0f; // screen_x = a*x + b*y + c
    float d = 0.0f, e = 1.0f, f = 0.0f; // screen_y = d*x + e*y + f

    /// Set when detect_axis_transposition() finds the panel mounted a quarter turn
    /// from the display. A record of the finding and nothing more: an affine through
    /// three points is exact, so the matrix above already reproduces the targets
    /// through its cross terms. Nothing acts on it; the touch-debug log is its only
    /// reader.
    bool axes_swapped = false;

    /// Display rotation in effect when this calibration was solved, in degrees.
    ///
    /// The wizard solves against targets in LOGICAL (post-rotation) space, so the
    /// matrix only means anything relative to a rotation. Storing it lets the
    /// runtime place the matrix in the pre-rotation space it executes in.
    int capture_rotation = 0;

    /// Render scale in effect when this calibration was solved (render_scale.h).
    ///
    /// The matrix maps lv_evdev's output, which lands in the display LVGL lays out
    /// on: the panel divided by the render scale. Its offsets c and f are in those
    /// pixels, so a calibration solved at one scale is moved to another by
    /// calibration_at_scale() before it is applied. 1 for every record written
    /// before the scale existed, which ran at the native size.
    float capture_scale = 1.0f;
};

/**
 * @brief @p cal moved to a display at render scale @p scale
 *
 * A uniform scale leaves a, b, d and e alone and multiplies the offsets by
 * capture_scale / scale. A calibration already at @p scale, an invalid one, or a
 * non-positive scale comes back unchanged.
 */
TouchCalibration calibration_at_scale(const TouchCalibration& cal, float scale);

/**
 * @brief The measured factory touch fit for @p board, or nullopt when its panel has not
 *        been characterised
 */
std::optional<TouchCalibration> factory_touch_fit(board::Board board);

/**
 * @brief Factory touch calibration for this build's platform, if one is known
 *
 * A printer-embedded package ships for exactly one panel, so the three-point tap
 * routine re-derives a constant every buyer of that model would produce. Where we
 * have measured the panel, ship the result and let first run proceed straight past
 * calibration; a unit that drifts is still handled, because Settings offers manual
 * recalibration and a stored user calibration always wins over this default.
 *
 * Returns a TouchCalibration with valid=false when the platform has no measured
 * default, which is the correct answer for desktop builds and for any printer whose
 * panel nobody has characterised yet.
 *
 * @return Platform default, or {valid=false} if none is known
 */
TouchCalibration platform_default_calibration();

/**
 * @brief Compute affine calibration coefficients from 3 point pairs
 *
 * Uses the Maxim Integrated AN5296 algorithm (determinant-based).
 * Screen points are where targets appear on display.
 * Touch points are raw coordinates from touch controller.
 *
 * @param screen_points 3 screen coordinate targets
 * @param touch_points 3 corresponding raw touch coordinates
 * @param out Output calibration coefficients
 * @return true if successful, false if points are degenerate (collinear)
 */
bool compute_calibration(const Point screen_points[3], const Point touch_points[3],
                         TouchCalibration& out);

/**
 * @brief Transform raw touch point to screen coordinates
 *
 * @param cal Calibration coefficients (must be valid)
 * @param raw Raw touch point from controller
 * @param max_x Optional maximum X value for clamping (0 = no clamp)
 * @param max_y Optional maximum Y value for clamping (0 = no clamp)
 * @return Transformed screen coordinates (or raw if cal.valid is false)
 */
Point transform_point(const TouchCalibration& cal, Point raw, int max_x = 0, int max_y = 0);

/**
 * @brief Logical (post-rotation) extent of a panel at a given rotation
 *
 * At 90 and 270 the logical width is the panel's height and vice versa.
 */
inline void logical_extent(int degrees, int panel_w, int panel_h, int& out_w, int& out_h) {
    const int deg = ((degrees % 360) + 360) % 360;
    if (deg == 90 || deg == 270) {
        out_w = panel_h;
        out_h = panel_w;
    } else {
        out_w = panel_w;
        out_h = panel_h;
    }
}

/**
 * @brief Rotate a panel-space point into logical space
 *
 * Mirrors lv_display_rotate_point() exactly, including its -1 terms, so a point put
 * through this lands where LVGL will put the same point. `panel_w`/`panel_h` are the
 * display's unrotated dimensions (LVGL's `hor_res`/`ver_res` fields, not the
 * accessors, which already swap).
 */
inline Point rotate_panel_to_logical(Point p, int degrees, int panel_w, int panel_h) {
    switch (((degrees % 360) + 360) % 360) {
    case 90:
        return Point{panel_h - p.y - 1, p.x};
    case 180:
        return Point{panel_w - p.x - 1, panel_h - p.y - 1};
    case 270:
        return Point{p.y, panel_w - p.x - 1};
    default:
        return p;
    }
}

/**
 * @brief Inverse of rotate_panel_to_logical()
 *
 * Round-trips exactly: a point through one and then the other is unchanged.
 */
inline Point rotate_logical_to_panel(Point p, int degrees, int panel_w, int panel_h) {
    switch (((degrees % 360) + 360) % 360) {
    case 90:
        return Point{p.y, panel_h - p.x - 1};
    case 180:
        return Point{panel_w - p.x - 1, panel_h - p.y - 1};
    case 270:
        return Point{panel_w - p.y - 1, p.x};
    default:
        return p;
    }
}

/**
 * @brief Place a logical-space affine on a panel-space point
 *
 * The touch pipeline applies the affine BEFORE LVGL rotates: the read callback
 * receives panel-space coordinates, and lv_display_rotate_point() runs afterwards.
 * The wizard, though, solves the affine against targets in logical space. Feeding a
 * panel coordinate straight to that matrix evaluates it in the wrong basis, which on
 * a 90 or 270 display shows up as touches offset by a quarter turn.
 *
 * This moves the point into the space the matrix was solved in, applies it there,
 * and moves the result back, yielding the panel-space correction the matrix always
 * meant. The rotation in effect NOW does not appear: LVGL applies it downstream to
 * whatever this returns, so a calibration keeps correcting the same physical
 * misalignment after the display is rotated instead of being silently voided.
 *
 * @param cal Calibration solved in logical space
 * @param panel_point Point as the read callback receives it, pre-rotation
 * @param capture_rotation Degrees of rotation when `cal` was solved
 * @param panel_w Unrotated display width
 * @param panel_h Unrotated display height
 * @return Panel-space point, for LVGL's rotation to carry to logical space
 */
inline Point apply_calibration_in_panel_space(const TouchCalibration& cal, Point panel_point,
                                              int capture_rotation, int panel_w, int panel_h) {
    if (!cal.valid) {
        return panel_point;
    }

    const Point logical_in =
        rotate_panel_to_logical(panel_point, capture_rotation, panel_w, panel_h);

    int logical_w = 0;
    int logical_h = 0;
    logical_extent(capture_rotation, panel_w, panel_h, logical_w, logical_h);

    const Point logical_out = transform_point(cal, logical_in, logical_w > 0 ? logical_w - 1 : 0,
                                              logical_h > 0 ? logical_h - 1 : 0);

    return rotate_logical_to_panel(logical_out, capture_rotation, panel_w, panel_h);
}

/**
 * @brief Inverse affine transform: screen coordinates back to raw touch coords
 *
 * Given a point in logical screen space and the calibration that produced it,
 * recovers the raw touch coordinate. Used during VERIFY to show ripples under
 * the NEW calibration while the OLD calibration drives normal button dispatch.
 *
 * @param cal Calibration coefficients (must be valid)
 * @param screen Screen-space point
 * @param[out] out_raw Recovered raw touch coordinate
 * @return true if cal is valid and non-degenerate; false otherwise
 */
bool invert_transform_point(const TouchCalibration& cal, Point screen, Point& out_raw);

/**
 * @brief Check that a calibration is marked valid and its coefficients are finite
 *
 * No magnitude bound: legitimate hardware needs scale and offset terms in the
 * thousands to map a compressed ABS sub-range across the panel. The geometry
 * is checked by validate_calibration_result() when a calibration is computed.
 *
 * @param cal Calibration to validate
 * @return true if cal is marked valid and every coefficient is finite
 */
bool is_calibration_valid(const TouchCalibration& cal);

/**
 * @brief Validate a computed calibration against the points it was computed from
 *
 * Rejects a calibration that is not marked valid, one whose three touch points
 * span fewer than 5 raw units on either axis (the affine would be exact but
 * wildly noise-sensitive), and one whose back-transform residuals are further
 * from the expected screen positions than max_residual. Also checks that the
 * center of the touch range maps to somewhere on-screen.
 *
 * @param cal Computed calibration to validate
 * @param screen_points 3 expected screen positions
 * @param touch_points 3 raw touch positions used to compute cal
 * @param screen_width Display width in pixels
 * @param screen_height Display height in pixels
 * @param max_residual Maximum allowed back-transform error in pixels (default: 10)
 * @return true if calibration passes validation
 */
bool validate_calibration_result(const TouchCalibration& cal, const Point screen_points[3],
                                 const Point touch_points[3], int screen_width, int screen_height,
                                 float max_residual = 10.0f);

/**
 * @brief Report whether a panel's touch axes are transposed against the display
 *
 * Checks whether the off-diagonal (cross-coupling) terms dominate the diagonal
 * (scaling) terms, then confirms it by re-solving against transposed taps and
 * requiring the cross-coupling to fall. A panel mounted a quarter turn from its
 * display reports X where Y is expected, and this is what recognises that.
 *
 * **It records the finding, it does not change the mapping.** An affine through
 * three points is exact, so `compute_calibration()` already reproduces the targets
 * from transposed taps through its cross terms; there is nothing left to correct.
 * Re-solving against transposed input would produce a matrix that only works on
 * transposed input, and the read callback has no swap to apply on the way in.
 *
 * The evdev-stage swap, which IS applied, is a separate mechanism: it comes from
 * compute_range_fit()'s own `swap_axes` and reaches the driver through
 * lv_evdev_set_swap_axes().
 *
 * @param[in,out] cal Calibration to inspect; only `axes_swapped` is written
 * @param[in] screen_points 3 screen coordinate targets
 * @param[in] touch_points 3 captured touch coordinates
 * @return true when the panel's axes are transposed
 */
bool detect_axis_transposition(TouchCalibration& cal, const Point screen_points[3],
                               const Point touch_points[3]);

/**
 * @brief Evdev-stage range fit recovered from a three-point calibration
 *
 * The touch pipeline has two stages before LVGL sees a coordinate: lv_evdev's
 * linear map (axis swap, then scale from the driver-declared ABS range onto the
 * display, then clamp), and our affine matrix on top of the result. The evdev
 * stage clamps, so it is lossy: when the driver declares a range the panel does
 * not actually emit, coordinates arrive already compressed and already flattened
 * at the edges, and no affine on top can undo that
 * (prestonbrown/helixscreen#1259, #1276).
 *
 * compute_range_fit() solves the first stage instead of fighting it. The result
 * is the ABS range and swap flag lv_evdev should have been configured with, plus
 * whatever rotation or shear an axis-aligned range cannot express, expressed as
 * a residual affine that still runs in the existing second stage.
 *
 * min > max on an axis is meaningful, not an error: lv_evdev's scale has a
 * negative denominator there, which inverts the axis. Panels wired upside down
 * calibrate to exactly that.
 */
struct TouchRangeFit {
    bool valid = false;     ///< false: no usable decomposition, keep today's behaviour
    bool swap_axes = false; ///< screen X is driven by the raw Y axis and vice versa
    int min_x = 0;          ///< raw value that maps to display x = 0
    int max_x = 0;          ///< raw value that maps to display x = width - 1
    int min_y = 0;          ///< raw value that maps to display y = 0
    int max_y = 0;          ///< raw value that maps to display y = height - 1
    /// Worst target error the axis-aligned map alone leaves, in pixels. Also the
    /// worst reach lost at an edge: lv_evdev clamps before the residual affine
    /// runs, so a point the shear would push past an edge is clamped first and
    /// sheared back. A fit that leaves too much of the screen on the table is
    /// declined outright (valid=false) rather than composed.
    float residual_px = 0.0f;

    /// The rotation/shear the axis-aligned decomposition cannot carry, in screen
    /// space, to run in the existing affine stage on top of the evdev map.
    /// valid == false when the decomposition already lands sub-pixel, which is the
    /// normal outcome on a panel whose axes are square to the display.
    TouchCalibration residual{};
};

/**
 * @brief Solve a three-point calibration for the evdev ABS range and axis swap
 *
 * Fits the raw -> screen affine, decides whether the axes are transposed from
 * which coefficient dominates each row, then decomposes each axis into the
 * (min, max) pair that reproduces its scale and offset through lv_evdev's linear
 * map onto a `screen_w` x `screen_h` display. What the axis-aligned map cannot
 * carry comes back as `residual`.
 *
 * @param screen 3 on-screen target positions
 * @param raw 3 corresponding PRE-SWAP, PRE-SCALE digitizer readings
 *            (lv_evdev_get_last_raw), not post-evdev coordinates
 * @param screen_w Display width in pixels
 * @param screen_h Display height in pixels
 * @return the fit; `.valid == false` when the points are degenerate or the
 *         implied range is not physically plausible, in which case the caller
 *         must fall back to the affine-only path
 */
TouchRangeFit compute_range_fit(const Point screen[3], const Point raw[3], int screen_w,
                                int screen_h);

/**
 * @brief The evdev ABS range and axis swap persisted by a three-point calibration
 *
 * Absent or invalid means "use whatever range the kernel declared", so an
 * uncalibrated device is unaffected.
 *
 * Lives here rather than in touch_calibration_wrapper.h (which owns the Config
 * load/save for it) so consumers that only need the shape - the debug bundle -
 * do not have to pull in LVGL.
 */
struct TouchRangeSettings {
    bool valid = false;
    bool swap_axes = false;
    int min_x = 0;
    int max_x = 0;
    int min_y = 0;
    int max_y = 0;
    /// Display rotation the range was solved at; -1 when the record does not say.
    int capture_rotation = -1;
};

/**
 * @brief Which stage supplied the ABS range lv_evdev is actually scaling against
 *
 * The display backends resolve this loudest-first, and the answer changes what a
 * disagreement between the declaration and the digitizer means: a Declared range
 * that the panel overshoots is a lying driver, while a Stored one is the
 * display's edges in digitizer units, and a panel whose overlay extends past the
 * visible area overshoots it in normal use.
 */
enum class TouchRangeSource {
    None = 0,    ///< no evdev range stage at all (libinput pointer, SDL, no touch)
    Declared,    ///< the kernel's EVIOCGABS answer, or the MT-axis fallback
    Stored,      ///< the range a three-point calibration solved and persisted
    Environment, ///< HELIX_TOUCH_MIN_X / MAX_X / MIN_Y / MAX_Y
    /// The display's own dimensions, programmed because the declared range is the
    /// display transposed (has_transposed_abs_range). A guess that the
    /// declaration lies; transposed_range_guess_disproved() tests it per sample.
    DisplaySize,
};

/// Stable lowercase name for a range source, for logs and the debug bundle.
const char* touch_range_source_name(TouchRangeSource source);

/// The range a device runs with no stored one: the declared one, or the display's
/// size when the declaration is transposed (@p display_size). Invalid when the
/// declared range is unknown or has no span.
TouchRangeSettings uncalibrated_touch_range(bool got_range, int min_x, int max_x, int min_y,
                                            int max_y, bool swap_axes, bool display_size,
                                            int screen_w, int screen_h);

/// Whether readings inside @p uncalibrated reach at least 1/8 of each screen
/// axis through @p stored. Below that the axis is in effect clamped to one edge
/// and no control can be tapped, so the stored range is not one this device
/// could have calibrated. True when @p uncalibrated is unknown.
bool stored_touch_range_usable(const TouchRangeSettings& stored,
                               const TouchRangeSettings& uncalibrated);

/// Which ABS range an evdev touch device runs, loudest first: an environment
/// override, then a usable stored calibration range, then the declared one.
///
/// lv_evdev scales into the display's native resolution and the rotation runs
/// after it, so a range solved on an unrotated display is native digitizer space
/// and holds at any rotation. One solved on a rotated display folds the rotation
/// into (min,max,swap) and would double-apply it, so a range whose capture
/// rotation is unknown is programmed only while the display is unrotated
/// (prestonbrown/helixscreen#1394). Both the programming and the recorded
/// pipeline go through this, so what the diagnostics (and a calibration
/// session's range snapshot) report is the range actually live.
///
/// @param applied_rotation Rotation the display is at now, from display_rotation_degrees()
TouchRangeSource resolve_touch_range_source(bool env_range_override,
                                            const TouchRangeSettings& stored, int applied_rotation,
                                            const TouchRangeSettings& uncalibrated = {});

/**
 * @brief The touch pipeline exactly as the display backend programmed it
 *
 * Recorded once at backend startup, where every one of these facts is already in
 * hand. Without it a bundle can show what the digitizer emitted but not what the
 * pipeline believed, and the whole point is the disagreement between the two
 * (prestonbrown/helixscreen#1259, #1276).
 */
struct TouchPipelineInfo {
    bool known = false;      ///< false = no backend recorded anything
    std::string device_name; ///< sysfs device name, e.g. "tlsc6x_touch"
    std::string device_path; ///< e.g. "/dev/input/event2"
    std::string driver;      ///< "evdev" or "libinput"

    bool declared_valid = false;       ///< the EVIOCGABS query succeeded
    bool declared_mt_fallback = false; ///< the range came from the MT axes, not ABS_X/ABS_Y
    int declared_min_x = 0;
    int declared_max_x = 0;
    int declared_min_y = 0;
    int declared_max_y = 0;

    TouchRangeSource source = TouchRangeSource::None;
    bool configured_valid = false; ///< false = the effective range is not knowable here
    bool swap_axes = false;        ///< lv_evdev swaps BEFORE it scales
    int min_x = 0;
    int max_x = 0;
    int min_y = 0;
    int max_y = 0;

    /// What /input/touch_range/ held when the backend resolved the range above.
    /// Captured here rather than re-read on demand because a debug bundle is
    /// assembled on a worker thread and Config has no synchronisation of its own.
    TouchRangeSettings stored;

    /// uncalibrated_touch_range() for this device
    TouchRangeSettings uncalibrated;
};

/**
 * @brief Extremes of the PRE-SWAP, PRE-SCALE digitizer reading seen this run
 *
 * `distinct_samples` counts readings that CHANGED, not read-callback calls:
 * lv_evdev_get_last_raw() keeps serving the last reading until a new event
 * arrives and the callback runs at the indev poll rate, so counting calls would
 * report hundreds of samples for a single tap. The count is shipped because
 * "observed 13..470 against a declared 0..272" means something very different
 * after three readings than after three hundred.
 */
struct TouchObservedExtremes {
    unsigned long distinct_samples = 0;
    int min_x = 0;
    int max_x = 0;
    int min_y = 0;
    int max_y = 0;

    /// Fold one raw reading in. The first one seeds both bounds on both axes -
    /// a zero-initialised min would otherwise make every real reading look
    /// in-range from below.
    void observe(int x, int y);
};

/// Which configured axes an observed reading fell outside of.
struct TouchRangeViolation {
    bool x = false;
    bool y = false;
    bool any() const {
        return x || y;
    }
};

/**
 * @brief Re-express raw extremes in the axes lv_evdev scales them against
 *
 * lv_evdev's _evdev_read() swaps first and scales second, so on a swapped panel
 * the configured X range is applied to the RAW Y reading. Every comparison
 * against a configured range has to go through this or it answers about the
 * wrong axis.
 */
TouchObservedExtremes touch_observed_in_configured_axes(const TouchObservedExtremes& raw,
                                                        bool swap_axes);

/**
 * @brief Which axes the digitizer has proven the configured range wrong on
 *
 * Unambiguous by construction: a reading outside [min,max] cannot be produced by
 * a panel the declaration describes, so ONE sample settles it. No threshold and
 * no minimum sample count, unlike the compressed-span signal (see
 * touch_axis_span_ratio), which a user who simply never touched the edges
 * reproduces on perfectly healthy hardware.
 *
 * min > max is legal and inverts the axis (lv_evdev's scale just gets a negative
 * denominator), so the pair is ordered before comparison. A zero-span configured
 * range is not a range - lv_evdev skips the scale but still clamps, collapsing
 * the panel onto one pixel - so nothing can be said to fall outside it.
 *
 * Under a DisplaySize range a reading escapes only when it is outside both the
 * programmed and the declared range: either one may be the panel's truth. A
 * Stored range is judged the same way: it maps the display's edges, so a reading
 * between it and the declared range is a touch past the visible area (lv_evdev
 * clamps it to the edge), not proof the range is wrong. Without a declared range
 * the configured one alone decides.
 *
 * @param slack Fraction of each range's span a reading may pass its ends by and still
 *              count as inside. 0 reports any escape; a caller raising an alarm passes
 *              kAbsRangeTolerance, since healthy panels overshoot by a few units.
 */
TouchRangeViolation touch_range_violation(const TouchObservedExtremes& observed,
                                          const TouchPipelineInfo& configured, float slack = 0.0f);

/**
 * @brief Whether raw readings prove a DisplaySize range guessed wrong
 *
 * The transposed-range guess assumes the digitizer emits in framebuffer
 * orientation despite declaring the display transposed (the FlashForge Creator 5
 * Pro Goodix, #1450). A panel that really emits what it declares (Waveshare 2.8in
 * DSI: ABS 640x480 on a 480x640 framebuffer) reaches past the display dimension
 * on the axis whose declared maximum exceeds it, and stays within that declared
 * maximum. A lying declaration never reaches past the display on any axis.
 *
 * True when, on some configured axis, the observed maximum exceeds the
 * programmed maximum by more than kAbsRangeTolerance and does not exceed the
 * declared maximum by more than it. A reading past the declared maximum fits
 * neither reading of the panel, and is left to touch_range_violation().
 * Always false unless `pipeline.source` is DisplaySize.
 */
bool transposed_range_guess_disproved(const TouchObservedExtremes& observed,
                                      const TouchPipelineInfo& pipeline);

/**
 * @brief Observed span as a fraction of the configured span, for reporting only
 *
 * Deliberately NOT a predicate. A small ratio is exactly what a user who tapped
 * four times near the middle of the panel produces, and there is no threshold
 * that separates that from a digitizer that over-reports its range. The number
 * goes in the bundle; a human reads it next to the sample count.
 *
 * Returns 0.0 when the configured span is degenerate.
 */
double touch_axis_span_ratio(int observed_min, int observed_max, int configured_min,
                             int configured_max);

/**
 * @brief Latch the #943 span check's captured/target ratio for the debug bundle
 *
 * The calibration panel logs this at WARN once per completed calibration, and is
 * then destroyed. A bundle is uploaded much later, so the number has to survive
 * somewhere. Recorded here rather than with the calibration wrapper so the panel
 * does not have to link it.
 *
 * Thread-safe: the panel writes on the LVGL main thread, the bundle reads on a
 * collect worker.
 */
void record_touch_span_check(double ratio_x, double ratio_y);

/// Read the latched span check. Returns false, leaving the outputs untouched,
/// when no calibration has completed this session - which must stay
/// distinguishable from a ratio of 0.0, since that reads as a total collapse of
/// the touch span.
bool get_touch_span_check(double& ratio_x, double& ratio_y);

/// Forget the latched span check. Called when a calibration wrapper is installed:
/// that is a fresh device session, and a ratio from the previous one describes a
/// calibration that is no longer in effect.
void clear_touch_span_check();

/**
 * @brief Everything a debug bundle needs to diagnose a lying digitizer
 *
 * Snapshotted from the live calibration context by
 * helix::get_touch_range_diagnostics().
 */
struct TouchRangeDiagnostics {
    bool available = false;
    /// Why not, when available is false: "no-touch-backend" (nothing installed a
    /// calibration wrapper, i.e. desktop/SDL) or "no-raw-source" (a pointer with
    /// no evdev stage behind it, i.e. libinput).
    std::string unavailable_reason;

    TouchPipelineInfo pipeline;
    TouchObservedExtremes observed;
    bool affine_valid = false; ///< an affine calibration is active on top

    /// The #943 span check's captured/target ratio, latched if a calibration
    /// completed this session. Absent rather than zero when none did - a zero
    /// would read as a catastrophic compression.
    bool span_check_seen = false;
    double span_check_x = 0.0;
    double span_check_y = 0.0;
};

/**
 * @brief Check if a sysfs phys path indicates a USB-connected input device
 *
 * USB HID touchscreens (HDMI displays like BTT 5") report mapped coordinates
 * natively and do not need affine calibration. Only resistive/platform
 * touchscreens (sun4i_ts on AD5M, etc.) need the calibration wizard.
 *
 * USB devices have physical paths like "usb-0000:01:00.0-1.3/input0".
 * Platform devices have empty phys or paths like "sun4i_ts" without "usb".
 *
 * @param phys The sysfs phys string from /sys/class/input/eventN/device/phys
 * @return true if the device is USB-connected
 */
inline bool is_usb_input_phys(const std::string& phys) {
    return phys.find("usb") != std::string::npos;
}

/**
 * @brief Check if any pattern from a null-terminated array matches a device name
 *
 * Performs case-insensitive substring matching against the given patterns.
 *
 * @param name The device name to check
 * @param patterns Null-terminated array of lowercase pattern strings
 * @return true if any pattern matches
 */
inline bool matches_any_pattern(const std::string& name, const char* const patterns[]) {
    std::string lower_name = name;
    for (auto& c : lower_name) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }

    for (int i = 0; patterns[i] != nullptr; ++i) {
        if (lower_name.find(patterns[i]) != std::string::npos) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Check if a device name matches known touchscreen patterns
 *
 * Used during touch device auto-detection to prefer known touchscreen
 * controllers. Performs case-insensitive substring matching against a list
 * of known touchscreen name patterns.
 *
 * @param name The device name from /sys/class/input/eventN/device/name
 * @return true if the name matches a known touchscreen pattern
 */
inline bool is_known_touchscreen_name(const std::string& name) {
    static const char* patterns[] = {"rtp",    // Resistive touch panel (sun4i_ts on AD5M)
                                     "touch",  // Generic touchscreen
                                     "sun4i",  // Allwinner touch controller
                                     "ft5x",   // FocalTech touch controllers
                                     "goodix", // Goodix touch controllers
                                     "gt9",    // Goodix GT9xx series
                                     "ili2",   // ILI touch controllers
                                     "atmel",  // Atmel touch controllers
                                     "edt-ft", // EDT FocalTech displays
                                     "tsc",    // Touch screen controller
                                     "ns20",   // NS2009/NS2016 I2C resistive ADC
                                     nullptr};
    return matches_any_pattern(name, patterns);
}

/**
 * @brief Check if a device name matches a known resistive touchscreen controller
 *
 * Only resistive touchscreens need affine calibration. Capacitive controllers
 * (Goodix, FocalTech, ILI, Atmel, EDT-FT) are factory-calibrated and report
 * mapped screen coordinates via their kernel driver.
 *
 * @param name The device name from /sys/class/input/eventN/device/name
 * @return true if the name matches a known resistive touchscreen controller
 */
inline bool is_resistive_touchscreen_name(const std::string& name) {
    static const char* patterns[] = {"rtp",   // Resistive touch panel
                                     "sun4i", // Allwinner resistive controller (AD5M)
                                     "tsc",   // Generic resistive touch screen controller
                                     "ns20",  // NS2009/NS2016 I2C resistive ADC (Nebula Pad)
                                     "xpt",   // Xptek XPT2046/XPT7603 resistive ADC (Kobra 3)
                                     nullptr};
    return matches_any_pattern(name, patterns);
}

/**
 * @brief Determine if a touch input device needs affine calibration
 *
 * Single source of truth for calibration decisions. Returns true ONLY for
 * resistive touchscreens that need the calibration wizard.
 *
 * Devices that do NOT need calibration:
 * - USB HID touchscreens (report mapped coordinates natively)
 * - I2C capacitive touchscreens (Goodix, FocalTech, etc. — factory-calibrated)
 * - Virtual/uinput devices (VNC virtual touchscreen, testing)
 * - Non-touch devices used as pointer fallback (CEC remotes, etc.)
 * - Unknown devices (safer to skip than show broken calibration)
 *
 * @param name Device name from /sys/class/input/eventN/device/name
 * @param phys Device phys from /sys/class/input/eventN/device/phys
 * @param has_abs_xy Whether device has ABS_X/ABS_Y capabilities
 * @return true if calibration wizard should be shown for this device
 */
inline bool device_needs_calibration(const std::string& name, const std::string& phys,
                                     bool has_abs_xy) {
    // No ABS_X/ABS_Y = not a touchscreen, nothing to calibrate
    if (!has_abs_xy) {
        return false;
    }

    // USB HID touchscreens report mapped coordinates natively
    if (is_usb_input_phys(phys)) {
        return false;
    }

    // Virtual/uinput devices (VNC injection, testing) don't need calibration
    // These have empty phys and names like "virtual-touchscreen"
    if (name.find("virtual") != std::string::npos) {
        return false;
    }

    // Only known resistive touchscreen controllers need affine calibration.
    // Capacitive controllers (Goodix, FocalTech, ILI, Atmel) are factory-calibrated
    // and report mapped screen coordinates — even when connected via I2C, not USB.
    return is_resistive_touchscreen_name(name);
}

/**
 * @brief Determine if the manual "Touch Calibration" entry point should be offered
 *
 * Distinct from device_needs_calibration(), which decides whether the first-run
 * wizard fires *itself*. That decision keys off the controller name and the
 * reported ABS range, and both signals are structurally blind to an orientation
 * mismatch: a touch panel mounted 90° from the display reports an ordinary
 * controller name and an ABS range that matches the display exactly
 * (prestonbrown/helixscreen#1259, tlsc6x_touch on an FLSUN T1 Pro). Nothing we
 * can probe distinguishes it from a correctly mounted panel — only a human can
 * report it.
 *
 * So the manual path must not depend on the same guess. It is offered for any
 * real touch device, and the wizard's own VERIFY step (which reverts when taps
 * stop landing on-screen) is what protects a working panel from a bad matrix.
 *
 * @param name Device name from /sys/class/input/eventN/device/name
 * @param has_abs_xy Whether device has ABS_X/ABS_Y or MT position capabilities
 * @return true if the manual calibration entry point should be reachable
 */
inline bool device_supports_calibration(const std::string& name, bool has_abs_xy) {
    // No ABS axes = not a touchscreen, nothing to calibrate
    if (!has_abs_xy) {
        return false;
    }

    // Virtual/uinput devices (VNC injection, testing) already feed mapped
    // screen coordinates — an affine on top has nothing to correct.
    if (name.find("virtual") != std::string::npos) {
        return false;
    }

    return true;
}

/**
 * @brief Check if an ABS range value looks like a generic HID resolution-independent range
 *
 * USB HID touchscreens report generic ranges (4096, 32767, 65535, etc.) that LVGL's
 * evdev driver maps linearly to screen coordinates. These work correctly without
 * calibration regardless of display resolution.
 *
 * In contrast, platform touchscreens (Goodix, FocalTech) report ABS ranges that
 * correspond to an actual panel resolution (e.g., 800x480), which can mismatch
 * the display if wired to a different-resolution panel.
 *
 * @param value ABS maximum value to check
 * @return true if value looks like a generic HID range (not a real panel resolution)
 */
inline bool is_generic_hid_abs_range(int value) {
    // Common generic HID touchscreen ranges (resolution-independent)
    // These are typically powers-of-2 minus 1, or round powers-of-2
    static const int generic_ranges[] = {
        255,   // 8-bit
        1023,  // 10-bit
        4095,  // 12-bit (very common: BTT HDMI5, many USB HID panels)
        4096,  // 12-bit (alternate)
        8191,  // 13-bit
        16383, // 14-bit
        32767, // 15-bit (common USB HID)
        65535, // 16-bit
    };

    for (int range : generic_ranges) {
        if (value == range) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Check if touch ABS range doesn't match display resolution
 *
 * For capacitive screens that report coordinates for a different resolution
 * than the actual display (e.g., Goodix on SV06 Ace: ABS 800x480, display 480x272).
 * When there's a mismatch, the calibration wizard should be shown even for
 * capacitive touchscreens that are normally "factory calibrated".
 *
 * Skips generic HID ranges (4096, 32767, etc.) which are resolution-independent
 * and correctly mapped by LVGL's evdev linear interpolation.
 *
 * @param abs_max_x Maximum ABS_X value from EVIOCGABS
 * @param abs_max_y Maximum ABS_Y value from EVIOCGABS
 * @param display_width Display width in pixels
 * @param display_height Display height in pixels
 * @return true if ABS range mismatches display resolution beyond tolerance
 */
/// Slack allowed between an ABS range and the display it is compared to, as a
/// fraction of the display dimension, for rounding in driver-declared ranges.
inline constexpr float kAbsRangeTolerance = 0.05f;

inline bool has_abs_display_mismatch(int abs_max_x, int abs_max_y, int display_width,
                                     int display_height) {
    // Can't determine mismatch with invalid ranges
    if (abs_max_x <= 0 || abs_max_y <= 0 || display_width <= 0 || display_height <= 0) {
        return false;
    }

    // Generic HID ranges (4096, 32767, etc.) are resolution-independent —
    // LVGL's evdev driver maps them linearly to screen coords. No mismatch.
    if (is_generic_hid_abs_range(abs_max_x) && is_generic_hid_abs_range(abs_max_y)) {
        return false;
    }

    float x_ratio =
        static_cast<float>(std::abs(abs_max_x - display_width)) / static_cast<float>(display_width);
    float y_ratio = static_cast<float>(std::abs(abs_max_y - display_height)) /
                    static_cast<float>(display_height);

    return (x_ratio > kAbsRangeTolerance) || (y_ratio > kAbsRangeTolerance);
}

/**
 * @brief Check whether an advertised ABS range is the display's own dimensions
 * with the axes swapped
 *
 * Some drivers describe the panel in its native orientation rather than the
 * framebuffer's — a Goodix controller advertising 800x480 on a 480x800 portrait
 * framebuffer — while still emitting coordinates that span the framebuffer the
 * normal way round. That is not a resolution mismatch: the numbers are the
 * display's, only transposed. Scaling by them compresses one axis and clamps the
 * other, so the caller should scale by the display size instead and leave
 * rotation to LVGL.
 *
 * True requires both halves: the range does NOT describe the display the normal
 * way round, and it DOES describe it transposed. A square display therefore
 * never qualifies — its two readings are the same comparison, so a range either
 * matches both or neither, and "transposed" carries no information.
 *
 * @param abs_max_x Maximum ABS_X value from EVIOCGABS
 * @param abs_max_y Maximum ABS_Y value from EVIOCGABS
 * @param display_width Display width in pixels
 * @param display_height Display height in pixels
 * @return true if the range matches the display only when the axes are swapped
 */
inline bool has_transposed_abs_range(int abs_max_x, int abs_max_y, int display_width,
                                     int display_height) {
    return has_abs_display_mismatch(abs_max_x, abs_max_y, display_width, display_height) &&
           !has_abs_display_mismatch(abs_max_x, abs_max_y, display_height, display_width);
}

/**
 * @brief Decide whether a stored affine calibration should be invalidated
 *
 * True ONLY for non-resistive panels whose ABS range mismatches the display:
 * these ride on evdev's linear scaling, and an affine solved before that
 * scaling stage existed (#943) sits in unscaled coordinates. Resistive panels
 * legitimately need their affine and are never reset.
 */
inline bool should_invalidate_legacy_calibration(bool recheck_pending, bool is_resistive,
                                                 bool abs_display_mismatch) {
    return recheck_pending && !is_resistive && abs_display_mismatch;
}

/**
 * @brief Decide whether a stored affine that records no capture rotation must be
 * discarded rather than assumed to have been solved square.
 *
 * The solve runs against logical, post-rotation targets, so a matrix means nothing
 * without the rotation it was solved at. A record carrying no rotation states no
 * basis, and the runtime has to pick one: zero reproduces what such a record did
 * when it was written, and on an unrotated display that is not an assumption at all.
 * On a rotated display it is a guess, and a wrong guess lands every tap a quarter
 * turn out on a screen the user then cannot navigate to Settings to fix
 * (prestonbrown/helixscreen#1394). One recalibration is recoverable; an unusable
 * touchscreen is not.
 *
 * Deliberately blind to the panel's electrical nature and its declared ABS range:
 * a resistive panel's matrix sits in the same wrong basis as a capacitive one, so
 * neither narrows this. That is the whole difference from
 * should_invalidate_legacy_calibration() above.
 *
 * @param has_capture_rotation Whether the record stores a capture rotation at all
 * @param applied_rotation Rotation the display is at now, from display_rotation_degrees()
 * @return true when the stored affine must be dropped
 */
inline bool should_invalidate_unstamped_calibration(bool has_capture_rotation,
                                                    int applied_rotation) {
    return !has_capture_rotation && applied_rotation != 0;
}

} // namespace helix
