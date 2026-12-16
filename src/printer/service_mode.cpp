// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "service_mode.h"

#include <spdlog/spdlog.h>

#include <utility>

namespace helix {

ServiceMode::ServiceMode(Ports ports) : ports_(std::move(ports)) {}

ServiceMode::Refusal ServiceMode::refusal() const {
    if (!ports_.printer_ready()) {
        return Refusal::NotReady;
    }
    return job_holds_machine(ports_.lifecycle()) ? Refusal::JobActive : Refusal::None;
}

ServiceMode::EnterResult ServiceMode::enter() {
    if (active_) {
        return EnterResult::AlreadyActive;
    }
    switch (refusal()) {
    case Refusal::NotReady:
        spdlog::info("[ServiceMode] Refused: the printer is not connected and ready");
        return EnterResult::RefusedNotReady;
    case Refusal::JobActive:
        spdlog::info("[ServiceMode] Refused: a print holds the machine");
        return EnterResult::RefusedJobActive;
    case Refusal::None:
        break;
    }
    spdlog::info("[ServiceMode] Entering: light held, heaters off, motors released");
    ports_.hold_light();
    ports_.heaters_off();
    ports_.motors_off();
    set_active(true);
    return EnterResult::Entered;
}

void ServiceMode::exit() {
    if (!active_) {
        return;
    }
    spdlog::info("[ServiceMode] Leaving");
    ports_.release_light();
    set_active(false);
}

void ServiceMode::on_lifecycle(PrintState now) {
    if (active_ && job_holds_machine(now)) {
        spdlog::info("[ServiceMode] A print started; leaving service mode");
        exit();
    }
}

void ServiceMode::set_active(bool active) {
    active_ = active;
    if (ports_.changed) {
        ports_.changed(active);
    }
}

} // namespace helix
