// SPDX-License-Identifier: GPL-3.0-or-later
#include "tip_forming_flow.h"

#include <spdlog/spdlog.h>

namespace helix::tip {

namespace {
constexpr const char* kLogTag = "[TipForm]";
}

TipFormRefusal tip_form_refusal(PrintState lifecycle, bool klippy_ready, bool tunable,
                                bool cutter_on, bool lane_has_filament, bool system_busy) {
    if (job_holds_machine(lifecycle)) {
        return TipFormRefusal::JobHoldsMachine;
    }
    if (!klippy_ready) {
        return TipFormRefusal::NotReady;
    }
    if (!tunable) {
        return TipFormRefusal::NoTipForming;
    }
    if (cutter_on) {
        return TipFormRefusal::CutterInUse;
    }
    if (!lane_has_filament) {
        return TipFormRefusal::NoLane;
    }
    if (system_busy) {
        return TipFormRefusal::SystemBusy;
    }
    return TipFormRefusal::Ok;
}

bool TipFormActions::empty() const {
    return !apply && !apply_loaded && form_tip < 0 && clear_slot < 0 && load_slot < 0 &&
           unload_slot < 0 && eject_slot < 0 && !save && !release_heat && !record;
}

TipFormFlow::TipFormFlow(TipFormSetup setup) : setup_(std::move(setup)), values_(setup_.first) {}

bool TipFormFlow::busy() const {
    switch (stage_) {
    case TipFormStage::Clearing:
    case TipFormStage::Loading:
    case TipFormStage::Forming:
    case TipFormStage::Ejecting:
        return true;
    default:
        return false;
    }
}

bool TipFormFlow::waiting() const {
    return busy() || stage_ == TipFormStage::Saving;
}

TipFormActions TipFormFlow::start_pass() {
    if (ended_ || (stage_ != TipFormStage::Setup && stage_ != TipFormStage::Result &&
                   stage_ != TipFormStage::Failed)) {
        return {};
    }
    confirm_from_ = stage_;
    stage_ = TipFormStage::Confirm;
    error_.clear();
    return {};
}

TipFormActions TipFormFlow::back() {
    if (stage_ == TipFormStage::Confirm) {
        stage_ = confirm_from_;
        pending_.reset();
    }
    return {};
}

TipFormActions TipFormFlow::refused(const std::string& why) {
    if (stage_ == TipFormStage::Confirm) {
        stage_ = confirm_from_;
        error_ = why;
        pending_.reset();
    }
    return {};
}

TipFormActions TipFormFlow::owed_restore() const {
    TipFormActions a;
    if (ended_) {
        return a;
    }
    a.apply_loaded = applied_ && !saved_;
    if (forced_form_tip_ && !(saved_ && saved_form_tip_on_)) {
        a.form_tip = 0;
    }
    return a;
}

TipFormActions TipFormFlow::confirmed(int loaded_slot) {
    if (ended_ || stage_ != TipFormStage::Confirm) {
        return {};
    }
    ran_op_ = true;
    if (pending_) {
        values_ = *pending_;
        pending_.reset();
    }
    if (loaded_slot >= 0 && loaded_slot != setup_.slot) {
        spdlog::info("{} Pass {}: clearing lane {} first", kLogTag, pass_ + 1, loaded_slot);
        stage_ = TipFormStage::Clearing;
        TipFormActions a;
        a.clear_slot = loaded_slot;
        return a;
    }
    TipFormActions a = begin_pass();
    if (loaded_slot == setup_.slot) {
        stage_ = TipFormStage::Forming;
        a.unload_slot = setup_.slot;
    } else {
        stage_ = TipFormStage::Loading;
        a.load_slot = setup_.slot;
    }
    return a;
}

TipFormActions TipFormFlow::begin_pass() {
    ++pass_;
    TipFormActions a;
    a.apply = true;
    applied_ = true;
    // Every pass: a firmware restart since the last one put form_tip back off.
    if (!setup_.form_tip_on) {
        a.form_tip = 1;
        forced_form_tip_ = true;
    }
    spdlog::info("{} Pass {} on lane {}", kLogTag, pass_, setup_.slot);
    return a;
}

void TipFormFlow::fail(const std::string& error) {
    error_ = error;
    stage_ = TipFormStage::Failed;
    spdlog::warn("{} Pass {} failed: {}", kLogTag, pass_, error);
}

TipFormActions TipFormFlow::op_finished(bool ok, const std::string& error) {
    if (!busy()) {
        return {};
    }
    if (leaving_) {
        return exit_actions();
    }
    if (!ok) {
        fail(error);
        return {};
    }
    TipFormActions a;
    switch (stage_) {
    case TipFormStage::Clearing:
        a = begin_pass();
        stage_ = TipFormStage::Loading;
        a.load_slot = setup_.slot;
        break;
    case TipFormStage::Loading:
        stage_ = TipFormStage::Forming;
        a.unload_slot = setup_.slot;
        break;
    case TipFormStage::Forming:
        stage_ = TipFormStage::Ejecting;
        a.eject_slot = setup_.slot;
        break;
    case TipFormStage::Ejecting:
        stage_ = TipFormStage::Judge;
        break;
    default:
        break;
    }
    return a;
}

TipFormActions TipFormFlow::judged(TipShape shape) {
    if (stage_ != TipFormStage::Judge) {
        return {};
    }
    shape_ = shape;
    adjustment_ = adjust(values_, shape, setup_.zones, setup_.print_temp_c, setup_.min_temp_c);
    stage_ = TipFormStage::Result;
    return {};
}

TipFormActions TipFormFlow::try_again() {
    if (stage_ != TipFormStage::Result) {
        return {};
    }
    TipFormActions a = start_pass();
    pending_ = adjustment_.next;
    return a;
}

TipFormActions TipFormFlow::save(bool turn_form_tip_on) {
    if (stage_ != TipFormStage::Result) {
        return {};
    }
    stage_ = TipFormStage::Saving;
    error_.clear();
    TipFormActions a;
    a.save = true;
    // The firmware runs what it saves from now on, a restart since the pass or not.
    a.apply = true;
    applied_ = true;
    a.save_form_tip_on = turn_form_tip_on && !setup_.form_tip_on;
    if (a.save_form_tip_on) {
        a.form_tip = 1;
        forced_form_tip_ = true;
    }
    saved_form_tip_on_ = a.save_form_tip_on;
    return a;
}

TipFormActions TipFormFlow::save_finished(bool ok, const std::string& error) {
    if (stage_ != TipFormStage::Saving) {
        return {};
    }
    if (!ok) {
        error_ = error;
        stage_ = TipFormStage::Result;
        saved_form_tip_on_ = false;
        return leaving_ ? exit_actions() : TipFormActions{};
    }
    saved_ = true;
    stage_ = TipFormStage::Saved;
    TipFormActions a = leaving_ ? exit_actions() : TipFormActions{};
    a.record = true;
    return a;
}

TipFormActions TipFormFlow::interrupted(const std::string& why, bool firmware_restarted) {
    // A save under way finishes on its own; save_finished() answers for it.
    if (ended_ || stage_ == TipFormStage::Saving) {
        return {};
    }
    if (leaving_) {
        return exit_actions();
    }
    TipFormActions a;
    if (firmware_restarted) {
        applied_ = false;
        forced_form_tip_ = false;
    } else {
        restore_into(a);
    }
    if (busy() || stage_ == TipFormStage::Confirm || stage_ == TipFormStage::Judge ||
        stage_ == TipFormStage::Result) {
        fail(why);
    }
    return a;
}

TipFormActions TipFormFlow::leave() {
    if (ended_) {
        return {};
    }
    if (waiting()) {
        leaving_ = true;
        return {};
    }
    return exit_actions();
}

TipFormActions TipFormFlow::abandon() {
    if (ended_) {
        return {};
    }
    if (stage_ == TipFormStage::Saving) {
        saved_ = true;
    }
    return exit_actions();
}

void TipFormFlow::restore_into(TipFormActions& a) {
    const TipFormActions owed = owed_restore();
    a.apply_loaded = a.apply_loaded || owed.apply_loaded;
    if (owed.form_tip == 0) {
        a.form_tip = 0;
    }
    applied_ = false;
    forced_form_tip_ = false;
}

TipFormActions TipFormFlow::exit_actions() {
    TipFormActions a;
    restore_into(a);
    a.release_heat = ran_op_;
    ended_ = true;
    stage_ = TipFormStage::Setup;
    return a;
}

} // namespace helix::tip
