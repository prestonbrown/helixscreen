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
        std::function<void()> hold_light;
        std::function<void()> release_light;
        std::function<void()> heaters_off;
        std::function<void()> motors_off;
        /// active() changed.
        std::function<void(bool active)> changed;
    };

    enum class EnterResult { Entered, AlreadyActive, RefusedJobActive };

    explicit ServiceMode(Ports ports);

    EnterResult enter();
    void exit();

    /// The print lifecycle changed.
    void on_lifecycle(PrintState now);

    /// enter() would refuse now: a job holds the machine.
    [[nodiscard]] bool refused() const {
        return !active_ && job_holds_machine(ports_.lifecycle());
    }

    [[nodiscard]] bool active() const {
        return active_;
    }

  private:
    void set_active(bool active);

    Ports ports_;
    bool active_ = false;
};

} // namespace helix
