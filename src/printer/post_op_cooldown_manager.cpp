// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "post_op_cooldown_manager.h"

#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "temperature_controller.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <vector>

PostOpCooldownManager& PostOpCooldownManager::instance() {
    static PostOpCooldownManager inst;
    return inst;
}

void PostOpCooldownManager::init() {
    initialized_ = true;
    spdlog::info("[PostOpCooldown] Initialized");
}

void PostOpCooldownManager::schedule(std::string heater) {
    if (!initialized_) {
        spdlog::warn("[PostOpCooldown] schedule() called before init");
        return;
    }

    auto* cfg = helix::Config::get_instance();

    // Read config rather than the SettingsManager subject: schedule() is callable
    // from any thread, and the config accessors are the only thread-safe half.
    if (!cfg->get<bool>(cfg->df() + "filament/auto_cooldown", true)) {
        spdlog::debug("[PostOpCooldown] Skipping — auto-cooldown disabled in settings");
        return;
    }

    int delay_seconds = cfg->get<int>(cfg->df() + "filament/cooldown_delay_seconds", 120);

    // A zero/negative delay means "off" — an lv_timer with a 0ms period would
    // otherwise fire on the next tick and cool the nozzle immediately.
    if (delay_seconds <= 0) {
        spdlog::debug("[PostOpCooldown] Skipping — cooldown_delay_seconds={}", delay_seconds);
        return;
    }

    spdlog::info("[PostOpCooldown] Scheduling cooldown of {} in {}s",
                 heater.empty() ? "the active extruder" : heater, delay_seconds);

    // Reach the manager through instance() rather than a captured `this`, for the
    // same reason the timer callback below does: it keeps the queued lambda from
    // holding a pointer whose validity it cannot check (#1165).
    helix::ui::queue_update("PostOpCooldownManager::schedule", [delay_seconds,
                                                                heater = std::move(heater)]() {
        auto& self = PostOpCooldownManager::instance();
        // One timer for every heater owed a cooldown: a later op restarts the
        // delay but never drops a heater an earlier one left on.
        if (std::find(self.heaters_.begin(), self.heaters_.end(), heater) == self.heaters_.end()) {
            self.heaters_.push_back(heater);
        }

        if (self.timer_) {
            lv_timer_delete(self.timer_);
            self.timer_ = nullptr;
        }

        self.timer_ =
            lv_timer_create([](lv_timer_t* /*t*/) { PostOpCooldownManager::instance().fire(); },
                            static_cast<uint32_t>(delay_seconds) * 1000, nullptr);
        lv_timer_set_repeat_count(self.timer_, 1);
        self.heater_hold_.set(true);
    });
}

void PostOpCooldownManager::cancel() {
    if (!initialized_)
        return;

    spdlog::debug("[PostOpCooldown] Cancelling pending cooldown");

    helix::ui::queue_update("PostOpCooldownManager::cancel", []() {
        auto& self = PostOpCooldownManager::instance();
        if (self.timer_) {
            lv_timer_delete(self.timer_);
            self.timer_ = nullptr;
        }
        self.heaters_.clear();
        self.heater_hold_.set(false);
    });
}

void PostOpCooldownManager::cancel(std::string heater) {
    if (!initialized_)
        return;

    spdlog::debug("[PostOpCooldown] Cancelling the cooldown of {}", heater);

    helix::ui::queue_update("PostOpCooldownManager::cancel_heater", [heater = std::move(heater)]() {
        auto& self = PostOpCooldownManager::instance();
        self.heaters_.erase(std::remove(self.heaters_.begin(), self.heaters_.end(), heater),
                            self.heaters_.end());
        if (self.heaters_.empty() && self.timer_) {
            lv_timer_delete(self.timer_);
            self.timer_ = nullptr;
            self.heater_hold_.set(false);
        }
    });
}

void PostOpCooldownManager::fire() {
    timer_ = nullptr;
    const std::vector<std::string> heaters = std::move(heaters_);
    heaters_.clear();

    auto& state = get_printer_state();

    // Skip while a job owns the toolhead. Preparing counts: a print that is
    // starting will heat the nozzle itself, so cooling it down now is work the
    // pre-start block immediately undoes.
    const auto lifecycle = state.print_state().get_print_lifecycle();
    if (job_holds_machine(lifecycle)) {
        spdlog::info("[PostOpCooldown] Skipping cooldown — print active");
        heater_hold_.set(false);
        return;
    }

    auto& temps = state.temperature_state();
    for (const std::string& heater : heaters) {
        // Check extruder target (decidegrees, > 0 means heater is on)
        auto* target_subj = heater.empty() ? temps.get_active_extruder_target_subject()
                                           : temps.get_extruder_target_subject(heater);
        // With no nozzle mounted the active target reads 0 whatever the docked ones hold.
        const bool none_mounted = heater.empty() && temps.active_extruder_name().empty();
        if (!none_mounted && (!target_subj || lv_subject_get_int(target_subj) == 0)) {
            spdlog::debug("[PostOpCooldown] Skipping {} — already off",
                          heater.empty() ? temps.active_extruder_name() : heater);
            continue;
        }

        spdlog::info("[PostOpCooldown] Turning off extruder heater ({})",
                     heater.empty() ? temps.active_extruder_name() : heater);
        if (auto* c = get_temperature_controller()) {
            if (heater.empty()) {
                c->set_target(helix::HeaterType::Nozzle, 0, {.toast = false});
            } else {
                c->set_target(heater, 0, {.toast = false});
            }
        }
    }
    heater_hold_.set(false);
}

void PostOpCooldownManager::flush_before_disconnect() {
    if (!initialized_ || !timer_) {
        return;
    }
    spdlog::info("[PostOpCooldown] Disconnecting: running the pending cooldown now");
    lv_timer_delete(timer_);
    fire();
}

void PostOpCooldownManager::shutdown() {
    if (!initialized_)
        return;

    spdlog::info("[PostOpCooldown] Shutting down");

    // Shutdown runs on main thread, so we can delete directly
    if (timer_) {
        lv_timer_delete(timer_);
        timer_ = nullptr;
    }
    heaters_.clear();
    heater_hold_.set(false);

    initialized_ = false;
}
