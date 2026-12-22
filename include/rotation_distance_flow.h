// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The guided rotation distance calibration, as events in and actions out: heat, let the
// user mark the filament, extrude a known length, take the caliper's reading, then trim
// rotation_distance or name the gearing that explains it. No UI, no I/O, no clock of its
// own; RotationDistanceRunner applies what it returns.
//
// The nozzle is hot only while something has to extrude: every way out of Heating, Mark
// and Extruding turns it off, so reading a caliper and saving happen beside a cooling one.

#include "rotation_distance.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace helix::rotation_distance {

/// Published on the rot_dist_stage subject and matched in rotation_distance_overlay.xml.
enum class Stage : int {
    Setup = 0,
    Heating,
    Mark,      ///< load by hand, mark the filament, type the distance to the mark
    Extruding, ///< the measured length going out in chunks
    Measure,   ///< type the distance that is left
    Result,
    Gear, ///< pick the extruder that explains the result
    Saving,
    Saved,
    Ended,
};

enum class EndReason : int {
    None = 0,
    Canceled,
    Timeout,       ///< the nozzle never got hot, or nobody came back to it
    ForeignTarget, ///< something else changed the nozzle's target
    JobStarted,
    ToolChanged,
    Interrupted, ///< Klipper restarted or the link dropped while filament was moving
    Refused,     ///< the printer refused an extrusion
};

enum class SaveOutcome : int { None = 0, Applied, NextRestart, Failed };

inline constexpr int kReachMarginC = 5;
inline constexpr int kForeignToleranceC = 2;
/// One command's extrusion. Stop is heard between commands, so this bounds its wait.
inline constexpr double kChunkMm = 10.0;
/// Klipper's docs: 1 mm/s, so nozzle pressure does not hold filament back.
inline constexpr int kMeasureSpeedMmMin = 60;
inline constexpr int kPrimeMm = 25;
/// Two readings of one gearing agree this closely.
inline constexpr double kRepeatPercent = 5.0;
inline constexpr int kPrimeSpeedMmMin = 180;
inline constexpr std::chrono::minutes kHeatTimeout{10};
/// Under Klipper's default 10 minute idle_timeout.
inline constexpr std::chrono::minutes kMarkIdleTimeout{8};

/// After a reconnect, how long the heater's reading may still be the one from before it.
inline constexpr std::chrono::seconds kReconnectSettle{3};

struct Params {
    Drive drive;
    std::string heater;
    int target_c = 0;
};

/// What to send now, in field order.
struct Actions {
    std::optional<int> heater_target_c;
    std::string gcode;
    uint32_t command_id = 0;             ///< names @c gcode in command_finished()
    std::optional<double> save_distance; ///< rotation_distance alone
    std::optional<GearMatch> save_gear;  ///< rotation_distance and gear_ratio

    [[nodiscard]] bool empty() const {
        return !heater_target_c && gcode.empty() && !save_distance && !save_gear;
    }
};

class Flow {
  public:
    using TimePoint = std::chrono::steady_clock::time_point;

    explicit Flow(Params params);

    [[nodiscard]] Stage stage() const {
        return stage_;
    }
    [[nodiscard]] EndReason end_reason() const {
        return end_reason_;
    }
    [[nodiscard]] SaveOutcome save_outcome() const {
        return save_outcome_;
    }
    [[nodiscard]] const Params& params() const {
        return params_;
    }
    [[nodiscard]] const Result& result() const {
        return result_;
    }
    [[nodiscard]] const std::vector<GearMatch>& matches() const {
        return matches_;
    }
    [[nodiscard]] double mark_mm() const {
        return mark_mm_;
    }
    /// The distance typed after extruding; 0 before that or with the mark gone.
    [[nodiscard]] double remaining_mm() const {
        return remaining_mm_;
    }
    /// What one prime() extrudes.
    [[nodiscard]] double prime_mm() const;
    /// Two passes in a row came out equally far off, so it is not a wrong reading.
    [[nodiscard]] bool far_off_repeated() const {
        return far_off_repeated_;
    }
    [[nodiscard]] double requested_mm() const {
        return requested_mm_;
    }
    [[nodiscard]] double extruded_mm() const {
        return extruded_mm_;
    }
    /// extruded_mm() plus how far the command in flight should be by @p now, never past its
    /// end: Klipper reports nothing while it extrudes.
    [[nodiscard]] double extruding_mm(TimePoint now) const;
    /// This pass extrudes the short length that keeps a runaway mark in sight.
    [[nodiscard]] bool coarse() const {
        return coarse_;
    }
    [[nodiscard]] bool busy() const {
        return in_flight_ != 0;
    }
    /// Started and not ended.
    [[nodiscard]] bool live() const {
        return stage_ != Stage::Setup && stage_ != Stage::Saved && stage_ != Stage::Ended;
    }
    /// The heater is this flow's to turn off.
    [[nodiscard]] bool holds_heater() const {
        return holds_heater_;
    }
    /// A saved gearing is unproven until it is measured.
    [[nodiscard]] bool must_verify() const {
        return stage_ == Stage::Saved && gear_saved_ && save_outcome_ == SaveOutcome::Applied;
    }

    /// What Klipper runs now, when it says so; the config's value until then. A value from
    /// before a restart-free save is stale in configfile.settings, so the answer wins.
    void set_live_distance(double rotation_distance);
    /// Klipper has answered with its live value, so it knows the command that changes it.
    [[nodiscard]] bool live_command_known() const {
        return live_command_known_;
    }

    [[nodiscard]] Actions start(TimePoint now);
    [[nodiscard]] Actions prime(TimePoint now);
    /// The caliper reads @p mark_mm.
    void set_mark(double mark_mm, TimePoint now);
    /// What extrude() will feed for the mark as typed; 0 without a usable one.
    [[nodiscard]] double planned_mm() const {
        return extrude_length_for(mark_mm_, coarse_);
    }
    [[nodiscard]] Actions extrude(TimePoint now);
    [[nodiscard]] Actions measured(double remaining_mm);
    [[nodiscard]] Actions mark_gone();
    /// Result: the distance to the mark before extruding was typed wrong. What was extruded
    /// stands; only the result is worked out again.
    void correct_mark(double mark_mm);
    /// Back from Result to type the reading again; the filament has not moved since.
    void edit_measurement();
    [[nodiscard]] Actions save();
    [[nodiscard]] Actions show_gears();
    [[nodiscard]] Actions save_gear(size_t index);
    [[nodiscard]] Actions back_to_result();
    /// None of the suggested extruders is the one: back to Result, without suggestions.
    [[nodiscard]] Actions no_match();
    [[nodiscard]] Actions saved(SaveOutcome outcome);
    /// Another pass, from Result, Gear or Saved.
    [[nodiscard]] Actions again(TimePoint now);
    [[nodiscard]] Actions cancel();

    [[nodiscard]] Actions temperature(int current_c, int target_c, TimePoint now);
    /// A reply to anything but the command in flight is dropped.
    [[nodiscard]] Actions command_finished(uint32_t command_id, bool ok, TimePoint now);
    /// The link dropped or timed out with the command unanswered, so whether it ran is
    /// unknown. Can arrive before the connection state changes.
    [[nodiscard]] Actions command_lost(uint32_t command_id);
    [[nodiscard]] Actions job_started();
    /// Another extruder is active: a G1 E would now move the wrong filament.
    [[nodiscard]] Actions tool_changed();
    /// The printer cannot be reached, or Klipper is not ready.
    [[nodiscard]] Actions unreachable();
    /// It can again. A heater left on goes off with the next fresh reading.
    void reachable(bool job_holds_machine, TimePoint now);
    [[nodiscard]] Actions tick(TimePoint now);

  private:
    [[nodiscard]] Actions heat(TimePoint now);
    [[nodiscard]] Actions next_chunk();
    /// Result from the typed distances.
    void work_out();
    [[nodiscard]] Actions end(EndReason reason);
    void release_heater(Actions& a);
    void send(Actions& a, std::string gcode);

    Params params_;
    Stage stage_ = Stage::Setup;
    EndReason end_reason_ = EndReason::None;
    SaveOutcome save_outcome_ = SaveOutcome::None;
    Result result_;
    std::vector<GearMatch> matches_;
    /// What the save in flight makes the drive.
    std::optional<Drive> saving_;
    double mark_mm_ = 0.0;
    double remaining_mm_ = 0.0;
    /// Filament per motor turn when the pass before this one was a GearSuspect, else 0.
    double last_far_off_ = 0.0;
    bool far_off_repeated_ = false;
    double requested_mm_ = 0.0;
    double extruded_mm_ = 0.0;
    double chunk_mm_ = 0.0;
    bool coarse_ = false;
    bool live_command_known_ = false;
    bool gear_saved_ = false;
    bool holds_heater_ = false;
    bool target_seen_ = false;
    bool unreachable_ = false;
    uint32_t in_flight_ = 0;
    uint32_t last_command_ = 0;
    TimePoint since_{};
};

/// One extrusion with the feed state it needs and none left behind: relative E, and flow
/// at 100%, since M221 scales every G1 E.
[[nodiscard]] std::string measured_extrude_gcode(double mm);

} // namespace helix::rotation_distance
