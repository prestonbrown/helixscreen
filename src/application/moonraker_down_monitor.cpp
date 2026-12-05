// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "moonraker_down_monitor.h"

#include "moonraker_service.h"

#include <spdlog/spdlog.h>

namespace helix {

using moonraker_liveness::Verdict;

namespace {

bool is_down_verdict(Verdict v) {
    return v == Verdict::NotRunning || v == Verdict::NotRunningRemote;
}

} // namespace

MoonrakerDownMonitor::MoonrakerDownMonitor(ProbeFactory make_probe, Submit submit, Present present)
    : make_probe_(std::move(make_probe)), submit_(std::move(submit)), present_(std::move(present)) {
}

MoonrakerDownMonitor::~MoonrakerDownMonitor() {
    lifetime_.invalidate();
    moonraker_liveness::set_current_verdict(Verdict::Unknown);
}

void MoonrakerDownMonitor::step(ConnectionState state, uint32_t now_ms) {
    last_state_ = state;
    if (state == ConnectionState::CONNECTED) {
        if (down_) {
            spdlog::info("[MoonrakerDownMonitor] Connected after {}ms down",
                         now_ms - down_since_ms_);
        }
        down_ = false;
        probed_ = false;
        candidate_ = Verdict::Unknown;
        candidate_count_ = 0;
        moonraker_liveness::clear_prompt_closed();
        if (verdict_ != Verdict::Unknown) {
            apply(Verdict::Unknown, state);
        }
        return;
    }
    if (!down_) {
        down_ = true;
        down_since_ms_ = now_ms;
        return;
    }
    if (probe_in_flight_ || now_ms - down_since_ms_ < kProbeAfterMs) {
        return;
    }
    if (probed_ && now_ms - last_probe_ms_ < kProbeIntervalMs) {
        return;
    }
    probed_ = true;
    last_probe_ms_ = now_ms;
    probe_in_flight_ = true;
    auto done = lifetime_.bg_cb("MoonrakerDownMonitor::probe",
                                [this](moonraker_liveness::Evidence evidence) {
                                    probe_in_flight_ = false;
                                    if (!down_) {
                                        return; // reconnected while the probe ran
                                    }
                                    on_probe(moonraker_liveness::classify(evidence));
                                });
    submit_([probe = make_probe_(), done]() mutable { done(probe()); });
}

void MoonrakerDownMonitor::on_probe(Verdict probed) {
    if (probed == candidate_) {
        ++candidate_count_;
    } else {
        candidate_ = probed;
        candidate_count_ = 1;
    }
    if (candidate_count_ >= kConfirmProbes) {
        apply(probed, last_state_);
    } else if (probed != verdict_) {
        spdlog::debug("[MoonrakerDownMonitor] Probe says {} ({} of {})",
                      moonraker_liveness::verdict_name(probed), candidate_count_, kConfirmProbes);
    }
}

void MoonrakerDownMonitor::present_unless_closed() {
    if (moonraker_liveness::prompt_closed()) {
        spdlog::info(
            "[MoonrakerDownMonitor] Prompt closed by the user this outage; not showing it");
        return;
    }
    present_(true);
}

void MoonrakerDownMonitor::apply(Verdict verdict, ConnectionState state) {
    if (verdict == verdict_) {
        return;
    }
    const Verdict previous = verdict_;
    verdict_ = verdict;
    moonraker_liveness::set_current_verdict(verdict);
    spdlog::info("[MoonrakerDownMonitor] Moonraker verdict {} -> {}",
                 moonraker_liveness::verdict_name(previous),
                 moonraker_liveness::verdict_name(verdict));
    if (verdict == Verdict::NotRunning && !moonraker_service::restart_supported()) {
        // Whether the prompt offers the restart is the check's answer, so the prompt
        // waits for it rather than show one variant and replace it a moment later.
        moonraker_service::check_support_async([tok = lifetime_.token(), this](bool) {
            tok.defer("MoonrakerDownMonitor::restart_supported", [this]() {
                if (present_ && verdict_ == Verdict::NotRunning &&
                    last_state_ == ConnectionState::FAILED) {
                    present_unless_closed();
                }
            });
        });
        return;
    }
    if (!present_) {
        return;
    }
    if (is_down_verdict(verdict)) {
        // Before the client escalates (FAILED), its own prompt carries this verdict.
        if (state == ConnectionState::FAILED) {
            present_unless_closed();
        }
    } else if (is_down_verdict(previous)) {
        present_(false);
    }
}

} // namespace helix
