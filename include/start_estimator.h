// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "build_volume.h"
#include "preprint_predictor.h"

#include <optional>
#include <utility>
#include <vector>

namespace helix {

class PrinterState;

/// Points Klipper's ADAPTIVE=1 mesh probes around @p outline, every (x, y) the
/// file outlines its objects with, or nullopt when the config names no
/// rectangular grid. An empty outline gets the whole grid, as on the printer.
[[nodiscard]] std::optional<PreprintMeshPlan>
adaptive_mesh_plan(const BuildVolume& volume, const std::vector<std::pair<float, float>>& outline);

/// Preparation seconds Moonraker's history gives a start with the bed at
/// @p bed_temp, or nullopt. History never saw a host-side pre-start block, so
/// it has no answer for a window that holds one. Main thread only.
[[nodiscard]] std::optional<float> history_start_seconds(float bed_temp, float bed_target,
                                                         PreprintWindow window);

/**
 * @brief Preparation seconds a file would take if it started now
 *
 * The one estimate behind the file list, print details and the first number of
 * a starting print: heating priced from the current temperatures, the rest from
 * the starts this app timed, or from Moonraker's history until it has timed
 * one. Main thread only.
 */
class StartEstimator {
  public:
    /// @param nozzle_target,bed_target the file's first-layer temperatures, 0 when unknown
    /// @param window Unknown reads every timed start
    /// @param mesh the file's mesh, where its objects are known
    [[nodiscard]] int seconds(PrinterState& state, float nozzle_target, float bed_target,
                              PreprintWindow window = PreprintWindow::Unknown,
                              const PreprintPhaseOverrides& overrides = {},
                              std::optional<PreprintMeshPlan> mesh = std::nullopt);

    /// Re-read the timed starts on the next call: one was added.
    void invalidate() {
        loaded_ = false;
    }

  private:
    PreprintPredictor predictor_;
    bool loaded_ = false;
    int temp_bucket_ = 0;
    PreprintWindow window_ = PreprintWindow::Unknown;
};

} // namespace helix
