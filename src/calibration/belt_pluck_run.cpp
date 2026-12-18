// SPDX-License-Identifier: GPL-3.0-or-later

#include "belt_pluck_run.h"

#include "pluck_engine.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

namespace helix::calibration {

PluckComparison compare_pluck_belts(float a_hz, float b_hz) {
    PluckComparison out;
    out.gap_hz = b_hz - a_hz;
    const float gap = std::fabs(out.gap_hz);
    if (gap <= kPluckMatchedHz) {
        out.verdict = BeltVerdict::MATCHED;
        return out;
    }
    out.verdict = gap <= kPluckCloseHz ? BeltVerdict::CLOSE : BeltVerdict::ADJUST;
    out.tighten = out.gap_hz > 0.0f ? PluckBelt::A : PluckBelt::B;
    out.confirm_first = gap > kPluckConfirmHz;
    return out;
}

BeltPluckRun::BeltPluckRun(float band_target_hz) : band_target_hz_(band_target_hz) {}

bool BeltPluckRun::push(const AccelBatch& batch, float sample_rate_hz) {
    if (rate_ <= 0.0f) {
        if (!(sample_rate_hz > 0.0f)) {
            return false;
        }
        rate_ = sample_rate_hz;
    }
    switch (snap_.phase) {
    case PluckPhase::QUIET: {
        if (!batch.contiguous()) {
            // Dropped samples: the quiet recording starts over.
            quiet_.clear();
            snap_.quiet_progress = 0.0f;
            return true;
        }
        quiet_.insert(quiet_.end(), batch.samples.begin(), batch.samples.end());
        const auto needed = static_cast<size_t>(kPluckQuietS * rate_);
        snap_.quiet_progress =
            std::min(1.0f, static_cast<float>(quiet_.size()) / static_cast<float>(needed));
        if (quiet_.size() >= needed) {
            finish_quiet();
        }
        return true;
    }
    case PluckPhase::TAPS:
    case PluckPhase::BELT_A:
    case PluckPhase::BELT_B: {
        // One batch can complete more than one window: take every event it holds,
        // so the chips keep up with the reading.
        bool changed = false;
        for (auto event = session_->push(batch); event; event = session_->push(AccelBatch{})) {
            if (snap_.phase == PluckPhase::TAPS) {
                if (!event->tap) {
                    continue;
                }
                snap_.taps_heard = static_cast<int>(session_->taps().size());
                changed = true;
                if (snap_.taps_heard >= kTapsNeeded) {
                    learn_taps();
                }
            } else if (snap_.phase == PluckPhase::BELT_A || snap_.phase == PluckPhase::BELT_B) {
                record(*event);
                changed = true;
            }
        }
        return changed;
    }
    case PluckPhase::COMPARE:
        return false;
    }
    return false;
}

void BeltPluckRun::finish_quiet() {
    session_ = std::make_unique<BeltListenSession>(band_target_hz_, rate_);
    session_->set_read_clock(read_clock_);
    if (!session_->learn_background(quiet_)) {
        // Shorter than one window cannot happen at kPluckQuietS; start over regardless.
        quiet_.clear();
        snap_.quiet_progress = 0.0f;
        session_.reset();
        return;
    }
    snap_.hum_hz = session_->hum();
    quiet_.clear();
    quiet_.shrink_to_fit();
    session_->set_collecting_taps(true);
    snap_.phase = PluckPhase::TAPS;
    spdlog::info("[BeltPluckRun] quiet learned at {:.1f} Hz, {} hum line(s)", rate_,
                 snap_.hum_hz.size());
}

void BeltPluckRun::learn_taps() {
    const ToolheadPrint print =
        learn_toolhead(session_->taps(), rate_, band_target_hz_, &session_->background());
    snap_.toolhead_learned = print.valid() || print.stiff();
    snap_.toolhead_stiff = print.stiff();
    if (print.valid()) {
        session_->set_toolhead(print);
    }
    spdlog::info("[BeltPluckRun] toolhead from {} tap(s): {} line(s), stiff {}",
                 session_->taps().size(), print.lines.size(), print.stiff());
    enter_belt(PluckBelt::A);
}

void BeltPluckRun::skip_taps() {
    if (snap_.phase != PluckPhase::TAPS) {
        return;
    }
    if (session_->taps().empty()) {
        enter_belt(PluckBelt::A);
    } else {
        learn_taps();
    }
}

void BeltPluckRun::enter_belt(PluckBelt belt) {
    session_->set_collecting_taps(false);
    session_->forget_plucks();
    events_.clear();
    snap_.spectrum_hz.clear();
    snap_.spectrum_level.clear();
    snap_.last_pluck_hz = 0.0f;
    const bool a = belt == PluckBelt::A;
    snap_.phase = a ? PluckPhase::BELT_A : PluckPhase::BELT_B;
    snap_.comparison.reset();
    session_->set_other_belt(a ? snap_.belt_b_hz : snap_.belt_a_hz);
    session_->set_last_reading(a ? snap_.belt_a_hz : snap_.belt_b_hz);
    refresh_reading();
}

bool BeltPluckRun::next() {
    const bool a = snap_.phase == PluckPhase::BELT_A;
    if ((!a && snap_.phase != PluckPhase::BELT_B) || snap_.reading.verdict != SeriesVerdict::GOOD) {
        return false;
    }
    (a ? snap_.belt_a_hz : snap_.belt_b_hz) = snap_.reading.frequency_hz;
    if (a && snap_.belt_b_hz <= 0.0f) {
        enter_belt(PluckBelt::B);
        return true;
    }
    snap_.phase = PluckPhase::COMPARE;
    snap_.comparison = compare_pluck_belts(snap_.belt_a_hz, snap_.belt_b_hz);
    return true;
}

void BeltPluckRun::repluck(PluckBelt belt) {
    if (!session_ || snap_.phase == PluckPhase::QUIET || snap_.phase == PluckPhase::TAPS) {
        return;
    }
    enter_belt(belt);
}

void BeltPluckRun::restart_belt() {
    if (snap_.phase == PluckPhase::BELT_A || snap_.phase == PluckPhase::BELT_B) {
        enter_belt(snap_.phase == PluckPhase::BELT_A ? PluckBelt::A : PluckBelt::B);
    }
}

void BeltPluckRun::record(const PluckEvent& event) {
    events_.push_back(event);
    const auto& window = session_->last_window();
    if (event.reject != PluckReject::CUT_SHORT && !window.empty()) {
        const FineSpectrum s =
            fine_spectrum(window, rate_, kPluckSpectrumLo * band_target_hz_,
                          kPluckSpectrumHi * band_target_hz_, kPluckSpectrumStepHz);
        const float top = s.empty() ? 0.0f : *std::max_element(s.power.begin(), s.power.end());
        snap_.spectrum_hz.clear();
        snap_.spectrum_level.clear();
        for (size_t i = 0; i < s.power.size() && top > 0.0f; ++i) {
            snap_.spectrum_hz.push_back(s.freq(i));
            snap_.spectrum_level.push_back(std::sqrt(s.power[i] / top));
        }
        snap_.last_pluck_hz = event.accepted ? event.frequency_hz : 0.0f;
    }
    refresh_reading();
}

void BeltPluckRun::refresh_reading() {
    snap_.reading = session_->reading();
    snap_.heard = events_.size();
    std::vector<PluckChip> chips;
    size_t accepted = 0;
    for (const auto& e : events_) {
        PluckChip chip;
        if (e.accepted) {
            const size_t k = accepted++;
            chip.frequency_hz = e.frequency_hz;
            const SeriesDrop drop =
                k < snap_.reading.drops.size() ? snap_.reading.drops[k] : SeriesDrop::NONE;
            chip.kind = drop == SeriesDrop::NONE      ? PluckChip::Kind::KEPT
                        : drop == SeriesDrop::EARLIER ? PluckChip::Kind::OLDER
                                                      : PluckChip::Kind::LEFT_OUT;
        } else if (e.reject == PluckReject::KNOCK) {
            chip.kind = PluckChip::Kind::KNOCK;
        } else if (e.reject == PluckReject::TOO_SOFT) {
            chip.kind = PluckChip::Kind::TOO_SOFT;
        } else {
            chip.kind = PluckChip::Kind::NO_TONE;
        }
        chips.push_back(chip);
    }
    if (chips.size() > kPluckChipsShown) {
        chips.erase(chips.begin(), chips.end() - static_cast<std::ptrdiff_t>(kPluckChipsShown));
    }
    snap_.chips = std::move(chips);
}

} // namespace helix::calibration
