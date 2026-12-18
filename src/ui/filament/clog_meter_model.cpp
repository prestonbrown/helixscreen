// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "clog_meter_model.h"

#include "ams_state.h"
#include "core/observer_factory.h"

namespace helix::ui {

ClogMeterFeed ams_clog_meter_feed() {
    auto& ams = AmsState::instance();
    const auto subjects = ams.clog_meter_subjects();
    return {
        subjects.mode,     subjects.value,       subjects.warning,           subjects.danger_pct,
        subjects.peak_pct, subjects.peak_lo_pct, ams.get_subjects_lifetime()};
}

ClogMeterModel::ClogMeterModel(Callback on_change, ClogMeterFeed feed)
    : on_change_(std::move(on_change)) {
    // Immediate observers: the callbacks below only move geometry and set
    // styles in the renderers, never observer lifecycle (#82).
    //
    // Each writes its own field and then republishes everything, so a renderer
    // always sees a whole sample. The observers fire once on registration, so
    // sample_ is fully populated by the time this returns — but on_change_ is
    // not called for those, because the renderer that owns this model is still
    // being constructed.
    auto lifetime = feed.lifetime;
    auto field = [this, lifetime](int ClogMeterSample::*member, lv_subject_t* subject) {
        return observe<int>(
            subject, this,
            [member](ClogMeterModel* self, int v) {
                self->sample_.*member = v;
                self->publish();
            },
            lifetime, Dispatch::Immediate);
    };

    mode_obs_ = field(&ClogMeterSample::mode, feed.mode);
    value_obs_ = field(&ClogMeterSample::value, feed.value);
    warning_obs_ = field(&ClogMeterSample::warning, feed.warning);
    danger_obs_ = field(&ClogMeterSample::danger_pct, feed.danger_pct);
    peak_obs_ = field(&ClogMeterSample::peak_pct, feed.peak_pct);
    if (feed.peak_lo_pct) {
        peak_lo_obs_ = field(&ClogMeterSample::peak_lo_pct, feed.peak_lo_pct);
    }

    ready_ = true;
}

ClogMeterModel::~ClogMeterModel() {
    // The observers are immediate, so nothing of this model waits in the queue.
    mode_obs_.reset();
    value_obs_.reset();
    warning_obs_.reset();
    danger_obs_.reset();
    peak_obs_.reset();
    peak_lo_obs_.reset();
}

void ClogMeterModel::publish() {
    if (ready_ && on_change_) {
        on_change_(sample_);
    }
}

} // namespace helix::ui
