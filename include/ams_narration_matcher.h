// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_narration_matcher.h
 * @brief Capability of a filament system whose console narration names operation phases
 *
 * Reached with AmsBackend::as<INarrationMatcher>(). AFC implements it. A backend
 * without it never advances a phase from the console and logs no drift hints.
 */

#pragma once

#include "ams_step_operation.h"

#include <optional>
#include <string>

namespace helix {

class INarrationMatcher {
  public:
    /// Map one `//` narration body (prefix already stripped) to a phase id.
    /// nullopt => not a recognized phase line.
    ///
    /// A `//` body came from a macro's own respond_info, so implementations may
    /// use loose substring needles here and tolerate upstream rewording. Do NOT
    /// route bare console lines through this; see match_bare_narration_phase().
    [[nodiscard]] virtual std::optional<std::string>
    match_narration_phase(const std::string& narration) const = 0;

    /// Map one console line that arrived WITHOUT the `//` prefix to a phase id.
    /// nullopt => not a recognized phase line.
    ///
    /// Separate from match_narration_phase() because the input is a different
    /// kind of text: unprefixed responses are the printer's open console, mixing
    /// M105 reports, `echo:` output and USER-CONTROLLED gcode filenames in with
    /// any narration. Implementations must match anchored line shapes, never
    /// loose substrings: a needle like `cut` would fire on `haircut.gcode`.
    [[nodiscard]] virtual std::optional<std::string>
    match_bare_narration_phase(const std::string& line) const = 0;

    /// True when an UNMATCHED console line looks like this backend's narration,
    /// i.e. is worth a drift hint in the log. Deliberately looser than the two
    /// matchers, since its whole job is catching reworded narration, but it must
    /// exclude the lines the backend emits that have no phase by design, or
    /// every operation reports itself as drift.
    [[nodiscard]] virtual bool is_narration_drift_candidate(const std::string& line) const = 0;

    /// The nozzle temperature, in decidegrees, a line that matched the heat phase
    /// says the firmware is waiting for. nullopt when the line names none; the
    /// heat hold then waits for the extruder's live target instead.
    [[nodiscard]] virtual std::optional<int>
    narrated_heat_target_deci(const std::string& /*line*/) const {
        return std::nullopt;
    }

    /// The operation the firmware's own status says it is running, for a step bar
    /// this screen did not start. nullopt (default) => the status does not say,
    /// and the sidebar guesses from the action frames. Distinct from
    /// IStepOperation::running_step_operation(), which names an operation this
    /// screen sequences itself. Main thread.
    [[nodiscard]] virtual std::optional<StepOperationType> firmware_step_operation() const {
        return std::nullopt;
    }

  protected:
    ~INarrationMatcher() = default;
};

} // namespace helix
