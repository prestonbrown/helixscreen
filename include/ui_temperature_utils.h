// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_heater_config.h"

#include "lvgl/lvgl.h"
#include "moonraker_types.h"
#include "printer_temperature_state.h"
#include "unit_conversions.h"

#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

/**
 * @file ui_temperature_utils.h
 * @brief Shared temperature validation, formatting, and display utilities
 *
 * This module provides centralized temperature validation, clamping,
 * formatting, and color-coding logic used across multiple temperature-related
 * panels (controls/temp, filament, extrusion).
 *
 * ## Formatting Functions
 *
 * Use these for consistent temperature display across the UI:
 * - `format_temperature()` - Single temp: "210°C"
 * - `format_temperature_pair()` - Current/target: "210 / 245°C"
 *
 * Every current/target pair on screen reads "210 / 245°C" (spaced slash) and
 * every unset value reads "—°C" (no space, like "245°C"). Build them with these
 * functions rather than a format string of your own.
 *
 * ## Color-Coding Function
 *
 * Use `get_heating_state_color()` for consistent 4-state thermal feedback:
 * - Off (target=0): gray (text_muted)
 * - Heating (current < target-2): red (primary_color)
 * - At-temp (within ±2): green (success_color)
 * - Cooling (current > target+2): blue (info_color)
 */

namespace helix {
namespace ui {
namespace temperature {

// ============================================================================
// Unit Conversion Functions
// ============================================================================

/**
 * @brief Converts decidegrees to degrees (integer)
 *
 * PrinterState stores temperatures as decidegrees (×10) for 0.1°C resolution.
 * Use this function for integer display (e.g., "210°C").
 *
 * @param deci Temperature in decidegrees (e.g., 2100 for 210°C)
 * @return Temperature in degrees (e.g., 210)
 */
inline int deci_to_degrees(int deci) {
    return static_cast<int>(helix::units::from_decidegrees(deci));
}

/**
 * @brief Converts decidegrees to degrees (float for precision display)
 *
 * Use this function when 0.1°C precision is needed (e.g., graph data points).
 *
 * @param deci Temperature in decidegrees (e.g., 2105 for 210.5°C)
 * @return Temperature in degrees (e.g., 210.5f)
 */
inline float deci_to_degrees_f(int deci) {
    return static_cast<float>(helix::units::from_decidegrees(deci));
}

/**
 * @brief Converts degrees to decidegrees
 *
 * Use when setting temperatures from user input (e.g., keyboard entry).
 *
 * @param degrees Temperature in degrees (e.g., 210)
 * @return Temperature in decidegrees (e.g., 2100)
 */
inline int degrees_to_deci(int degrees) {
    return helix::units::to_decidegrees(static_cast<double>(degrees));
}

/**
 * @brief Snap a reading to the precision the UI actually renders it at.
 *
 * format_temp_number() prints one decimal below 100°C and whole degrees at or
 * above it, so at 219.6°C the card reads "220" while the raw value is still
 * 2196. Anything that classifies the reading — the heating color, the
 * Off/Heating/Ready/Cooling status word, the heater icon tint — must classify
 * THIS value, or the number and the word beside it can disagree: 222.9 against a
 * 220 target renders "223 / 220" yet truncates to 222, which is inside the
 * at-temp band and paints a green "Ready".
 *
 * The rounding matches printf's `%.0f` (half to even), so it is the same value
 * the label prints rather than an approximation of it. Below 100°C the decimal
 * is still on screen, so the reading is already exact and passes through.
 *
 * @param deci Temperature in decidegrees
 * @return The same temperature in decidegrees, snapped to displayed precision
 */
inline int displayed_deci(int deci) {
    // Mirrors format_temp_number()'s `temp >= 100.0f` switch; 1000 decidegrees
    // is exactly 100.0°C, so the two thresholds cannot drift apart.
    if (deci < 1000) {
        return deci;
    }
    return static_cast<int>(std::nearbyint(deci / 10.0)) * 10;
}

/**
 * How far a reading may wander from the value on screen, while a remote viewer
 * watches, before the readout follows it: 0.3°C, in decidegrees. A thermistor holding
 * steady reports within about ±0.1-0.2°C from one 250 ms update to the next, which
 * below 100°C flips the shown tenths several times a second; a heater ramping or
 * cooling moves past 0.3°C within a report or two, so a real change still shows.
 */
inline constexpr int kWatchedReadingHoldDeci = 3;

/// The readout rule while watched: keep @p shown_deci unless @p reading_deci is more
/// than kWatchedReadingHoldDeci away from it.
inline int held_reading_deci(int shown_deci, int reading_deci) {
    return std::abs(reading_deci - shown_deci) > kWatchedReadingHoldDeci ? reading_deci
                                                                         : shown_deci;
}

/**
 * The value a temperature readout shows for @p subject (an int subject in
 * decidegrees; 0 for a null subject).
 *
 * With nobody watching the screen remotely, the reading itself. While a viewer
 * watches (RemoteScreenSettingsManager::viewer_watching), held_reading_deci() against
 * what this subject's readouts last showed, so jitter does not repaint the screen the
 * viewer is sent. Held per subject, so every readout of one heater agrees, and asking
 * twice for one reading returns the same value. The shown value lives on the subject
 * (a marker observer LVGL frees with it, added only once a viewer watches), so a subject
 * made later at the same address starts fresh and an unwatched screen adds nothing.
 * A readout that calls this from an observer also registers rerender_when_viewer_leaves()
 * or on_viewer_leaves(), so it shows the reading again when the last viewer leaves.
 * Graphs and anything that acts on a temperature read the subject, never this. Main
 * thread only.
 */
int displayed_reading_deci(lv_subject_t* subject);

/**
 * When the last viewer leaves, run again every observer bound to @p obj whose callback
 * is @p readout_cb, on its own subject: displayed_reading_deci() then passes the
 * reading through, so a held readout shows it at once, with no notify sent to the
 * reading's subject or to anything else observing it. Bound to @p obj, so LVGL removes
 * it with the widget. Every readout that calls displayed_reading_deci() from an
 * observer registers this (or on_viewer_leaves()); one that does not keeps a held
 * value until its subject next notifies. Main thread only.
 */
void rerender_when_viewer_leaves(lv_obj_t* obj, lv_observer_cb_t readout_cb);

/// For a readout that pulls its readings: call @p refresh(@p self) when the last viewer
/// leaves. Bound to @p obj; a recycled widget removes it with stop_viewer_leaves().
void on_viewer_leaves(lv_obj_t* obj, void (*refresh)(void* self), void* self);
void stop_viewer_leaves(lv_obj_t* obj);

// ============================================================================
// Validation Functions
// ============================================================================

/**
 * @brief Validates and clamps a temperature value to safe limits
 *
 * If the temperature is outside the valid range, it will be clamped to
 * the nearest valid value and a warning will be logged.
 *
 * @param temp Temperature value to validate (modified in-place if clamped)
 * @param min_temp Minimum valid temperature
 * @param max_temp Maximum valid temperature
 * @param context Logging context (e.g., "Temp", "Filament", "Extrusion")
 * @param temp_type Temperature type for logging (e.g., "current", "target")
 * @return true if temperature was valid, false if it was clamped
 */
bool validate_and_clamp(int& temp, int min_temp, int max_temp, const char* context,
                        const char* temp_type);

/**
 * @brief Validates and clamps a temperature pair (current + target)
 *
 * Convenience function that validates both current and target temperatures.
 *
 * @param current Current temperature (modified in-place if clamped)
 * @param target Target temperature (modified in-place if clamped)
 * @param min_temp Minimum valid temperature
 * @param max_temp Maximum valid temperature
 * @param context Logging context (e.g., "Temp", "Filament")
 * @return true if both temperatures were valid, false if either was clamped
 */
bool validate_and_clamp_pair(int& current, int& target, int min_temp, int max_temp,
                             const char* context);

/**
 * @brief Checks if the current temperature is safe for extrusion
 *
 * Extrusion operations require the nozzle to be at or above a minimum
 * temperature (typically 170°C) to avoid damaging the extruder.
 *
 * @param current_temp Current nozzle temperature
 * @param min_extrusion_temp Minimum safe extrusion temperature
 * @return true if safe to extrude, false otherwise
 */
bool is_extrusion_safe(int current_temp, int min_extrusion_temp);

/**
 * @brief The lowest whole-degree nozzle temperature Klipper extrudes at
 *
 * Klipper refuses extrusion below min_extrude_temp, which may be fractional, so the
 * whole-degree floor rounds up: a 180.5 minimum is 181, because 180 is refused. Every
 * surface that holds an int extrusion minimum takes it from here.
 *
 * @param extruder Klipper extruder name, SafetyLimits::min_extrude_temp_for(); the
 *                 primary extruder unless named.
 */
int extrusion_floor_c(const SafetyLimits& limits, const std::string& extruder = "extruder");

/**
 * @brief Whether the active hotend may extrude right now
 *
 * At or above extrusion_floor_c(), or the user opted into cold extrusion (#978).
 * Shared by every surface that refuses or defers a needs-hot-nozzle action.
 */
bool active_nozzle_ready_for_extrusion(const SafetyLimits& limits);

/**
 * @brief A hotend's max_temp in whole degrees
 *
 * That extruder's own ceiling, SafetyLimits::max_temp_for(), from the same section
 * its min_extrude_temp is read from. Rounded down, so a whole-degree target never
 * exceeds it. Until that section has been read it is the global sanity ceiling.
 *
 * @param extruder Klipper extruder name; the primary extruder unless named.
 */
int nozzle_max_temp_c(const SafetyLimits& limits, const std::string& extruder = "extruder");

/**
 * @brief Gets a human-readable safety status message
 *
 * @param current_temp Current nozzle temperature
 * @param min_extrusion_temp Minimum safe extrusion temperature
 * @return Status message (e.g., "Ready" or "Heating (45°C below minimum)")
 */
const char* get_extrusion_safety_status(int current_temp, int min_extrusion_temp);

// ============================================================================
// Formatting Functions
// ============================================================================

/**
 * @brief Format a temperature value with degree symbol
 *
 * Formats as "210°C" for consistent display across the UI.
 *
 * @param temp Temperature in degrees (not decidegrees)
 * @param buffer Output buffer
 * @param buffer_size Size of buffer (recommended: 16)
 * @return Pointer to buffer for chaining convenience
 *
 * @code{.cpp}
 * char buf[16];
 * lv_label_set_text(label, format_temperature(210, buf, sizeof(buf)));
 * @endcode
 */
char* format_temperature(int temp, char* buffer, size_t buffer_size);

/**
 * @brief Format a current/target temperature pair
 *
 * Formats as "210 / 245°C" or "210 / —°C" when no target is set (target <= 0).
 *
 * @param current Current temperature in degrees
 * @param target Target temperature in degrees (<= 0 = heater off, shows "—")
 * @param buffer Output buffer
 * @param buffer_size Size of buffer (recommended: 24)
 * @param with_unit false drops the "°C" ("210 / 245", "210 / —"), for a caller
 *        that states the unit itself
 * @return Pointer to buffer for chaining convenience
 */
char* format_temperature_pair(int current, int target, char* buffer, size_t buffer_size,
                              bool with_unit = true);

/**
 * @brief Format a target temperature or "—°C" when off
 *
 * Formats as "245°C" when target > 0, or "—°C" when target <= 0 (heater off).
 *
 * @param target Target temperature in degrees (0 = heater off)
 * @param buffer Output buffer
 * @param buffer_size Size of buffer (recommended: 16)
 * @return Pointer to buffer for chaining convenience
 */
char* format_target_or_off(int target, char* buffer, size_t buffer_size);

/**
 * @brief Format a temperature as a number with the compact-wide rule
 *
 * Formats the bare number (no unit suffix) with one decimal place, dropping the
 * decimal when the integer portion is 3 digits or more (>= 100): "60.5", "211".
 * This is the shared rule behind format_temperature_f / format_temperature_pair_f;
 * widgets that render their own unit/label structure (e.g. a separate "°C" label)
 * call this directly so the decimal-drop behaviour stays consistent everywhere.
 *
 * @param temp Temperature in degrees (float)
 * @param buffer Output buffer
 * @param buffer_size Size of buffer (recommended: 16)
 * @return Pointer to buffer for chaining convenience
 */
char* format_temp_number(float temp, char* buffer, size_t buffer_size);

/**
 * @brief Format a temperature value with one decimal place
 *
 * Formats as "210.5°C" for precision display (graphs, PID tuning). When the integer
 * portion is 3 digits or more (>= 100), the decimal is dropped (e.g. "211°C") to keep
 * wide values compact.
 *
 * @param temp Temperature in degrees (float)
 * @param buffer Output buffer
 * @param buffer_size Size of buffer (recommended: 16)
 * @return Pointer to buffer for chaining convenience
 */
char* format_temperature_f(float temp, char* buffer, size_t buffer_size);

/**
 * @brief Format a float current/target temperature pair
 *
 * Formats as "210.5 / 215.0°C" or "180.5 / —°C" when target is 0. Each value drops its
 * decimal when the integer portion is 3 digits or more (>= 100).
 *
 * @param current Current temperature in degrees (float)
 * @param target Target temperature in degrees (float, 0 = heater off)
 * @param buffer Output buffer
 * @param buffer_size Size of buffer (recommended: 32)
 * @return Pointer to buffer for chaining convenience
 */
char* format_temperature_pair_f(float current, float target, char* buffer, size_t buffer_size);

/**
 * @brief Format a temperature range for material specs
 *
 * Formats as "200-230°C" for AMS material temperature ranges. A range whose
 * ends are equal, or with only one end set, is one temperature: "210°C". Ends
 * given in the wrong order are swapped. The separator is the locale's.
 *
 * @param min_temp Minimum temperature in degrees
 * @param max_temp Maximum temperature in degrees
 * @param buffer Output buffer
 * @param buffer_size Size of buffer (recommended: 16)
 * @param with_unit false drops the "°C", for a caller that states the unit itself
 * @return Pointer to buffer for chaining convenience
 */
char* format_temperature_range(int min_temp, int max_temp, char* buffer, size_t buffer_size,
                               bool with_unit = true);

// ============================================================================
// Display Color Functions
// ============================================================================

/** Default tolerance for "at temperature" state detection (±degrees) */
constexpr int kDefaultAtTempTolerance = 2;

/** The same tolerance for callers that classify in decidegrees. */
constexpr int kDefaultAtTempToleranceDeci = kDefaultAtTempTolerance * 10;

/**
 * @brief Bytes a heater status-area string needs, including its terminator.
 *
 * Duty text is a few bytes, but the read-only chamber surface writes the
 * translated "Monitoring" word into the same buffer. Every surface that
 * snprintf's status text into a fixed buffer sizes it from here: a surface
 * with a smaller buffer renders the same heater cut short while another
 * renders it whole, and the two then disagree on screen.
 */
constexpr std::size_t kHeaterStatusBufBytes = 64;

/**
 * @brief Thermal state of a heater, shared by every consumer of the 4-state logic.
 *
 * One classifier feeds three renderers: the temp-label color
 * (get_heating_state_color), the icon variant string (get_heating_state_variant),
 * and HeatingIconAnimator's icon tint + pulse. They must never disagree, so they
 * all switch on this rather than re-deriving the thresholds.
 */
enum class HeatState {
    Off,     ///< target <= 0 — heater disabled (text_muted / gray)
    Heating, ///< current < target - tolerance (danger / red)
    AtTemp,  ///< within +/- tolerance of target (success / green)
    Cooling, ///< current > target + tolerance (info / blue)
    Neutral  ///< chamber Maintaining, at/below the cooling ceiling (text / gray-ish neutral,
             ///< NOT the same token as Off — see classify_heat_state_with_mode())
};

/**
 * @brief Classify a heater's thermal state.
 *
 * Unit-agnostic: current, target and tolerance need only share a unit. Degree
 * callers use the default tolerance of 2; decidegree callers pass 20.
 *
 * @param current Current temperature
 * @param target Target temperature (<= 0 = heater off)
 * @param tolerance Tolerance for the at-temp band (default: 2)
 */
HeatState classify_heat_state(int current, int target, int tolerance = kDefaultAtTempTolerance);

/**
 * @brief Classify a chamber heater's thermal state, mode-aware.
 *
 * Delegates to classify_heat_state() for Off/Heating — there, target is a genuine
 * heat goal and the plain 4-state logic already applies. In Maintaining mode the
 * target is a cooling CEILING instead: there is nothing to heat toward, so
 * Heating never applies. Above the ceiling + tolerance is Cooling (actively
 * shedding heat); at or below the ceiling is Neutral (idle/ok, not Off — the
 * heater/fan combo is still under active control, just not doing anything right
 * now).
 *
 * Both the chamber temp-label color (ui_temp_display.cpp) and the chamber icon
 * (HeatingIconAnimator, via HeaterIconBinder) call this SAME function, so they
 * can never disagree about what Maintaining means.
 *
 * @param current Current temperature
 * @param target Effective target: heat goal when Heating, cooling ceiling when Maintaining
 * @param mode Chamber control mode (Off / Heating / Maintaining)
 * @param tolerance Tolerance for the at-temp/neutral band (default: 2)
 */
HeatState classify_heat_state_with_mode(int current, int target, helix::ChamberMode mode,
                                        int tolerance = kDefaultAtTempTolerance);

/// A heater whose target is off but whose part is still hot enough to burn.
/// Callers keep showing it (muted) until it cools below this.
constexpr int kResidualHeatThresholdDeci = 500;

/// True while `current_deci` is above the residual-heat threshold. Independent
/// of the target: callers decide whether an "on" heater counts.
bool is_residual_hot(int current_deci);

/**
 * @brief Get the theme color for an already-classified thermal state.
 *
 * The int-taking overload below is classify_heat_state() + this in one call;
 * exposed separately so a caller that classified via
 * classify_heat_state_with_mode() (chamber) can still share the same color
 * mapping instead of re-deriving it.
 *
 * @param state Already-classified thermal state
 * @return lv_color_t Theme color for that state
 */
lv_color_t get_heating_state_color(HeatState state);

/**
 * @brief Get theme color for temperature display based on 4-state heating logic
 *
 * Returns a color indicating the thermal state of a heater:
 * - **Off** (target<=0): text_muted (gray) - heater disabled
 * - **Heating** (current < target - tolerance): primary_color (red) - actively heating
 * - **At-temp** (within ±tolerance): success_color (green) - stable at target
 * - **Cooling** (current > target + tolerance): info_color (blue) - cooling down
 *
 * This function provides consistent color-coding across all temperature displays
 * (temp_display widget, filament panel, etc.). It classifies via the plain
 * (mode-unaware) classify_heat_state() — chamber callers in Maintaining mode
 * must go through classify_heat_state_with_mode() + get_heating_state_color(HeatState)
 * instead, since Maintaining can never be expressed as a single (current,target) pair.
 *
 * @param current_deg Current temperature in degrees
 * @param target_deg Target temperature in degrees (0 = heater off)
 * @param tolerance Degrees tolerance for "at temp" state (default: 2)
 * @return lv_color_t Theme color based on thermal state
 *
 * @code{.cpp}
 * lv_color_t color = get_heating_state_color(nozzle_current, nozzle_target);
 * lv_obj_set_style_text_color(temp_label, color, LV_PART_MAIN);
 * @endcode
 */
lv_color_t get_heating_state_color(int current_deg, int target_deg,
                                   int tolerance = kDefaultAtTempTolerance);

/**
 * @brief Get the icon color-variant string for a heater's thermal state
 *
 * Mirrors get_heating_state_color()'s 4-state logic, but returns the
 * helix::ui::icon::set_variant() string instead of a resolved color. Keeps icon tint
 * and temp-label color in lockstep (same thresholds, same inputs):
 * - target <= 0:                    "muted"   (off / gray)
 * - current < target - tolerance:   "danger"  (heating / red)
 * - current > target + tolerance:   "info"    (cooling / blue)
 * - within +/- tolerance:           "success" (at-temp / green)
 *
 * @param current_deg Current temperature in degrees
 * @param target_deg Target temperature in degrees (<= 0 = heater off)
 * @param tolerance Degrees tolerance for "at temp" state (default: 2)
 * @return Variant string suitable for helix::ui::icon::set_variant()
 */
const char* get_heating_state_variant(int current_deg, int target_deg,
                                      int tolerance = kDefaultAtTempTolerance);

// ============================================================================
// Heater Display
// ============================================================================

/**
 * @brief Result of formatting a heater display
 *
 * Contains all the information needed to display a heater reading:
 * - temp: formatted temperature string (e.g., "150°C" or "150 / 200°C")
 * - state: classified thermal state (same thresholds as the color below)
 * - pct: percentage towards target (0-100, clamped)
 * - color: theme color matching the heating state (from get_heating_state_color)
 */
struct HeaterDisplayResult {
    std::string temp;
    HeatState state;
    int pct;
    lv_color_t color;
};

/**
 * @brief Format heater display information from decidegree values
 *
 * Takes current and target temperatures in decidegrees (10 = 1°C) and
 * produces a consistent display result used across all heater displays.
 * Includes a color field from get_heating_state_color() for one-call convenience.
 *
 * State logic (kDefaultAtTempTolerance, matches get_heating_state_color):
 * - target <= 0: Off
 * - current < target - tolerance: Heating
 * - current > target + tolerance: Cooling
 * - within +/- tolerance: AtTemp
 *
 * @param current_deci Current temperature in decidegrees
 * @param target_deci Target temperature in decidegrees (0 = off)
 * @return HeaterDisplayResult with formatted temp, state, percentage, and color
 */
HeaterDisplayResult heater_display(int current_deci, int target_deci);

/**
 * @brief What a heater's status area shows: one glyph state, plus duty text.
 *
 * The status area is a state glyph plus duty text. The states map to
 * rendering per surface (flame/check/snowflake glyphs, amber/muted duty
 * text); this classification is the single decision all of them bind to.
 */
enum class HeaterStatusState {
    None,    ///< heater off, or nothing to say
    Heating, ///< below target: flame glyph and duty in the Heating state color
    Ready,   ///< at target (or chamber holding at/below its ceiling): check glyph
    Cooling, ///< above target (or above the chamber ceiling): snowflake glyph
    Auto     ///< chamber at/below its standing (resting) setpoint: circled-A glyph, the
             ///< machine's own behavior rather than a deliberate set
};

/**
 * @brief Classify a heater's status area from decidegree readings and duty.
 *
 * One pure decision shared by every heater surface: the print status rows, the
 * temp-graph overlay cards and the controls panel each write the state int and
 * the duty string into their own subjects and let XML map them to glyphs.
 *
 * Classifies the displayed reading (displayed_deci) so the glyph matches the
 * number on screen, same as heater_display(). Duty is "" when power_pct <= 0:
 * an unknown duty and a zero one both render as no duty rather than hanging
 * "0%" off every idle heater.
 *
 * @param current_deci Current temperature in decidegrees
 * @param target_deci Target temperature in decidegrees (0 = off)
 * @param power_pct Heater power duty 0-100 (<= 0 = omit)
 * @param mode ChamberMode for the chamber (Maintaining folds Neutral into
 *             Ready); plain heaters take the default
 */
struct HeaterStatus {
    HeaterStatusState state;
    std::string duty;                ///< "", or "NN%"
    HeatState heat = HeatState::Off; ///< The classification itself, for get_heating_state_color()
};

HeaterStatus classify_heater_status(int current_deci, int target_deci, int power_pct,
                                    helix::ChamberMode mode = helix::ChamberMode::Heating);

/** Whether a heater lights its region of the printer picture: only while climbing to target. */
inline bool heater_region_glows(HeatState state) {
    return state == HeatState::Heating;
}

/** Whether a heater reads away from its target, so its chip outlines in the state color. */
inline bool heater_off_target(HeatState state) {
    return state == HeatState::Heating || state == HeatState::Cooling;
}

// ============================================================================
// Heater GCode
// ============================================================================

/**
 * @brief Build gcode to set a heater temperature (any type)
 *
 * Handles all Klipper heater types:
 * - "temperature_fan X" → SET_TEMPERATURE_FAN_TARGET TEMPERATURE_FAN=X
 * - "heater_generic X"  → SET_HEATER_TEMPERATURE HEATER=X
 * - "extruder"          → SET_HEATER_TEMPERATURE HEATER=extruder
 * - "heater_bed"        → SET_HEATER_TEMPERATURE HEATER=heater_bed
 *
 * @param heater_full_name Full Klipper heater name
 * @param target_deci     Target temperature in decidegrees (x10, e.g. 2100 = 210°C)
 * @param buffer           Output buffer
 * @param buffer_size      Size of buffer
 * @param use_m141         When true, emit "M141 S{deg}" instead of a raw
 *                         SET_HEATER_TEMPERATURE/SET_TEMPERATURE_FAN_TARGET command
 * @return Pointer to buffer, or nullptr if heater_full_name is empty
 */
const char* build_heater_gcode(const std::string& heater_full_name, int target_deci, char* buffer,
                               size_t buffer_size, bool use_m141 = false);

/**
 * @brief Decide whether a chamber temperature command should route through M141.
 *
 * True when a chamber temperature command should route through the standard
 * M141 macro instead of a raw SET_HEATER_TEMPERATURE: the target heater is the
 * discovered chamber heater, the printer defines an M141 macro, and that macro is
 * not known to leave the heater alone. Some macro sets use M141 for an exhaust fan
 * alone, and routing a heater set through one of those never heats.
 *
 * @param m141_sets_heater MacroParamCache::macro_sets_target() for M141 and the
 *                         chamber heater: nullopt when its body cannot be read
 *                         (firmware that hides macro bodies), which keeps M141
 */
bool chamber_uses_m141(const std::string& heater_full_name, const std::string& chamber_heater_name,
                       bool m141_available, std::optional<bool> m141_sets_heater);

/**
 * @brief Effective chamber setpoint and control mode from the two M141 targets.
 *
 * The K2's M141 macro splits the chamber setpoint across two Klipper objects:
 * a HEATING setpoint (>40°C) lands on the heater target, while a MAINTAINING
 * setpoint (≤40°C) lands on the cooling-fan target with the heater target at 0.
 * On printers without a chamber cooling fan the fan target stays 0, so this
 * reduces to the heater target (Heating/Off only) — safe and universal.
 *
 * `fan_resting_deci` is the printer-configured cooling-fan resting value (e.g.
 * 350 = 35°C on the K2).  M141 S0 resets the cooling fan to this resting target
 * while leaving the heater at 0; a fan target equal to resting therefore means
 * Off, not a deliberate Maintaining set.
 *
 * @param heater_target_deci Chamber heater target (×10; 0 = not heating)
 * @param fan_target_deci    Chamber cooling-fan target (×10; 0 = not maintaining)
 * @param fan_resting_deci   Configured cooling-fan resting target (×10); 0 if not set
 * @return deci = effective setpoint (×10), mode = ChamberMode enum value
 */
struct ChamberSetpoint {
    int deci;
    helix::ChamberMode mode;
};

ChamberSetpoint chamber_effective_setpoint(int heater_target_deci, int fan_target_deci,
                                           int fan_resting_deci = 0);

/**
 * @brief Map a ChamberMode enum value to its untranslated status word.
 *
 * Returns "Heating", "Maintaining", or "Off".  Callers that display the string
 * must localise it at the call site via lv_tr().  Single definition of the
 * words; TemperatureService::recompute_chamber_target() is
 * the only caller, filling HeaterInfo::chamber_mode.
 */
const char* chamber_mode_word(helix::ChamberMode mode);

/**
 * @brief Build gcode to turn off a heater (target=0)
 *
 * Convenience wrapper for build_heater_gcode with target=0.
 */
inline const char* build_heater_off_gcode(const std::string& heater_full_name, char* buffer,
                                          size_t buffer_size) {
    return build_heater_gcode(heater_full_name, 0, buffer, buffer_size);
}

/**
 * @brief The gcode Cool Down sends for @p macro_gcode on this printer
 *
 * The shared default macro names only `extruder` and `heater_bed`: its text is
 * fixed at install time and shared by machines with different tool counts and
 * chamber heaters. So when @p macro_gcode is exactly that default, this
 * appends an off command for every other extruder in @p extruder_names (in
 * tool order, extruder2 before extruder10) and then for @p chamber_heater_name
 * when it is non-empty. A customized macro, or a single-model preset's own
 * hardcoded chamber line, is returned unchanged and runs exactly as written.
 */
std::string build_cooldown_gcode(const std::string& macro_gcode,
                                 const std::vector<std::string>& extruder_names,
                                 const std::string& chamber_heater_name);

/**
 * @brief The configured Cool Down macro, completed by build_cooldown_gcode()
 *        with the extruders and chamber heater @p temps has discovered
 */
std::string resolve_cooldown_gcode(const helix::PrinterTemperatureState& temps);

/**
 * @brief Keypad header title for a heater: its short name
 *
 * The unit beside the value already says it is a temperature, and a
 * "<heater> Temperature" title does not fit a small keypad header in every
 * language. The nozzle is named the way the panels name it ("Nozzle 4" on a
 * multi-extruder printer).
 */
std::string heater_keypad_title(HeaterType type);

/**
 * @brief What a nozzle readout calls extruder @p extruder_name.
 *
 * Where tool numbers name lanes a T code names a lane, so the nozzle is called
 * by its head (ToolState::nozzle_label(): "Nozzle E0", "Nozzle 1"); elsewhere
 * it is the name @p temps gave it at discovery ("Nozzle 2", "Nozzle T1").
 * Empty for an extruder neither knows.
 */
std::string nozzle_display_name(const helix::PrinterTemperatureState& temps,
                                const std::string& extruder_name);
/// nozzle_display_name() with the discovered name already in hand.
std::string nozzle_display_name(const std::string& extruder_name, const std::string& discovered);

} // namespace temperature
} // namespace ui
} // namespace helix
