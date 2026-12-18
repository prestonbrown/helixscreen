// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/// What every copy of the bed mesh tile shares: whether a calibration one of them sent is
/// still running. One flag for the process, so a second copy's Calibrate is refused while
/// any copy's calibration runs.
///
/// Subjects, main thread:
/// - `bed_mesh_tile_calibrating` (int 0/1): a calibration a tile sent has neither
///   finished, failed nor produced a new mesh yet
namespace helix::bed_mesh_tile_model {

/// Registers the subject. Called from the bed mesh tile's subject hook.
void init_subjects();

/// Whether a tile's calibration is in flight. False before init_subjects().
[[nodiscard]] bool calibrating();

/// Marks a tile's calibration as sent (true) or over (false).
void set_calibrating(bool on);

} // namespace helix::bed_mesh_tile_model
