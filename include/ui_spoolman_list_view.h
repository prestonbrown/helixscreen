// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_virtual_row_list.h"

#include "spoolman_types.h"

#include <functional>
#include <lvgl.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace helix::ui {

/// What a row of a list opened to fill a place says about its spool.
struct SpoolRowChoice {
    bool current = false; ///< the place holds it: "Current" instead of Use
    bool refused = false; ///< it cannot go there now: Use is gray
    std::string held_in;  ///< "in Lane 2" where another place holds it
};

/**
 * @file ui_spoolman_list_view.h
 * @brief Virtualized list view for Spoolman spool inventory
 *
 * The rows of a VirtualRowList: builds and fills a spool row.
 *
 * ## Click Handling:
 * Rows are `spool_assign_row`; configure_row() sets each recycled row's user_data to its
 * spool ID. A tap runs on_spoolman_spool_row_clicked, Use on_spoolman_use_clicked.
 */
class SpoolmanListView {
  public:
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

    /// Where each loaded spool is, by spool id ("Lane 2"); read by the rows filled after.
    void set_places(std::unordered_map<int, std::string> places) {
        places_ = std::move(places);
    }

    /// Set while the list fills a place: each row offers Use as @p choice says. Unset, the
    /// rows show the active spool and where each is loaded.
    void set_choosing(std::function<SpoolRowChoice(const SpoolInfo&)> choice) {
        choice_ = std::move(choice);
    }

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
    void configure_row(lv_obj_t* row, const SpoolInfo& spool, int active_spool_id);

    VirtualRowList list_;
    std::unordered_map<int, std::string> places_;
    std::function<SpoolRowChoice(const SpoolInfo&)> choice_;
};

} // namespace helix::ui
