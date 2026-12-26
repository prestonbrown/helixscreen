// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "label_printer.h"

#include <cstdint>
#include <vector>

namespace helix::label {

/// Print density, 0-15. 10 is the Polono driver's own default.
static constexpr int kTsplDefaultDensity = 10;

/// Gap between die-cut labels, in mm
static constexpr int kTsplDefaultGapMm = 2;

/// Build a TSPL2 job that prints a bitmap on one die-cut label.
/// Pure function, no I/O. The same bytes go over USB and RFCOMM.
std::vector<uint8_t> tspl_build_job(const LabelBitmap& bitmap, const LabelSize& size);

} // namespace helix::label
