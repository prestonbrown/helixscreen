// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_eta_estimator.h"

#include <algorithm>
#include <cmath>

namespace helix {

void PrintEtaEstimator::reset() {
    smoothed_remaining_ = 0.0;
    has_smoothed_ = false;
    last_duration_s_ = 0;
    countdown_anchor_duration_s_ = 0;
    countdown_anchor_fraction_ = 0.0;
    excluded_share_ = 0.0;
    prior_excluded_share_ = 0.0;
    anchor_progress_pct_ = 0.0;
    anchor_duration_s_ = 0;
    anchor_file_fraction_ = -1.0;
    seen_progress_ = false;
}

void PrintEtaEstimator::note_excluded_share(const PrintEtaInputs& in, double pct) {
    const double share = std::clamp(in.excluded_share, 0.0, 1.0);
    if (share == excluded_share_) {
        return;
    }
    prior_excluded_share_ = excluded_share_;
    excluded_share_ = share;
    if (!seen_progress_) {
        // First sight of this print, mid-way through after a start or a
        // reconnect: when the parts were excluded is unknown, so the exclusion
        // is taken to cover the whole observed rate rather than rescale it.
        anchor_progress_pct_ = 0.0;
        anchor_duration_s_ = 0;
        anchor_file_fraction_ = -1.0;
    } else {
        anchor_progress_pct_ = pct;
        anchor_duration_s_ = in.print_duration_s;
        anchor_file_fraction_ = in.file_fraction;
    }
    // The work left just changed size. Smoothing toward the new answer would
    // leave the old one on screen for minutes after the user excluded a part,
    // so the countdown starts over from the new answer.
    has_smoothed_ = false;
}

double PrintEtaEstimator::progress_fraction(const PrintEtaInputs& in) {
    return in.progress_fraction >= 0.0 ? std::min(in.progress_fraction, 1.0)
                                       : in.progress_pct / 100.0;
}

double PrintEtaEstimator::seconds_left_at_rate(const PrintEtaInputs& in, double pct_now,
                                               int mark_duration_s, double mark_pct,
                                               double mark_file_fraction) {
    // Taking the preparation out needs progress on one scale at both ends, and
    // only the byte position is: display_status reads bytes while M73 has
    // lapsed and the slicer's time percent once it is fresh. Klipper never
    // winds print_duration back within one job, so a clock below the end of
    // preparation is a sample from another job and gets no offset.
    const double printed_pct = (mark_file_fraction - in.prep_file_fraction) * 100.0;
    if (in.prep_clock_s > 0 && mark_duration_s >= in.prep_clock_s && in.prep_file_fraction >= 0.0 &&
        mark_file_fraction >= 0.0 && in.file_fraction >= 0.0 && printed_pct >= kMinPrintedSpanPct) {
        const double file_pct_now = std::min(in.file_fraction, 1.0) * 100.0;
        return (mark_duration_s - in.prep_clock_s) / printed_pct * (100.0 - file_pct_now);
    }
    return mark_duration_s / mark_pct * (100.0 - pct_now);
}

double PrintEtaEstimator::rate_remaining(const PrintEtaInputs& in, double pct) const {
    const double whole_rate_remaining =
        seconds_left_at_rate(in, pct, in.print_duration_s, pct, in.file_fraction);

    // Nothing excluded, or excluded before any progress was made: every second
    // observed was spent on the work that is still left, so the rate stands.
    if (excluded_share_ <= 0.0 || anchor_progress_pct_ < 1.0) {
        return whole_rate_remaining;
    }

    // The rate before the exclusion was set by more work than is left now.
    // Excluding two of four equal parts halves the work per percent of file.
    const double prior_kept = 1.0 - prior_excluded_share_;
    const double kept_ratio = prior_kept > 0.0 ? (1.0 - excluded_share_) / prior_kept : 0.0;
    const double before = seconds_left_at_rate(in, pct, anchor_duration_s_, anchor_progress_pct_,
                                               anchor_file_fraction_) *
                          kept_ratio;

    const double since_pct = pct - anchor_progress_pct_;
    const int since_s = in.print_duration_s - anchor_duration_s_;
    if (since_pct <= 0.0 || since_s <= 0) {
        return before;
    }

    // Since the exclusion the printer has shown its real rate for the work that
    // is left. It takes over as that sample grows, which also corrects a share
    // that over- or under-states the excluded objects' real cost.
    const double after = since_s / since_pct * (100.0 - pct);
    const double after_weight = std::min(1.0, since_pct / kSettleAfterExclusionPct);
    return after_weight * after + (1.0 - after_weight) * before;
}

int PrintEtaEstimator::remaining_seconds(const PrintEtaInputs& in) {
    const double fraction = progress_fraction(in);
    const double pct = fraction * 100.0;
    note_excluded_share(in, pct);
    if (pct >= 1.0) {
        seen_progress_ = true;
    }
    const double kept = 1.0 - excluded_share_;
    const double slicer_job_s = in.slicer_estimate_s * kept;

    // Still preparing: what is left is the rest of the prep plus the whole job.
    // Below 1% is still preparing: the file's header and thumbnails put byte
    // progress a little above zero before the first move prints.
    if (pct < 1.0 && in.preprint_remaining_s > 0 && in.slicer_estimate_s > 0) {
        return in.preprint_remaining_s + whole_seconds(slicer_job_s);
    }

    if (pct >= 100.0) {
        return 0;
    }

    if (pct < 1.0) {
        return kNoEstimate;
    }

    double raw_remaining = 0.0;
    if (pct < 5.0 && in.slicer_estimate_s > 0) {
        // Too early to extrapolate: a handful of seconds against a whole job
        // turns any rate estimate into noise, so the slicer's number stands alone.
        raw_remaining = slicer_job_s * (1.0 - fraction);
    } else if (in.print_duration_s > 0) {
        raw_remaining = rate_remaining(in, pct);

        // Early on, damp the extrapolation toward the slicer's estimate. The
        // weight falls to zero at kBlendBelowPct, so the two agree at the
        // handover and the number does not jump as the blend switches off.
        if (pct < kBlendBelowPct && in.slicer_estimate_s > 0) {
            const double slicer_weight = (kBlendBelowPct - pct) / kBlendBelowPct;
            const double slicer_remaining = slicer_job_s * (1.0 - fraction);
            raw_remaining =
                slicer_weight * slicer_remaining + (1.0 - slicer_weight) * raw_remaining;
        }
    } else if (in.slicer_estimate_s > 0) {
        // Printing has not started clocking yet, so there is no rate to observe.
        return whole_seconds(slicer_job_s * (1.0 - fraction));
    } else {
        return kNoEstimate;
    }

    if (in.print_duration_s <= 0) {
        return whole_seconds(raw_remaining);
    }
    return whole_seconds(smooth(raw_remaining, in.print_duration_s, fraction));
}

int PrintEtaEstimator::whole_seconds(double seconds) {
    // Whole seconds, rounded down. The tolerance keeps an exact quotient that
    // binary fractions miss by a hair (600 * 0.2 / 0.8) from losing a second.
    return static_cast<int>(seconds + 1e-6);
}

double PrintEtaEstimator::smooth(double raw_remaining, int duration_s, double fraction) {
    if (!has_smoothed_ || duration_s < last_duration_s_) {
        smoothed_remaining_ = raw_remaining;
        has_smoothed_ = true;
        last_duration_s_ = duration_s;
        countdown_anchor_duration_s_ = duration_s;
        countdown_anchor_fraction_ = fraction;
        return smoothed_remaining_;
    }

    // Between progress reports nothing new is known about the rate, so the
    // estimate counts down with the print clock. print_duration stands still
    // while paused, so a pause holds the number without a special case.
    smoothed_remaining_ -= duration_s - last_duration_s_;
    last_duration_s_ = duration_s;

    // Progress moved: the extrapolation is fresh evidence. Pull toward it by
    // how much print time it covers, so the answer follows a real change of
    // pace within a few kSmoothingSeconds whether progress arrives four times a
    // second or once a minute.
    if (fraction != countdown_anchor_fraction_ && duration_s > countdown_anchor_duration_s_) {
        const double weight =
            1.0 - std::exp(-(duration_s - countdown_anchor_duration_s_) / kSmoothingSeconds);
        smoothed_remaining_ += weight * (raw_remaining - smoothed_remaining_);
        countdown_anchor_duration_s_ = duration_s;
        countdown_anchor_fraction_ = fraction;
    }

    // A stall that outlasts the estimate (a long tool change or reheat near
    // the end) keeps the print clock running while progress stands still, and
    // the countdown alone would read 0:00 with work left. The extrapolation
    // grows during a stall, so half of it keeps a number on the screen until
    // progress moves and the correction above takes over. In steady printing
    // this floor sits far below the countdown and never binds.
    smoothed_remaining_ = std::max(smoothed_remaining_, 0.5 * raw_remaining);
    return smoothed_remaining_;
}

} // namespace helix
