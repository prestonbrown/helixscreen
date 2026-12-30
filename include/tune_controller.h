// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <functional>
#include <optional>
#include <string>

struct MoonrakerError;
namespace helix {
class IMoonrakerAPI;
}

namespace helix::tune {

/// The range the speed and flow steppers move within. Speed reaches down to
/// 10% for slow first layers and difficult features.
inline constexpr int kSpeedMinPct = 10;
inline constexpr int kSpeedMaxPct = 200;
inline constexpr int kFlowMinPct = 75;
inline constexpr int kFlowMaxPct = 125;

/// One stepper tap: `current` moved by `delta`, where the range only stops a
/// step from leaving [lo, hi]. A value another client set outside the range
/// (M220 S30 from Fluidd) steps toward the range by `delta`, a step further
/// out leaves it where it is, and no step ever moves against its button.
int step_percent(int current, int delta, int lo, int hi);
int step_speed_percent(int current, int delta);
int step_flow_percent(int current, int delta);

/// The step sizes a Speed, Flow stepper offers, small to large. One stored pick serves the
/// percent and the physical-unit list, so switching units keeps the size.
inline constexpr int kStepPickCount = 3;
inline constexpr int kPercentSteps[kStepPickCount] = {1, 5, 10};
inline constexpr double kSpeedStepsMmS[kStepPickCount] = {5, 10, 25};
inline constexpr double kFlowStepsMm3S[kStepPickCount] = {0.1, 0.5, 1.0};

enum class StepValue { Speed, Flow };

/// The stored pick (an index into the lists above) for this printer. Speed starts on the middle
/// one, flow on the smallest.
int step_pick(StepValue value);
void set_step_pick(StepValue value, int pick);

/// The largest share of the whole one physical step may be, however slow the print runs.
inline constexpr int kSpeedStepMaxPct = 25;
inline constexpr int kFlowStepMaxPct = 10;

/// A physical step as the whole percentage Klipper takes: its share of @p rate_at_100, from 1 to
/// @p max_pct.
int physical_step_percent(double step, double rate_at_100, int max_pct);

/// How a command ended, as far as anyone will ever hear.
enum class SendResult {
    Done,       ///< the printer ran it
    Unanswered, ///< sent, but its answer is lost: it runs once the printer is free
    Failed,     ///< refused, or never sent
};
/// Runs once, on any thread.
using SendReply = std::function<void(SendResult)>;

/// The SendResult for a gcode error.
SendResult send_result(const MoonrakerError& err);

/// Send M220. Values below 1 are sent as 1: M220 S0 would stop all motion.
/// No-op when `api` is null. Errors surface via NOTIFY_ERROR.
void set_speed_percent(IMoonrakerAPI* api, int pct, SendReply on_reply = {});

/// Send M221, with the same floor of 1. No-op when `api` is null.
/// Errors surface via NOTIFY_ERROR.
void set_flow_percent(IMoonrakerAPI* api, int pct, SendReply on_reply = {});

/// The Tune overlay's pressure-advance step: one tap is 0.001 of K, two
/// buttons give 0.005.
inline constexpr float kPaTuneStep = 0.001f;

/// Whether `extruder` runs a nonlinear pressure-advance model. A bare
/// SET_PRESSURE_ADVANCE ADVANCE= there replaces only linear_advance and keeps the
/// tuned offset, a mix nobody tuned, so no classic-K path may send one.
bool pressure_advance_is_nonlinear(const std::string& extruder);

/// Clamp and send SET_PRESSURE_ADVANCE for `extruder`. No-op when `api` is
/// null, or when `extruder` runs a nonlinear model (see above). The printer's reported
/// pressure_advance is the readback: callers display that, not the value they asked for. Errors
/// surface via NOTIFY_ERROR.
void set_pressure_advance(IMoonrakerAPI* api, const std::string& extruder, float k,
                          SendReply on_reply = {});

/// K from the active-extruder pressure-advance subject (K x 10000), nullopt
/// while the extruder has not reported one.
std::optional<float> pressure_advance_from_subject(int value);

/// The readout for that subject: four decimals, or a dash before any report.
std::string pressure_advance_text(int subject_value);

/// Volumetric flow for a live extruder velocity given in centi-mm/s, the unit
/// PrinterState publishes it in, through filament of the given diameter. Never
/// below 0: a retract reads as no flow.
double volumetric_flow_mm3_s(int extruder_velocity_centimm_s, float filament_diameter_mm);

struct SpeedFlowText {
    std::string speed;
    std::string flow;
};

/// A Speed/Flow readout pair: the override percentages, or the measured
/// toolhead speed and live volumetric flow. Measured rather than commanded
/// speed, because the commanded feed rate holds its last value while the
/// toolhead sits still.
SpeedFlowText status_speed_flow_text(bool physical_units, int speed_pct, int flow_pct,
                                     int live_velocity_mm_s, int extruder_velocity_centimm_s,
                                     float filament_diameter_mm);

/// The measured toolhead speed, the one format every readout shows: "187 mm/s".
std::string live_speed_text(int live_velocity_mm_s);

/// An acceleration limit in mm/s², in thousands from 1000 up: "500", "7.5k", "10k".
std::string accel_limit_text(int max_accel_mm_s2);

/// A volumetric flow, the one format every readout shows: "12.0 mm³/s".
std::string live_flow_text(double flow_mm3_s);

/// Both live rates, speed over flow: "187 mm/s\n12.0 mm³/s". A known acceleration
/// limit rides on the speed line ("187 mm/s · 10k"); 0 leaves it off.
std::string live_rates_text(int live_velocity_mm_s, double flow_mm3_s, int max_accel_mm_s2);

} // namespace helix::tune
