// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "print_lifecycle_state.h"

#include <functional>

namespace helix {

/// Service mode: one action for working on the printer by hand. Entering switches the
/// chamber light on and holds it, turns the heaters off and releases the motors;
/// leaving gives the light back. The toolhead stays powered.
///
/// Refused while a job holds the machine: released motors lose their position, so a
/// paused print could not resume safely. A print that starts anyway (from another
/// client) ends service mode. Main thread only.
class ServiceMode {
  public:
    struct Ports {
        std::function<PrintState()> lifecycle;
        /// Moonraker is connected and Klipper is ready.
        std::function<bool()> printer_ready;
        std::function<void()> hold_light;
        std::function<void()> release_light;
        std::function<void()> heaters_off;
        std::function<void()> motors_off;
        /// active() changed.
        std::function<void(bool active)> changed;
    };

    /// Why enter() would refuse now.
    enum class Refusal { None, NotReady, JobActive };

    enum class EnterResult { Entered, AlreadyActive, RefusedNotReady, RefusedJobActive };

    explicit ServiceMode(Ports ports);

    EnterResult enter();
    void exit();

    /// The print lifecycle changed.
    void on_lifecycle(PrintState now);

    /// Why enter() would refuse now, or None. A lifecycle read before the printer
    /// is connected and ready may not have caught up, so not ready refuses too.
    [[nodiscard]] Refusal refusal() const;

    [[nodiscard]] bool active() const {
        return active_;
    }

  private:
    void set_active(bool active);

    Ports ports_;
    bool active_ = false;
};

} // namespace helix
