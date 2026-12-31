// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_spoolman_list_view.h"

#include "ui_row_text.h"
#include "ui_spool_row.h"

#include "ui/ui_widget_helpers.h"

namespace helix::ui {

SpoolmanListView::~SpoolmanListView() {
    cleanup();
}

bool SpoolmanListView::setup(lv_obj_t* container) {
    VirtualRowList::Rows rows;
    rows.build = [](lv_obj_t* parent) {
        const char* attrs[] = {"hide_use", "true", "row_callback", "on_spoolman_spool_row_clicked",
                               nullptr};
        return static_cast<lv_obj_t*>(lv_xml_create(parent, "spool_assign_row", attrs));
    };
    return list_.setup(container, nullptr, std::move(rows));
}

// Row Configuration

void SpoolmanListView::configure_row(lv_obj_t* row, const SpoolInfo& spool, int active_spool_id) {
    // Store spool ID in user_data for click handling
    lv_obj_set_user_data(row, reinterpret_cast<void*>(static_cast<intptr_t>(spool.id)));
    fill_spool_row(row, spool, spool_row_detail(spool, parse_spool_timestamp(spool.last_used)));

    const bool is_active = spool.id == active_spool_id;
    lv_obj_set_state(row, LV_STATE_CHECKED, is_active);
    if (lv_obj_t* mark = find_required(row, "row_active", "SpoolmanListView")) {
        // DECLARATIVE_OK: a recycled pool row rebound to the spool it now shows
        lv_obj_set_hidden(mark, !is_active);
    }
    if (lv_obj_t* place = find_required(row, "row_place", "SpoolmanListView")) {
        const auto it = places_.find(spool.id);
        // DECLARATIVE_OK: a recycled pool row rebound to the spool it now shows
        lv_obj_set_hidden(place, it == places_.end());
        set_row_label_text(row, "row_place", it == places_.end() ? "" : it->second.c_str());
    }
}

// Population / Visibility

void SpoolmanListView::populate(const std::vector<SpoolInfo>& spools, int active_spool_id,
                                bool preserve_scroll) {
    list_.populate(spools.size(), preserve_scroll, [&](size_t slot, size_t index) {
        configure_row(list_.row(slot), spools[index], active_spool_id);
    });
}

void SpoolmanListView::update_visible(const std::vector<SpoolInfo>& spools, int active_spool_id) {
    list_.update_visible(spools.size(), [&](size_t slot, size_t index) {
        configure_row(list_.row(slot), spools[index], active_spool_id);
    });
}

} // namespace helix::ui
