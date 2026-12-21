// SPDX-License-Identifier: GPL-3.0-or-later

#include "overlay_prewarm.h"

#include "ui_modal.h"
#include "ui_nav_manager.h"

#include "app_globals.h"
#include "klippy_state.h"
#include "overlay_retention.h"
#include "print_job_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

#include <chrono>
#include <utility>

namespace helix::ui {

namespace {

PrewarmConditions app_conditions() {
    PrewarmConditions c;
    auto& nav = NavigationManager::instance();
    auto& printer = get_printer_state();
    c.klippy_ready = lv_subject_get_int(printer.network_state().get_klippy_state_subject()) ==
                     static_cast<int>(KlippyState::READY);
    const auto& print = printer.print_state();
    c.printing = printer_has_job(print.get_print_job_state()) || print.is_print_in_progress() ||
                 print.is_in_print_start();
    c.screen_busy = nav.has_open_overlays() || !ModalStack::instance().empty();
    c.idle_ms = lv_display_get_inactive_time(nullptr);
    c.memory_allows = OverlayRetention::instance().current_budget().allows_any();
    return c;
}

} // namespace

bool prewarm_may_run(const PrewarmConditions& c) {
    return c.klippy_ready && !c.printing && !c.screen_busy && c.idle_ms >= kPrewarmIdleMs &&
           c.memory_allows;
}

OverlayPrewarm& OverlayPrewarm::instance() {
    // Never freed: its timer's callback reaches it until LVGL is gone.
    static auto* prewarm = new OverlayPrewarm();
    return *prewarm;
}

void OverlayPrewarm::add(std::string name, std::function<void()> step) {
    steps_.push_back({std::move(name), std::move(step)});
}

void OverlayPrewarm::set_condition_source(ConditionSource source) {
    condition_source_ = source;
}

void OverlayPrewarm::start() {
    if (timer_.get() || steps_.empty()) {
        return;
    }
    // Retention would free every tree a step builds: never poll for it.
    if (!OverlayRetention::instance().may_ever_retain()) {
        spdlog::debug("[OverlayPrewarm] closed trees are never kept here; {} steps dropped",
                      steps_.size());
        steps_.clear();
        return;
    }
    timer_.reset(lv_timer_create(&OverlayPrewarm::on_timer, kPrewarmPollMs, this));
}

void OverlayPrewarm::stop() {
    timer_.reset();
    steps_.clear();
}

void OverlayPrewarm::on_timer(lv_timer_t* timer) {
    auto* self = static_cast<OverlayPrewarm*>(lv_timer_get_user_data(timer));
    self->tick(self->condition_source_ ? self->condition_source_() : app_conditions());
    if (self->steps_.empty()) {
        self->timer_.reset();
    }
}

bool OverlayPrewarm::tick(const PrewarmConditions& conditions) {
    if (steps_.empty() || !prewarm_may_run(conditions)) {
        return false;
    }
    Step step = std::move(steps_.front());
    steps_.pop_front();
    const auto t0 = std::chrono::steady_clock::now();
    step.run();
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    spdlog::info("[OverlayPrewarm] built {} in {} ms ({} left)", step.name, ms, steps_.size());
    return true;
}

} // namespace helix::ui
