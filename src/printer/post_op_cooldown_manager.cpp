// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "post_op_cooldown_manager.h"

#include "ams_state.h"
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
#include <utility>
#include <vector>

namespace {

/// The last temperature a script sets can reach us after its answer does.
constexpr uint32_t kSettleMs = 1500;
constexpr uint32_t kBusyRetryMs = 10000;

/// @p heater's target in decidegrees, 0 when it has none.
int target_of(const std::string& heater) {
    auto& temps = get_printer_state().temperature_state();
    auto* subject = heater.empty() ? temps.get_active_extruder_target_subject()
                                   : temps.get_extruder_target_subject(heater);
    return subject ? lv_subject_get_int(subject) : 0;
}

} // namespace

PostOpCooldownManager& PostOpCooldownManager::instance() {
    static PostOpCooldownManager inst;
    return inst;
}

void PostOpCooldownManager::init() {
    initialized_ = true;
    spdlog::debug("[PostOpCooldown] Initialized");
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
    helix::ui::queue_update(
        "PostOpCooldownManager::schedule", [delay_seconds, heater = std::move(heater)]() {
            auto& self = PostOpCooldownManager::instance();
            // One timer for every heater owed a cooldown: a later op restarts the
            // delay but never drops a heater an earlier one left on.
            auto owed = std::find_if(self.heaters_.begin(), self.heaters_.end(),
                                     [&](const Owed& o) { return o.name == heater; });
            if (owed == self.heaters_.end()) {
                self.heaters_.push_back({heater, std::nullopt});
            } else {
                owed->target.reset();
            }

            const uint32_t delay_ms = static_cast<uint32_t>(delay_seconds) * 1000;
            if (delay_ms > kSettleMs) {
                self.after_settling_ms_ = delay_ms - kSettleMs;
                self.arm(kSettleMs);
            } else {
                self.after_settling_ms_ = 0;
                self.note_targets();
                self.arm(delay_ms);
            }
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
        self.heaters_.erase(std::remove_if(self.heaters_.begin(), self.heaters_.end(),
                                           [&](const Owed& o) { return o.name == heater; }),
                            self.heaters_.end());
        if (self.heaters_.empty() && self.timer_) {
            lv_timer_delete(self.timer_);
            self.timer_ = nullptr;
            self.heater_hold_.set(false);
        }
    });
}

void PostOpCooldownManager::arm(uint32_t ms) {
    if (timer_) {
        lv_timer_delete(timer_);
    }
    timer_ = lv_timer_create(
        [](lv_timer_t* /*t*/) { PostOpCooldownManager::instance().on_timer(); }, ms, nullptr);
    lv_timer_set_repeat_count(timer_, 1);
}

void PostOpCooldownManager::note_targets() {
    for (Owed& owed : heaters_) {
        if (!owed.target) {
            owed.target = target_of(owed.name);
        }
    }
}

void PostOpCooldownManager::on_timer() {
    timer_ = nullptr; // LVGL deletes a timer that has run its last repeat
    if (after_settling_ms_ > 0) {
        note_targets();
        arm(std::exchange(after_settling_ms_, 0));
        return;
    }
    const auto action = static_cast<helix::AmsAction>(
        lv_subject_get_int(helix::AmsState::instance().get_ams_action_subject()));
    if (helix::ams_action_is_busy(action)) {
        spdlog::debug("[PostOpCooldown] Waiting: a filament operation is running");
        arm(kBusyRetryMs);
        return;
    }
    fire();
}

void PostOpCooldownManager::fire() {
    timer_ = nullptr;
    const std::vector<Owed> heaters = std::move(heaters_);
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
    for (const auto& [heater, left_at] : heaters) {
        const int target = target_of(heater);
        if (left_at && target != *left_at) {
            spdlog::info("[PostOpCooldown] Leaving {} alone: its target was changed",
                         heater.empty() ? temps.active_extruder_name() : heater);
            continue;
        }
        if (target == 0) {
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
    // Even with an operation running: Klipper turns the nozzle off once that operation's script is
    // over, and after the switch nothing here would.
    spdlog::info("[PostOpCooldown] Disconnecting: running the pending cooldown now");
    lv_timer_delete(timer_);
    fire();
}

void PostOpCooldownManager::shutdown() {
    if (!initialized_)
        return;

    spdlog::debug("[PostOpCooldown] Shutting down");

    // Shutdown runs on main thread, so we can delete directly
    if (timer_) {
        lv_timer_delete(timer_);
        timer_ = nullptr;
    }
    heaters_.clear();
    heater_hold_.set(false);

    initialized_ = false;
}
