// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_virtual_row_list.h"

#include "spoolman_types.h"

#include <lvgl.h>
#include <vector>

namespace helix::ui {

/**
 * @file ui_spoolman_list_view.h
 * @brief Virtualized list view for Spoolman spool inventory
 *
 * The rows of a VirtualRowList: builds and fills a spool row.
 *
 * ## Click Handling:
 * Rows use XML event callbacks (on_spoolman_spool_row_clicked), not internal handlers.
 * configure_row() sets user_data to the spool ID for each recycled row.
 */
class SpoolmanListView {
  public:
    /// Cached child widget pointers for a pool row (avoids lv_obj_find_by_name per scroll)
    struct RowWidgets {
        lv_obj_t* root = nullptr;
        lv_obj_t* canvas = nullptr;
        lv_obj_t* id_label = nullptr;
        lv_obj_t* name_label = nullptr;
        lv_obj_t* vendor_label = nullptr;
        lv_obj_t* weight_label = nullptr;
        lv_obj_t* percent_label = nullptr;
        lv_obj_t* low_stock_icon = nullptr;
        lv_obj_t* active_indicator = nullptr;
    };

    SpoolmanListView() = default;
    ~SpoolmanListView();

    // Setup / Cleanup

    /**
     * @brief Initialize the list view with a scrollable container
     * @param container Scrollable LVGL container for spool rows
     * @return true if setup succeeded
     */
    bool setup(lv_obj_t* container);

    void cleanup() {
        list_.cleanup();
    }

    /// Hide every row, keeping the pool for the next populate()
    void reset() {
        list_.reset();
    }

    // Population

    /**
     * @brief Populate view with spool list
     * @param spools Spool data to display
     * @param active_spool_id Currently active spool ID (-1 for none)
     */
    void populate(const std::vector<SpoolInfo>& spools, int active_spool_id,
                  bool preserve_scroll = false);

    /**
     * @brief Update visible rows based on scroll position
     * @param spools Spool data vector
     * @param active_spool_id Currently active spool ID
     */
    void update_visible(const std::vector<SpoolInfo>& spools, int active_spool_id);

    /**
     * @brief Update only active indicators on visible rows
     * @param spools Spool data vector (for spool ID lookup)
     * @param active_spool_id Currently active spool ID
     */
    void update_active_indicators(const std::vector<SpoolInfo>& spools, int active_spool_id);

    // State Queries

    [[nodiscard]] bool is_initialized() const {
        return list_.slot_count() > 0;
    }

    /// Rows built so far
    [[nodiscard]] size_t pool_size() const {
        return list_.slot_count();
    }

    [[nodiscard]] lv_obj_t* container() const {
        return list_.container();
    }

  private:
    void configure_row(RowWidgets& rw, const SpoolInfo& spool, int active_spool_id);

    VirtualRowList list_;
    std::vector<RowWidgets> row_widgets_; ///< By list slot
};

} // namespace helix::ui
