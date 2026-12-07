// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A tuning run that sweeps one printer setting across the bands of a test print
// and has the user pick the band that came out best: pressure advance by
// layer, Z offset by strip. HelixScreen sends the setting live as each band
// starts, so the file itself carries none of it and the user can take over at
// any moment. What the user finally picks from is the value the printer
// REPORTED for each band, not the value that was planned, because the printer
// is the only witness to what was in effect.
//
// The setting is a float in the routine's own unit. The routine supplies the
// plan (the value per band position), the clamp, and the command that sets the
// value. Pure: no LVGL, no network.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace helix::tuning {

/// Two values closer than this are the same setting: every routine sends its
/// value rounded to 0.0001 or coarser.
inline constexpr float kSameValueEpsilon = 0.00005f;

[[nodiscard]] bool same_value(float a, float b);

/// One run of band positions the printer reported a single value for.
struct Band {
    int first = 0;      ///< first 1-based position
    int last = 0;       ///< last 1-based position
    float low = 0.0f;   ///< where @c first begins (a routine's own unit, e.g. Z)
    float high = 0.0f;  ///< where @c last ends
    float value = 0.0f; ///< the setting in effect
};

/// The value in effect per position, as reported by the printer.
class BandLog {
  public:
    /// Record that @p value was in effect while 1-based @p position (spanning
    /// @p low to @p high) printed. The latest report for a position wins.
    void record(int position, float low, float high, float value);
    void clear();
    bool empty() const {
        return entries_.empty();
    }
    /// Consecutive positions with the same value merged, lowest first.
    std::vector<Band> bands() const;
    /// Value reported for the highest recorded position.
    std::optional<float> last_value() const;
    /// Value reported for @p position, or nullopt when it never printed.
    std::optional<float> value_at(int position) const;

  private:
    struct Entry {
        int position;
        float low;
        float high;
        float value;
    };
    std::vector<Entry> entries_;
};

/// @p bands reduced to at most @p max rows by repeatedly merging the
/// neighbouring pair whose values differ least; the merged row keeps the value
/// of the taller part. Late nudges stay pickable, where truncating would drop them.
std::vector<Band> fit_bands(std::vector<Band> bands, size_t max);

/// What a routine's test print plans, band position by band position.
struct BandPlan {
    /// Positions that are bands, 1-based. A position past the last is the end
    /// of the test: nothing after it is a band.
    int positions = 0;
    /// The planned value at a 1-based position.
    std::function<float(int)> planned;
    /// Where a 1-based position begins and ends, recorded with its band.
    /// Empty records 0 for both.
    std::function<std::pair<float, float>(int)> extent;
};

/// How a routine's setting behaves in the session.
struct ValueRules {
    /// Bounds every value sent. Empty sends values as they are.
    std::function<float(float)> clamp;
    /// Send the first position's planned value the moment the print starts.
    /// A routine whose file readies the machine first (homing, a start macro
    /// that may set the value itself) waits for its first band instead.
    bool send_on_print_start = true;
};

/// The tuning run, as a state machine. The caller owns the printer; this owns
/// what the value should be and what was observed.
class BandedSession {
  public:
    enum class State : int {
        Idle = 0,     ///< nothing running
        Starting = 1, ///< file uploaded / print requested, not printing yet
        Printing = 2, ///< the test print is running
        Picking = 3,  ///< print over; the user chooses a band
        Done = 4,     ///< a result exists
    };
    enum class Mode : int {
        Ramp = 0,   ///< the value follows the plan at every new position
        Manual = 1, ///< the user took over; the value stays where they put it
    };

    /// Asks the caller to set the value on the printer.
    using SendValue = std::function<void(float)>;

    explicit BandedSession(SendValue send, ValueRules rules = {})
        : send_(std::move(send)), rules_(std::move(rules)) {}

    /// @p original is nullopt when the printer never reported one: the run
    /// then has nothing to restore.
    void start(BandPlan plan, std::optional<float> original);
    /// The value the printer holds changed before the run sent anything (a
    /// start macro set it): that is the original from now on. Ignored once the
    /// run has sent a value.
    void rebase_original(float value);
    /// The print reached "printing".
    void on_print_started();
    /// 1-based position now printing. 0 means not started yet; a position past
    /// the plan's last is the end of the test, and records nothing.
    void on_position(int position);
    /// The printer reported the value. On the last position the original coming
    /// back unasked is the end of the print restoring it, which can arrive in the
    /// same status frame as the end marker and ahead of it: it ends logging
    /// instead of overwriting the last band.
    void on_value_reported(float value);
    /// The print ended, by any route. With nothing observed the run is void.
    void on_print_ended();
    /// Nudge the value by @p delta from what was last asked for. Stops the ramp
    /// for the rest of the print. False (nothing sent) outside the print or once
    /// the test is done.
    bool nudge(float delta);
    /// Hold @p value for the rest of the print. Stops the ramp. False (nothing
    /// sent) outside the print or once the test is done.
    bool hold(float value);
    /// Pick one of bands(max). Returns false for an index out of range.
    bool pick_band(int index, size_t max = SIZE_MAX);
    /// Pick @p value as the result and send it. False outside Picking.
    bool pick_value(float value);
    /// Keep the value the test ended on (the end of the print may have restored
    /// the original, so it is sent again).
    void keep_current();
    /// The value keep_current() would apply.
    float ending_value() const;
    /// Abandon the run. Asks for the original back when the run changed it and
    /// produced no result.
    void abandon();

    State state() const {
        return state_;
    }
    Mode mode() const {
        return mode_;
    }
    int position() const {
        return position_;
    }
    /// The test reached its end: nothing more is a band, and nudges are moot.
    bool plan_done() const {
        return plan_done_;
    }
    /// Last value the printer reported, or the original before any report.
    float current_value() const {
        return current_;
    }
    /// What was last asked of the printer, or nullopt before the first send.
    std::optional<float> last_sent() const {
        return last_sent_;
    }
    std::optional<float> original() const {
        return original_;
    }
    std::optional<float> result() const {
        return result_;
    }
    const BandPlan& plan() const {
        return plan_;
    }
    std::vector<Band> bands(size_t max = SIZE_MAX) const {
        return fit_bands(log_.bands(), max);
    }
    std::optional<float> value_at(int position) const {
        return log_.value_at(position);
    }

  private:
    void send(float value);
    float planned(int position) const;
    void record(int position, float value);

    SendValue send_;
    ValueRules rules_;
    State state_ = State::Idle;
    Mode mode_ = Mode::Ramp;
    BandPlan plan_;
    BandLog log_;
    int position_ = 0;
    float current_ = 0.0f;
    std::optional<float> original_;
    std::optional<float> last_sent_;
    bool changed_ = false;
    bool plan_done_ = false;
    std::optional<float> result_;
};

} // namespace helix::tuning
