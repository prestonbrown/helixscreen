// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_virtual_row_list.h"

#include "print_history_data.h"

#include <functional>
#include <lvgl.h>
#include <vector>

namespace helix::ui {

/**
 * @file ui_history_list_view.h
 * @brief Virtualized list view for print history jobs
 *
 * The rows of a VirtualRowList: builds and fills a history row and reports the
 * tapped job's index.
 */
class HistoryListView {
  public:
    using RowClickCallback = std::function<void(size_t index)>;

    // Setup / Cleanup

    /**
     * @brief Initialize the list view
     * @param container LVGL container where row widgets and spacers are placed
     * @param scroll_parent Scrollable parent to read scroll_y from (may differ from container
     *                      when container is a non-scrollable child of a scrollable parent).
     *                      Pass nullptr to use container as the scroll source.
     * @param on_click Callback invoked when a row is clicked, with data index
     * @return true if setup succeeded
     */
    bool setup(lv_obj_t* container, lv_obj_t* scroll_parent, RowClickCallback on_click);

    /// Hide every row, keeping the pool for the next populate()
    void reset() {
        list_.reset();
    }

    // Population

    /**
     * @brief Populate view with job list
     * @param jobs Job data to display
     * @param preserve_scroll If true, keep current scroll position (for infinite scroll append)
     */
    void populate(const std::vector<PrintHistoryJob>& jobs, bool preserve_scroll = false);

    /**
     * @brief Update visible rows based on scroll position
     * @param jobs Job data vector
     */
    void update_visible(const std::vector<PrintHistoryJob>& jobs);

    // State Queries

    [[nodiscard]] bool is_initialized() const {
        return list_.slot_count() > 0;
    }

    [[nodiscard]] lv_obj_t* container() const {
        return list_.container();
    }

  private:
    void configure_row(lv_obj_t* row, const PrintHistoryJob& job);
    static void on_row_click_static(lv_event_t* e);

    VirtualRowList list_;
    RowClickCallback on_click_;
};

} // namespace helix::ui
