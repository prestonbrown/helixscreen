// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "owed_cleanup.h"

#include "app_globals.h"
#include "i_moonraker_api.h"
#include "print_lifecycle_state.h"
#include "printer_calibration_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

#include <utility>

namespace helix {

namespace {
constexpr int kPrinterConnected = 2;
}

OwedCleanup& OwedCleanup::instance() {
    static OwedCleanup inst;
    return inst;
}

void OwedCleanup::owe(PrinterState& state, std::string script, const char* why) {
    if (script.empty()) {
        return;
    }
    spdlog::info("[OwedCleanup] Owed: {} ({})", script, why);
    state_ = &state;
    script_ = std::move(script);
    quiet_polls_ = 0;
    if (!timer_) {
        timer_ =
            lv_timer_create([](lv_timer_t*) { OwedCleanup::instance().poll(); }, kPollMs, nullptr);
    }
}

void OwedCleanup::drop(const char* reason) {
    if (script_.empty()) {
        return;
    }
    spdlog::info("[OwedCleanup] Dropped: {} ({})", script_, reason);
    script_.clear();
    quiet_polls_ = 0;
    if (timer_) {
        lv_timer_delete(timer_);
        timer_ = nullptr;
    }
}

void OwedCleanup::poll() {
    if (script_.empty()) {
        return;
    }
    PrinterState& state = *state_;
    if (state.print_state().get_print_lifecycle() != PrintState::Paused) {
        drop("the job left Paused");
        return;
    }
    if (lv_subject_get_int(state.network_state().get_printer_connection_state_subject()) !=
        kPrinterConnected) {
        drop("the connection was lost");
        return;
    }
    if (lv_subject_get_int(state.calibration_state().get_idle_timeout_printing_subject()) != 0) {
        quiet_polls_ = 0; // a command runs, ours or a resume's
        return;
    }
    if (++quiet_polls_ < kQuietPolls) {
        return;
    }
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        drop("no API");
        return;
    }
    const std::string script = std::move(script_);
    script_.clear();
    quiet_polls_ = 0;
    lv_timer_delete(timer_);
    timer_ = nullptr;
    spdlog::info("[OwedCleanup] Sent: {}", script);
    api->execute_gcode(
        script, []() {}, [](const MoonrakerError&) {}, IMoonrakerAPI::kExtrusionTimeoutMs,
        /*silent=*/false, /*on_queued=*/nullptr, /*caller_surfaces_errors=*/false);
}

void OwedCleanup::shutdown() {
    drop("shutdown");
    if (timer_) {
        lv_timer_delete(timer_);
        timer_ = nullptr;
    }
}

} // namespace helix
