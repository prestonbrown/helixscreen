// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_spoolman_list_view.h"

#include "ui_row_text.h"
#include "ui_spool_row.h"

#include "ui/ui_widget_helpers.h"

#include <optional>

namespace helix::ui {

SpoolmanListView::~SpoolmanListView() {
    cleanup();
}

bool SpoolmanListView::setup(lv_obj_t* container) {
    VirtualRowList::Rows rows;
    rows.build = [](lv_obj_t* parent) {
        return static_cast<lv_obj_t*>(lv_xml_create(parent, "spool_assign_row", nullptr));
    };
    return list_.setup(container, nullptr, std::move(rows));
}

// Row Configuration

void SpoolmanListView::configure_row(lv_obj_t* row, const SpoolInfo& spool, int active_spool_id) {
    // Store spool ID in user_data for click handling
    lv_obj_set_user_data(row, reinterpret_cast<void*>(static_cast<intptr_t>(spool.id)));

    const std::optional<SpoolRowChoice> choice =
        choice_ ? std::optional<SpoolRowChoice>(choice_(spool)) : std::nullopt;
    std::optional<int64_t> last_used;
#if !defined(HELIX_PLATFORM_ESP32) // the timestamp parser is not in the K-Touch image
    last_used = parse_spool_timestamp(spool.last_used);
#endif
    std::string detail = spool_row_detail(spool, last_used);
    if (choice && !choice->held_in.empty()) {
        detail += (detail.empty() ? "" : " \xC2\xB7 ") + choice->held_in;
    }
    fill_spool_row(row, spool, detail);

    const bool is_active = !choice && spool.id == active_spool_id;
    lv_obj_set_state(row, LV_STATE_CHECKED, is_active);
    const auto show = [row](const char* name, bool shown) {
        if (lv_obj_t* part = find_required(row, name, "SpoolmanListView")) {
            // DECLARATIVE_OK: a recycled pool row rebound to the spool it now shows
            lv_obj_set_hidden(part, !shown);
        }
    };
    const auto place = places_.find(spool.id);
    show("row_active", is_active);
    show("row_place", !choice && place != places_.end());
    set_row_label_text(row, "row_place", place == places_.end() ? "" : place->second.c_str());
    show("row_current", choice && choice->current);
    show("row_use", choice && !choice->current);
    if (lv_obj_t* use = find_required(row, "row_use", "SpoolmanListView")) {
        // DECLARATIVE_OK: a recycled pool row rebound to the spool it now shows
        lv_obj_set_state(use, LV_STATE_DISABLED, choice && choice->refused);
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
