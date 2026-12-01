// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "belt_listen_session.h"
#include "belt_stream_client.h"
#include "belt_tension_types.h"
#include "pluck_aggregator.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <vector>

/**
 * @file belt_pluck_run.h
 * @brief The pluck flow of Belt Tension: quiet, taps, belt A, belt B, compare
 *
 * Pure over sample batches: no LVGL, no sockets, no threads. The view hands it every
 * batch the stream delivers and the buttons' choices, and draws its snapshot().
 *
 * The quiet recording teaches the background and the onset level; taps (optional)
 * teach the toolhead's own lines; each belt is then plucked until its series reads
 * (PluckAggregator). The two readings are compared as a pair: matched belts ring at
 * the same pitch, wherever along the belt both are plucked.
 */

namespace helix::calibration {

/// The band read_pluck looks for a belt's tone in is this × [kToneBandLo, kToneBandHi]:
/// about 60 to 165 Hz, around a Voron's 110 Hz at a 150 mm span. It bounds the search;
/// it is never shown as a goal.
inline constexpr float kPluckBandTargetHz = 110.0f;
/// Seconds of quiet recorded before listening.
inline constexpr float kPluckQuietS = 3.0f;
/// Laps the belts run before a pluck: one is enough to spread an adjustment around the loop.
inline constexpr int kPluckSettleLaps = 1;
/// Two belts this close (Hz) are matched...
inline constexpr float kPluckMatchedHz = 1.0f;
/// ...and this close, close.
inline constexpr float kPluckCloseHz = 3.0f;
/// Wider than this, a gap is confirmed by plucking both again before any turn.
inline constexpr float kPluckConfirmHz = 8.0f;
/// Plucks shown as chips, the latest last.
inline constexpr size_t kPluckChipsShown = 8;
/// The display spectrum spans this × the band target: the tone and twice it.
inline constexpr float kPluckSpectrumLo = 0.4f;
inline constexpr float kPluckSpectrumHi = 1.8f;
/// Its step, in Hz: coarse enough to draw, fine enough to show the peak.
inline constexpr float kPluckSpectrumStepHz = 0.5f;

enum class PluckPhase { QUIET, TAPS, BELT_A, BELT_B, COMPARE };
enum class PluckBelt { A, B };

/// One pluck as the screen shows it.
struct PluckChip {
    enum class Kind {
        KEPT,     ///< part of the belt's reading
        OLDER,    ///< agrees, but later plucks make the reading (SeriesDrop::EARLIER)
        LEFT_OUT, ///< read clearly, but far from the rest (any other SeriesDrop)
        KNOCK,
        TOO_SOFT,
        NO_TONE, ///< no belt tone in it, or the next pluck cut it short
    };
    Kind kind = Kind::KEPT;
    float frequency_hz = 0.0f; ///< for KEPT and LEFT_OUT
};

/// The pair: which belt to tighten to bring them together.
struct PluckComparison {
    float gap_hz = 0.0f; ///< B minus A
    BeltVerdict verdict = BeltVerdict::ADJUST;
    /// The lower belt, the one to tighten; nullopt when matched.
    std::optional<PluckBelt> tighten;
    /// Wider than kPluckConfirmHz: pluck both again before turning anything.
    bool confirm_first = false;
};
PluckComparison compare_pluck_belts(float a_hz, float b_hz);

struct PluckRunSnapshot {
    PluckPhase phase = PluckPhase::QUIET;
    float quiet_progress = 0.0f; ///< 0 to 1
    int taps_heard = 0;
    /// The taps taught a fingerprint, or the toolhead rang nothing (stiff).
    bool toolhead_learned = false;
    bool toolhead_stiff = false;
    /// Steady lines on the tone band or twice it (a fan), from the quiet recording.
    std::vector<float> hum_hz;
    /// The belt being plucked: its series and its plucks.
    SeriesReading reading;
    size_t heard = 0;
    std::vector<PluckChip> chips;
    /// The last pluck read: its spectrum (each step's amplitude, 0 to 1 of the
    /// tallest) and its reading, 0 when it gave none.
    std::vector<float> spectrum_hz;
    std::vector<float> spectrum_level;
    float last_pluck_hz = 0.0f;
    /// Each belt's reading once it has one, 0 before.
    float belt_a_hz = 0.0f;
    float belt_b_hz = 0.0f;
    std::optional<PluckComparison> comparison;
};

class BeltPluckRun {
  public:
    explicit BeltPluckRun(float band_target_hz = kPluckBandTargetHz);

    /**
     * @brief Consume a batch at the stream's measured rate
     * @return true when the snapshot changed
     */
    bool push(const AccelBatch& batch, float sample_rate_hz);

    /// Times each pluck read (BeltListenSession::set_read_clock).
    void set_read_clock(BeltListenSession::ReadClock clock) {
        read_clock_ = std::move(clock);
        if (session_) {
            session_->set_read_clock(read_clock_);
        }
    }
    /// The time each pluck read took since the last call; never the quiet or the taps.
    std::vector<double> take_read_ms() {
        return session_ ? session_->take_read_ms() : std::vector<double>{};
    }

    /// Taps: go on to belt A with what the taps taught (nothing, if none).
    void skip_taps();
    /// Belt A to belt B, or belt B to compare: only once the belt has a reading.
    bool next();
    /// From compare (or a belt), pluck that belt again; the other's reading stays.
    void repluck(PluckBelt belt);
    /// Forget the plucks of the belt being plucked.
    void restart_belt();

    [[nodiscard]] const PluckRunSnapshot& snapshot() const {
        return snap_;
    }
    [[nodiscard]] float sample_rate_hz() const {
        return rate_;
    }

  private:
    void finish_quiet();
    void learn_taps();
    void enter_belt(PluckBelt belt);
    void record(const PluckEvent& event);
    void refresh_reading();

    float band_target_hz_;
    float rate_ = 0.0f;
    std::vector<AccelSample> quiet_;
    std::unique_ptr<BeltListenSession> session_;
    BeltListenSession::ReadClock read_clock_;
    PluckRunSnapshot snap_;
    /// Every event of the belt being plucked, in order.
    std::vector<PluckEvent> events_;
};

} // namespace helix::calibration
