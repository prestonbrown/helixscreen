// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "connection_state.h"
#include "klippy_state.h"
#include "print_lifecycle_state.h"

#include <optional>

namespace helix {

/**
 * @brief What the whole machine is doing, as one word on screen would say it
 *
 * Folds the three sources a user reads as "the printer's state": the Moonraker
 * link (printer_connection_state), Klipper (klippy_state) and the job
 * (print_lifecycle). The link and Klipper outrank the job: a disconnected
 * printer's lifecycle subject still holds whatever it last heard.
 *
 * The values are the printer_machine_status subject's ints, so XML ref_values
 * cannot drift from C++.
 */
enum class MachineStatus {
    Offline = 0,      ///< Not connected and never was this session (connecting at boot)
    Reconnecting = 1, ///< The link dropped after a connection and is being retried
    Unreachable = 2,  ///< Connecting gave up: retries exhausted
    Starting = 3,     ///< Klipper is starting (RESTART / FIRMWARE_RESTART)
    Restarting = 4,   ///< Klipper shut down inside a restart the app asked for
    KlipperError = 5, ///< Klipper reports an error or a shutdown nobody asked for
    Idle = 6,
    Preparing = 7, ///< A pre-print phase runs before the printer reports the job
    Printing = 8,
    Paused = 9,
    Complete = 10,
    Canceled = 11,
    Failed = 12, ///< The job ended in an error
};

/**
 * @brief The link and Klipper half of the classification
 *
 * nullopt when Moonraker is connected and Klipper is ready, which is when the
 * job's lifecycle decides. The navbar's PrinterStatusIcon reads this half alone.
 *
 * @param expected_restart A shutdown inside a restart the app asked for
 *        (EmergencyStopOverlay::is_expected_restart()) is Restarting, not an error.
 */
constexpr std::optional<MachineStatus> link_machine_status(ConnectionState connection,
                                                           KlippyState klippy, bool ever_connected,
                                                           bool expected_restart) {
    switch (connection) {
    case ConnectionState::CONNECTED:
        switch (klippy) {
        case KlippyState::STARTUP:
            return MachineStatus::Starting;
        case KlippyState::SHUTDOWN:
            return expected_restart ? MachineStatus::Restarting : MachineStatus::KlipperError;
        case KlippyState::ERROR:
            return MachineStatus::KlipperError;
        case KlippyState::READY:
        default:
            return std::nullopt;
        }
    case ConnectionState::FAILED:
        return MachineStatus::Unreachable;
    case ConnectionState::DISCONNECTED:
    case ConnectionState::CONNECTING:
    case ConnectionState::RECONNECTING:
    default:
        return ever_connected ? MachineStatus::Reconnecting : MachineStatus::Offline;
    }
}

/// The job half: what a connected, ready printer is doing.
constexpr MachineStatus job_machine_status(PrintState lifecycle) {
    switch (lifecycle) {
    case PrintState::Preparing:
        return MachineStatus::Preparing;
    case PrintState::Printing:
        return MachineStatus::Printing;
    case PrintState::Paused:
        return MachineStatus::Paused;
    case PrintState::Complete:
        return MachineStatus::Complete;
    case PrintState::Cancelled:
        return MachineStatus::Canceled;
    case PrintState::Error:
        return MachineStatus::Failed;
    case PrintState::Idle:
    default:
        return MachineStatus::Idle;
    }
}

/// The whole classification: the link and Klipper first, then the job.
constexpr MachineStatus classify_machine_status(ConnectionState connection, KlippyState klippy,
                                                bool ever_connected, bool expected_restart,
                                                PrintState lifecycle) {
    const auto link = link_machine_status(connection, klippy, ever_connected, expected_restart);
    return link ? *link : job_machine_status(lifecycle);
}

} // namespace helix
