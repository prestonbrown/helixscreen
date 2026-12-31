// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file ui_spool_row.h
 * @brief What every list of spools writes into a `spool_assign_row`
 */

#include "ui_row_text.h"
#include "ui_spool_canvas.h"

#include "color_utils.h"
#include "display_format.h"
#include "display_settings_manager.h"
#include "spool_remaining_format.h"
#include "spoolman_types.h"
#include "theme_manager.h"

#include <cstdint>
#include <ctime>
#include <optional>
#include <string>

namespace helix::ui {

/// "#12 · 800 g · 80% · 2 days ago · Shelf A", each part only where the spool states it. A spool
/// nothing was taken from reads "Full" for its weight. @p last_used is the caller's reading of
/// `spool.last_used`: the parser is not in every image.
inline std::string spool_row_detail(const SpoolInfo& spool,
                                    std::optional<int64_t> last_used = std::nullopt) {
    std::string detail;
    const auto add = [&detail](const std::string& part) {
        if (!part.empty()) {
            detail += (detail.empty() ? "" : " \xC2\xB7 ") + part;
        }
    };
    if (spool.id > 0) {
        add("#" + std::to_string(spool.id));
    }
    if (spool.initial_weight_g > 0 && spool.remaining_weight_g >= spool.initial_weight_g - 0.5) {
        add(lv_tr("Full"));
    } else if (spool.remaining_weight_g > 0 ||
               (spool.remaining_known() && spool.initial_weight_g > 0)) {
        // A weight of 0 with no size is a spool nobody weighed.
        add(helix::format_spool_remaining(static_cast<float>(spool.remaining_weight_g),
                                          static_cast<float>(spool.initial_weight_g)));
    }
    if (last_used) {
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        if (now > *last_used) {
            add(display_format::format_relative_time(static_cast<uint64_t>(now - *last_used) *
                                                     1000));
        }
    }
    add(spool.location);
    return detail;
}

/// The row's spool drawing, name, detail line and low-stock mark.
inline void fill_spool_row(lv_obj_t* row, const SpoolInfo& spool, const std::string& detail) {
    set_row_label_text(row, "row_name", spool.list_name().c_str());
    set_row_label_text(row, "row_detail", detail.c_str());
    if (lv_obj_t* low = lv_obj_find_by_name(row, "row_low")) {
        // DECLARATIVE_OK: a generated row shows the spool it was given
        lv_obj_set_hidden(low, !spool.is_low());
    }
    if (lv_obj_t* canvas = lv_obj_find_by_name(row, "row_spool")) {
        const uint32_t rgb =
            helix::parse_hex_color(spool.color_hex)
                .value_or(lv_color_to_u32(theme_manager_get_color("text_muted")) & 0xFFFFFF);
        spool_canvas_set_filament(canvas, rgb, spool.multi_color_hexes,
                                  swatch_finish(spool.finish()), spool.is_translucent());
        // A spool of unknown weight or size draws full, not empty.
        ui_spool_canvas_set_fill_level(
            canvas, spool.initial_weight_g > 0 && spool.remaining_known()
                        ? static_cast<float>(spool.remaining_weight_g / spool.initial_weight_g)
                        : 1.0f);
        ui_spool_canvas_redraw(canvas);
    }
}

} // namespace helix::ui
