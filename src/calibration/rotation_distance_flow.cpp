// SPDX-License-Identifier: GPL-3.0-or-later

#include "rotation_distance_flow.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <utility>

namespace helix::rotation_distance {

std::string measured_extrude_gcode(double mm) {
    // M400 holds the reply until the filament has moved, not just been queued.
    return fmt::format("SAVE_GCODE_STATE NAME=helix_rotation_distance\n"
                       "M83\nM220 S100\nM221 S100\nG1 E{:g} F{}\nM400\n"
                       "RESTORE_GCODE_STATE NAME=helix_rotation_distance",
                       mm, kMeasureSpeedMmMin);
}

Flow::Flow(Params params) : params_(std::move(params)) {}

void Flow::set_live_distance(double rotation_distance) {
    live_command_known_ = live_command_known_ || rotation_distance > 0.0;
    // Once filament has moved, the pass belongs to the value it moved under.
    if (rotation_distance > 0.0 && (stage_ == Stage::Heating || stage_ == Stage::Mark)) {
        params_.drive.rotation_distance = rotation_distance;
    }
}

void Flow::send(Actions& a, std::string gcode) {
    in_flight_ = ++last_command_;
    a.gcode = std::move(gcode);
    a.command_id = in_flight_;
}

void Flow::release_heater(Actions& a) {
    // Unreachable, the off would be lost: the hold stays and reachable() sends it.
    if (holds_heater_ && !unreachable_) {
        a.heater_target_c = 0;
        holds_heater_ = false;
    }
}

Actions Flow::end(EndReason reason) {
    if (stage_ == Stage::Ended) {
        return {};
    }
    Actions a;
    release_heater(a);
    stage_ = Stage::Ended;
    end_reason_ = reason;
    in_flight_ = 0;
    return a;
}

Actions Flow::heat(TimePoint now) {
    stage_ = Stage::Heating;
    since_ = now;
    target_seen_ = false;
    holds_heater_ = true;
    result_ = {};
    matches_.clear();
    save_outcome_ = SaveOutcome::None;
    gear_saved_ = false;
    extruded_mm_ = 0.0;
    requested_mm_ = 0.0;
    mark_mm_ = 0.0;
    remaining_mm_ = 0.0;
    far_off_repeated_ = false;
    Actions a;
    a.heater_target_c = params_.target_c;
    return a;
}

Actions Flow::start(TimePoint now) {
    return stage_ == Stage::Setup ? heat(now) : Actions{};
}

double Flow::prime_mm() const {
    return std::min<double>(kPrimeMm, params_.drive.max_extrude_mm);
}

Actions Flow::prime(TimePoint now) {
    Actions a;
    if (stage_ == Stage::Mark && !busy()) {
        since_ = now;
        send(a, fmt::format("SAVE_GCODE_STATE NAME=helix_rotation_distance\n"
                            "M83\nG1 E{:g} F{}\nM400\n"
                            "RESTORE_GCODE_STATE NAME=helix_rotation_distance",
                            prime_mm(), kPrimeSpeedMmMin));
    }
    return a;
}

double Flow::extruding_mm(TimePoint now) const {
    if (stage_ != Stage::Extruding || !busy()) {
        return extruded_mm_;
    }
    const double s = std::chrono::duration<double>(now - since_).count();
    return extruded_mm_ + std::clamp(s * kMeasureSpeedMmMin / 60.0, 0.0, chunk_mm_);
}

Actions Flow::next_chunk() {
    chunk_mm_ = std::min({kChunkMm, params_.drive.max_extrude_mm, requested_mm_ - extruded_mm_});
    Actions a;
    send(a, measured_extrude_gcode(chunk_mm_));
    return a;
}

void Flow::set_mark(double mark_mm, TimePoint now) {
    if (stage_ == Stage::Mark) {
        mark_mm_ = mark_mm;
        since_ = now;
    }
}

Actions Flow::extrude(TimePoint now) {
    const double length = planned_mm();
    if (stage_ != Stage::Mark || busy() || !(length > 0.0)) {
        return {};
    }
    stage_ = Stage::Extruding;
    since_ = now;
    requested_mm_ = length;
    extruded_mm_ = 0.0;
    return next_chunk();
}

Actions Flow::command_finished(uint32_t command_id, bool ok, TimePoint now) {
    if (command_id == 0 || command_id != in_flight_) {
        return {};
    }
    in_flight_ = 0;
    since_ = now;
    if (stage_ != Stage::Extruding) {
        // A refused prime leaves the user on the same page to try again.
        return {};
    }
    if (!ok) {
        return end(EndReason::Refused);
    }
    extruded_mm_ += chunk_mm_;
    // Under Klipper's smallest step, so a rounding crumb is never sent.
    if (requested_mm_ - extruded_mm_ > 1e-3) {
        return next_chunk();
    }
    stage_ = Stage::Measure;
    Actions a;
    release_heater(a);
    return a;
}

Actions Flow::command_lost(uint32_t command_id) {
    return command_id != 0 && command_id == in_flight_ ? unreachable() : Actions{};
}

Actions Flow::measured(double remaining_mm) {
    if (stage_ != Stage::Measure) {
        return {};
    }
    // Nothing left to measure: the mark is at or past the point, so how far is unknown.
    if (!(remaining_mm > 0.0)) {
        return mark_gone();
    }
    remaining_mm_ = remaining_mm;
    work_out();
    stage_ = Stage::Result;
    return {};
}

void Flow::work_out() {
    result_ = evaluate(params_.drive, requested_mm_, mark_mm_, remaining_mm_, coarse_);
    matches_ = gear_matches(params_.drive, result_);
    far_off_repeated_ =
        result_.verdict == Verdict::GearSuspect && last_far_off_ > 0.0 &&
        std::fabs(result_.mm_per_motor_turn / last_far_off_ - 1.0) * 100.0 <= kRepeatPercent;
}

void Flow::correct_mark(double mark_mm) {
    if (stage_ == Stage::Result && remaining_mm_ > 0.0) {
        mark_mm_ = mark_mm;
        save_outcome_ = SaveOutcome::None;
        work_out();
    }
}

Actions Flow::mark_gone() {
    if (stage_ != Stage::Measure) {
        return {};
    }
    result_ = rotation_distance::mark_gone(requested_mm_);
    matches_.clear();
    remaining_mm_ = 0.0;
    far_off_repeated_ = false;
    stage_ = Stage::Result;
    return {};
}

void Flow::edit_measurement() {
    if (stage_ == Stage::Result) {
        stage_ = Stage::Measure;
        save_outcome_ = SaveOutcome::None;
    }
}

Actions Flow::save() {
    // A gearing no known extruder explains can still be saved as a distance, since the formula
    // makes the extrusion right whatever the ratio claims. One pass that far off is more
    // likely a wrong reading, so it takes a second that agrees.
    const bool allowed =
        stage_ == Stage::Result &&
        (result_.verdict == Verdict::Trim ||
         (result_.verdict == Verdict::GearSuspect && matches_.empty() && far_off_repeated_));
    if (!allowed) {
        return {};
    }
    gear_saved_ = result_.verdict == Verdict::GearSuspect;
    saving_ = params_.drive;
    saving_->rotation_distance = result_.rotation_distance;
    stage_ = Stage::Saving;
    Actions a;
    a.save_distance = result_.rotation_distance;
    return a;
}

Actions Flow::show_gears() {
    if (stage_ == Stage::Result && !matches_.empty()) {
        stage_ = Stage::Gear;
    }
    return {};
}

Actions Flow::back_to_result() {
    if (stage_ == Stage::Gear) {
        stage_ = Stage::Result;
    }
    return {};
}

Actions Flow::no_match() {
    if (stage_ == Stage::Gear) {
        matches_.clear();
        stage_ = Stage::Result;
    }
    return {};
}

Actions Flow::save_gear(size_t index) {
    if (stage_ != Stage::Gear || index >= matches_.size()) {
        return {};
    }
    const GearMatch& match = matches_[index];
    gear_saved_ = true;
    saving_ = params_.drive;
    saving_->rotation_distance = match.rotation_distance;
    saving_->gear_text = match.gear_text;
    saving_->gear_ratio = match.rotation_distance / result_.mm_per_motor_turn;
    stage_ = Stage::Saving;
    Actions a;
    a.save_gear = match;
    return a;
}

Actions Flow::saved(SaveOutcome outcome) {
    if (stage_ != Stage::Saving || !saving_) {
        return {};
    }
    save_outcome_ = outcome;
    if (outcome == SaveOutcome::Failed) {
        // The measurement still stands; the result page offers the save again.
        gear_saved_ = false;
        stage_ = Stage::Result;
    } else {
        if (outcome == SaveOutcome::Applied) {
            params_.drive = *saving_;
        }
        stage_ = Stage::Saved;
    }
    saving_.reset();
    return {};
}

Actions Flow::again(TimePoint now) {
    if (stage_ != Stage::Result && stage_ != Stage::Gear && stage_ != Stage::Saved) {
        return {};
    }
    last_far_off_ = stage_ != Stage::Saved && result_.verdict == Verdict::GearSuspect
                        ? result_.mm_per_motor_turn
                        : 0.0;
    coarse_ = stage_ == Stage::Result && result_.verdict == Verdict::MarkGone;
    return heat(now);
}

Actions Flow::cancel() {
    return live() ? end(EndReason::Canceled) : Actions{};
}

Actions Flow::temperature(int current_c, int target_c, TimePoint now) {
    if (!holds_heater_ || unreachable_) {
        return {};
    }
    const bool ours = std::abs(target_c - params_.target_c) <= kForeignToleranceC;
    if (!live()) {
        // A run that ended out of reach still owes the off, but only to its own target:
        // Klipper may have restarted, or someone else heated for their own reasons.
        Actions a;
        if (now - since_ >= kReconnectSettle) {
            if (ours) {
                release_heater(a);
            }
            holds_heater_ = false;
        }
        return a;
    }
    if (ours) {
        target_seen_ = true;
    } else if (target_seen_) {
        // Whoever changed the target owns the heater now.
        holds_heater_ = false;
        return end(EndReason::ForeignTarget);
    }
    if (stage_ == Stage::Heating && target_seen_ && current_c >= params_.target_c - kReachMarginC) {
        stage_ = Stage::Mark;
        since_ = now;
    }
    return {};
}

Actions Flow::job_started() {
    if (!live()) {
        return {};
    }
    // The heater is the job's from here.
    holds_heater_ = false;
    return end(EndReason::JobStarted);
}

Actions Flow::tool_changed() {
    // Once the filament is measured, the result belongs to its own extruder's section.
    const bool feeding =
        stage_ == Stage::Heating || stage_ == Stage::Mark || stage_ == Stage::Extruding;
    return feeding ? end(EndReason::ToolChanged) : Actions{};
}

Actions Flow::unreachable() {
    unreachable_ = true;
    // Whether a command in flight finished is not knowable, so its length is not either.
    if (live() && busy()) {
        return end(EndReason::Interrupted);
    }
    return {};
}

void Flow::reachable(bool job_holds_machine, TimePoint now) {
    if (!unreachable_) {
        return;
    }
    unreachable_ = false;
    since_ = now;
    if (job_holds_machine) {
        holds_heater_ = false;
    }
}

Actions Flow::tick(TimePoint now) {
    if (unreachable_) {
        return {};
    }
    if (stage_ == Stage::Heating && now - since_ >= kHeatTimeout) {
        return end(EndReason::Timeout);
    }
    if (stage_ == Stage::Mark && !busy() && now - since_ >= kMarkIdleTimeout) {
        return end(EndReason::Timeout);
    }
    return {};
}

} // namespace helix::rotation_distance
