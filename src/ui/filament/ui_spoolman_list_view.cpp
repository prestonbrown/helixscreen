// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_spoolman_list_view.h"

#include "ui_spool_canvas.h"

#include "color_utils.h"
#include "format_utils.h"
#include "spool_remaining_format.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>

namespace helix::ui {

static SpoolmanListView::RowWidgets cache_row_widgets(lv_obj_t* row) {
    SpoolmanListView::RowWidgets rw;
    rw.root = row;
    rw.canvas = helix::ui::find_required(row, "spool_canvas", "SpoolmanListView");
    rw.id_label = helix::ui::find_required(row, "spool_id_label", "SpoolmanListView");
    rw.name_label = helix::ui::find_required(row, "spool_name", "SpoolmanListView");
    rw.vendor_label = helix::ui::find_required(row, "spool_vendor", "SpoolmanListView");
    rw.weight_label = helix::ui::find_required(row, "weight_text", "SpoolmanListView");
    rw.percent_label = helix::ui::find_required(row, "percent_text", "SpoolmanListView");
    rw.low_stock_icon = helix::ui::find_required(row, "low_stock_indicator", "SpoolmanListView");
    rw.active_indicator = helix::ui::find_required(row, "active_indicator", "SpoolmanListView");
    return rw;
}

SpoolmanListView::~SpoolmanListView() {
    cleanup();
}

bool SpoolmanListView::setup(lv_obj_t* container) {
    VirtualRowList::Rows rows;
    rows.build = [this](lv_obj_t* parent) {
        auto* row = static_cast<lv_obj_t*>(lv_xml_create(parent, "spoolman_spool_row", nullptr));
        if (row) {
            row_widgets_.push_back(cache_row_widgets(row));
        }
        return row;
    };
    rows.dropped = [this] { row_widgets_.clear(); };
    return list_.setup(container, nullptr, std::move(rows));
}

// Row Configuration

void SpoolmanListView::configure_row(RowWidgets& rw, const SpoolInfo& spool, int active_spool_id) {
    // Store spool ID in user_data for click handling
    lv_obj_set_user_data(rw.root, reinterpret_cast<void*>(static_cast<intptr_t>(spool.id)));

    // Update 3D spool canvas
    if (rw.canvas) {
        uint32_t rgb =
            helix::parse_hex_color(spool.color_hex)
                .value_or(lv_color_to_u32(theme_manager_get_color("text_muted")) & 0xFFFFFF);
        helix::ui::spool_canvas_set_filament(rw.canvas, rgb, spool.multi_color_hexes,
                                             helix::ui::swatch_finish(spool.finish()),
                                             spool.is_translucent());

        // remaining_percent() reports 0 for an unweighed spool, which is honest for
        // the percent label but would draw the spool empty. Weightless draws full.
        float fill_level = (spool.initial_weight_g > 0 && spool.remaining_known())
                               ? static_cast<float>(spool.remaining_percent()) / 100.0f
                               : 1.0f;
        ui_spool_canvas_set_fill_level(rw.canvas, fill_level);
        ui_spool_canvas_redraw(rw.canvas);
    }

    if (rw.id_label) {
        char id_buf[16];
        snprintf(id_buf, sizeof(id_buf), "#%d", spool.id);
        // DECLARATIVE_OK: a recycled pool row rebound to the spool it now shows
        lv_label_set_text(rw.id_label, id_buf);
    }

    // Update spool name (Material - Color)
    if (rw.name_label) {
        // DECLARATIVE_OK: a recycled pool row rebound to the spool it now shows
        lv_label_set_text(rw.name_label, spool.display_name().c_str());
    }

    // Update vendor (with location if available)
    if (rw.vendor_label) {
        std::string vendor_text = spool.vendor.empty() ? lv_tr("Unknown") : spool.vendor;
        if (!spool.location.empty()) {
            vendor_text += " \xC2\xB7 " + spool.location; // middle dot: U+00B7
        }
        // DECLARATIVE_OK: a recycled pool row rebound to the spool it now shows
        lv_label_set_text(rw.vendor_label, vendor_text.c_str());
    }

    if (rw.weight_label) {
        // Grams here; the row's percent column beside it carries the percent.
        // A weight the source does not state reads "Unknown", never "-1 g" or "0 g".
        const std::string weight = spool.remaining_known()
                                       ? helix::format_spool_grams(spool.remaining_weight_g)
                                       : std::string(lv_tr("Unknown"));
        // DECLARATIVE_OK: a recycled pool row rebound to the spool it now shows
        lv_label_set_text(rw.weight_label, weight.c_str());
    }

    if (rw.percent_label) {
        char percent_buf[16] = "";
        if (spool.remaining_known()) {
            // A spool of unstated size reads 0%.
            const int percent =
                helix::spool_remaining_percent(static_cast<float>(spool.remaining_weight_g),
                                               static_cast<float>(spool.initial_weight_g));
            helix::format::format_percent(std::max(0, percent), percent_buf, sizeof(percent_buf));
        }
        // DECLARATIVE_OK: a recycled pool row rebound to the spool it now shows
        lv_label_set_text(rw.percent_label, percent_buf);
    }

    // Low stock warning
    if (rw.low_stock_icon) {
        // DECLARATIVE_OK: a recycled pool row rebound to the spool it now shows
        lv_obj_set_hidden(rw.low_stock_icon, !spool.is_low());
    }

    // Active spool: show checkmark + highlight row with checked state
    bool is_active = (spool.id == active_spool_id);
    if (rw.active_indicator) {
        // DECLARATIVE_OK: a recycled pool row rebound to the spool it now shows
        lv_obj_set_hidden(rw.active_indicator, !is_active);
    }
    lv_obj_set_state(rw.root, LV_STATE_CHECKED, is_active);
}

// Population / Visibility

void SpoolmanListView::populate(const std::vector<SpoolInfo>& spools, int active_spool_id,
                                bool preserve_scroll) {
    list_.populate(spools.size(), preserve_scroll, [&](size_t slot, size_t index) {
        configure_row(row_widgets_[slot], spools[index], active_spool_id);
    });
}

void SpoolmanListView::update_visible(const std::vector<SpoolInfo>& spools, int active_spool_id) {
    list_.update_visible(spools.size(), [&](size_t slot, size_t index) {
        configure_row(row_widgets_[slot], spools[index], active_spool_id);
    });
}

void SpoolmanListView::update_active_indicators(const std::vector<SpoolInfo>& spools,
                                                int active_spool_id) {
    for (size_t i = 0; i < row_widgets_.size(); i++) {
        const ssize_t spool_idx = list_.index_in(i);
        if (spool_idx < 0 || static_cast<size_t>(spool_idx) >= spools.size()) {
            continue;
        }

        auto& rw = row_widgets_[i];
        bool is_active = (spools[spool_idx].id == active_spool_id);

        lv_obj_set_state(rw.root, LV_STATE_CHECKED, is_active);

        if (rw.active_indicator) {
            // DECLARATIVE_OK: a recycled pool row rebound to the spool it now shows
            lv_obj_set_hidden(rw.active_indicator, !is_active);
        }
    }

    spdlog::debug("[SpoolmanListView] Updated active indicators (active={})", active_spool_id);
}

} // namespace helix::ui
