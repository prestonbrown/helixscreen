// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file ui_spool_row.h
 * @brief What every list of spools writes into a `spool_assign_row`
 */

#include "spoolman_types.h"

#include <cstdint>
#include <lvgl.h>
#include <optional>
#include <string>

namespace helix::ui {

/// "#12 · 800 g · 80% · 2 days ago · Shelf A", each part only where the spool states it. A spool
/// nothing was taken from reads "Full" for its weight. @p last_used is the caller's reading of
/// `spool.last_used`: the parser is not in every image.
std::string spool_row_detail(const SpoolInfo& spool,
                             std::optional<int64_t> last_used = std::nullopt);

/// The row's spool drawing, name, detail line and low-stock mark.
void fill_spool_row(lv_obj_t* row, const SpoolInfo& spool, const std::string& detail);

} // namespace helix::ui
