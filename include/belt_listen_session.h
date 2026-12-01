// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "belt_capture.h"
#include "belt_stream_client.h"
#include "belt_tension_types.h"
#include "pluck_aggregator.h"
#include "pluck_engine.h"
#include "pluck_onsets.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <vector>

namespace helix::calibration {

// PluckReject lives in belt_capture.h - CaptureVerdict needs it too, and
// belt_capture.h has no reason to depend back on this header.

/// One resolved pluck. A refused one still carries its reason, so the screen can
/// say why rather than staying silent.
struct PluckEvent {
    float frequency_hz = 0.0f;
    float tone_db = 0.0f;  ///< F over the noise, when the window was read
    float twice_db = 0.0f; ///< 2F over the noise, when the window was read
    bool accepted = false;
    PluckReject reject = PluckReject::NONE;
    /// Collected as a toolhead tap (set_collecting_taps), not read.
    bool tap = false;
};

/**
 * @brief Turns a live sample stream into belt readings, one per pluck
 *
 * Pure over sample buffers: no sockets, no LVGL, no threads. Callers hand it
 * whatever AccelBatch arrives.
 *
 * A quiet recording comes first (learn_background): the noise every pluck is
 * judged against, the steady lines a fan or motor leaves, and the quiet band level
 * onsets are found against. Taps on the toolhead may follow (set_toolhead). Then
 * each onset in the stream gets one window, kSkipS after it and kWindowS long,
 * read by read_pluck.
 */
class BeltListenSession {
  public:
    /// After the onset, before the window: the strike itself.
    static constexpr float kSkipS = 0.03f;
    /// Ringing read per pluck. The background is learned for this length.
    static constexpr float kWindowS = 0.6f;
    /// Kept before an onset, for the capture writer's event.
    static constexpr float kPreS = 0.25f;

    /**
     * @param target_hz The tone the belt should ring at
     * @param sample_rate_hz Measured stream rate. Take it from
     *        BeltStreamClient::sample_rate_hz(), not from the configured rate -
     *        the reference machine is configured for 3200 Hz and delivers 3105.
     */
    BeltListenSession(float target_hz, float sample_rate_hz);

    /// Learn the background from a recording with nothing plucked, at least one
    /// window long. False if it was too short.
    bool learn_background(const std::vector<AccelSample>& quiet);
    [[nodiscard]] const PluckBackground& background() const {
        return background_;
    }
    /// Steady lines on the tone or twice it, loud enough to hide the belt.
    [[nodiscard]] std::vector<float> hum() const {
        return hum_near_tone(background_, target_hz_);
    }

    /// The toolhead's fingerprint, from taps (learn_toolhead).
    void set_toolhead(ToolheadPrint print) {
        toolhead_ = std::move(print);
    }

    /// While on, each event's window is kept as a toolhead tap (taps()) instead of
    /// being read as a pluck.
    void set_collecting_taps(bool on) {
        collecting_taps_ = on;
    }
    [[nodiscard]] const std::vector<std::vector<AccelSample>>& taps() const {
        return taps_;
    }
    /// A clock in nanoseconds; each pluck read is timed with it (take_read_ms()).
    using ReadClock = std::function<uint64_t()>;
    void set_read_clock(ReadClock clock) {
        read_clock_ = std::move(clock);
    }
    /// The time each read_pluck took since the last call, by the read clock; empty
    /// without one. Learning the background or the toolhead is never in it.
    std::vector<double> take_read_ms() {
        std::vector<double> out;
        out.swap(read_ms_);
        return out;
    }

    /// The window of the last pluck read, for a display spectrum; empty before one.
    [[nodiscard]] const std::vector<AccelSample>& last_window() const {
        return last_window_;
    }

    /// This belt's last reading, 0 for none: it settles a tone against its octave when
    /// one pluck can't. The session's own reading takes over once there is one.
    void set_last_reading(float frequency_hz) {
        last_reading_hz_ = frequency_hz;
    }
    /// The other belt's reading, 0 for none: a pluck on it, away from this belt's
    /// plucks, is that belt ringing along.
    void set_other_belt(float frequency_hz) {
        aggregator_.set_other_belt(frequency_hz);
    }

    /// Accepted plucks whose pull sets the knock gap, before it follows them...
    static constexpr size_t kGapMinPlucks = 5;
    /// ...and how far over their median gap (tone over its pull) it then sits, never
    /// under kPullGapDb: on a printer whose plucks pull weakly, a pluck whose pull is a
    /// little further under its tone than kPullGapDb is still a pluck. Only gaps within
    /// kPullGapDb are counted, so the gap cannot creep up on knocks.
    static constexpr float kGapOverMedianDb = 8.0f;
    /// The knock gap read_pluck is given now.
    [[nodiscard]] float pull_gap_db() const;

    /**
     * @brief Consume a batch
     * @return the event, if this batch completed a pluck's window; nullopt otherwise
     *
     * A batch with nonzero errors or overflows breaks the stream: klippy dropped
     * samples, so no window across the gap is a real ring-down. The stream starts
     * over after it, and a pluck whose window it cut is never read.
     */
    std::optional<PluckEvent> push(const AccelBatch& batch);

    [[nodiscard]] size_t accepted_count() const;
    [[nodiscard]] size_t rejected_count() const;
    /// The belt's reading from the plucks accepted so far (PluckAggregator).
    [[nodiscard]] SeriesReading reading() const {
        return aggregator_.reading();
    }

    /**
     * @brief Is reading() safe to hand on as this belt's answer?
     *
     * The rule lives here rather than in a panel because a UI binding is not an
     * enforcement point: `ctl click` sends LV_EVENT_CLICKED with no disabled check.
     */
    [[nodiscard]] bool may_advance() const {
        return reading().verdict == SeriesVerdict::GOOD;
    }

    /// Forget the plucks, readings and any pluck not yet read; keep listening: the
    /// stream and its onsets go on.
    void forget_plucks();
    /// Forget the plucks and the stream too.
    void reset();

  private:
    [[nodiscard]] size_t window_samples() const;
    PluckEvent resolve(uint64_t onset, bool cut_short);

    float target_hz_;
    float sample_rate_hz_;
    PluckOnsets onsets_;
    PluckBackground background_;
    ToolheadPrint toolhead_;
    PluckAggregator aggregator_;
    /// Recent samples; buffer_[0] is stream sample buffer_start_.
    std::deque<AccelSample> buffer_;
    uint64_t buffer_start_ = 0;
    /// Onsets whose window has not arrived yet, oldest first.
    std::deque<uint64_t> pending_;
    /// Resolved events not handed out yet: push() returns one per call.
    std::deque<PluckEvent> ready_;
    size_t rejected_ = 0;
    float last_reading_hz_ = 0.0f;
    bool collecting_taps_ = false;
    ReadClock read_clock_;
    std::vector<double> read_ms_;
    std::vector<std::vector<AccelSample>> taps_;
    std::vector<AccelSample> last_window_;
    /// Tone over its pull, of each accepted pluck whose pull stands within kPullGapDb.
    std::vector<float> gaps_;

    /// Writes every resolved event to HELIX_BELT_CAPTURE_DIR when set;
    /// every method is a no-op otherwise. See belt_capture.h.
    BeltCaptureWriter capture_;
};

} // namespace helix::calibration
