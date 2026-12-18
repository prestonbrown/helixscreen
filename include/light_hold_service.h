// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The session's light hold and service mode, wired to the printer: the print
// lifecycle, Klipper's state and the LED states feed LightHoldController and
// ServiceMode, whose commands go out through the LED controller, the
// TemperatureController and the Moonraker API. Owned by PrinterSession, reached
// through get_light_hold_service(). Main thread only.

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "led/light_hold.h"
#include "service_mode.h"
#include "subject_managed_panel.h"

namespace helix {

class PrinterState;

class LightHoldService {
  public:
    explicit LightHoldService(PrinterState& printer_state);
    ~LightHoldService();

    LightHoldService(const LightHoldService&) = delete;
    LightHoldService& operator=(const LightHoldService&) = delete;

    /// Registers `service_mode_active` (0/1) and starts following the printer.
    void init_subjects();
    void deinit_subjects();

    [[nodiscard]] bool light_held() const {
        return hold_.held();
    }

    /// The "Keep light on after a failed print" setting changed.
    void on_setting_changed() {
        hold_.on_setting_changed();
    }

    ServiceMode::EnterResult enter_service_mode() {
        return service_.enter();
    }
    void exit_service_mode() {
        service_.exit();
    }
    [[nodiscard]] bool service_mode_active() const {
        return service_.active();
    }
    /// Why enter_service_mode() would refuse now, or None.
    [[nodiscard]] ServiceMode::Refusal service_mode_refusal() const {
        return service_.refusal();
    }

    /// The session is ending while the printer can still be told: give the firmware
    /// its idle light timer back. The light itself is left as it is.
    void before_disconnect() {
        hold_.before_disconnect();
    }

  private:
    light_hold::LightHoldController::Ports hold_ports();
    ServiceMode::Ports service_ports();
    void on_lifecycle(PrintState now);

    PrinterState& printer_state_;
    light_hold::LightHoldController hold_;
    ServiceMode service_;

    SubjectManager subjects_;
    helix::Subject service_mode_active_{};
    bool subjects_initialized_ = false;

    ObserverGuard lifecycle_observer_;
    ObserverGuard klippy_observer_;
    ObserverGuard led_state_observer_;

    // Declared last so it is torn down first.
    AsyncLifetimeGuard lifetime_;
};

LightHoldService* get_light_hold_service();
void set_light_hold_service(LightHoldService* service);

} // namespace helix
