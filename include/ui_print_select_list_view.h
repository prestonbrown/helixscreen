// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_virtual_row_list.h"

#include "core/subject.h"

#include <functional>
#include <lvgl.h>
#include <memory>
#include <string>
#include <vector>

struct PrintFileData;

namespace helix::ui {

/**
 * @file ui_print_select_list_view.h
 * @brief Virtualized list view for print file selection
 *
 * The rows of a VirtualRowList: builds and fills a file row, with per-row subjects for
 * its text, and animates the rows in when the list is populated.
 */

/**
 * @brief Per-row widget data for declarative text binding
 */
struct ListRowWidgetData {
    helix::Subject filename_subject{};
    char filename_buf[128] = {0};

    helix::Subject size_subject{};
    char size_buf[16] = {0};

    helix::Subject modified_subject{};
    char modified_buf[32] = {0};

    helix::Subject time_subject{};
    char time_buf[32] = {0};

    // Observer handles (saved for cleanup before DELETE)
    lv_observer_t* filename_observer = nullptr;
    lv_observer_t* size_observer = nullptr;
    lv_observer_t* modified_observer = nullptr;
    lv_observer_t* time_observer = nullptr;

    // Status display refs (no subject binding - controlled programmatically)
    lv_obj_t* status_printing_icon = nullptr;
    lv_obj_t* status_success_container = nullptr;
    lv_obj_t* status_success_count = nullptr;
    lv_obj_t* status_failed_icon = nullptr;
    lv_obj_t* status_cancelled_icon = nullptr;
};

/**
 * @brief Callback for file/directory clicks
 */
using FileClickCallback = std::function<void(size_t file_index)>;

/**
 * @brief Callback to trigger metadata fetch for visible range
 */
using MetadataFetchCallback = std::function<void(size_t start, size_t end)>;

/**
 * @brief Virtualized list view with widget pooling
 */
class PrintSelectListView {
  public:
    PrintSelectListView();
    ~PrintSelectListView();

    // Configuration

    static constexpr int32_t kEntranceDurationMs = 150; ///< Animation duration for row entrance
    static constexpr int32_t kStaggerDelayMs = 40;      ///< Delay between row animations
    static constexpr int32_t kSlideOffsetY = 15;        ///< Initial Y offset for slide animation
    static constexpr size_t kMaxAnimatedRows = 10;      ///< Max rows to animate at once

    // Setup

    /**
     * @brief Initialize the list view with container and callbacks
     * @param container Scrollable container widget for rows
     * @param on_file_click Callback when row is clicked
     * @param on_metadata_fetch Callback to fetch metadata for visible range
     * @return true if setup succeeded
     */
    bool setup(lv_obj_t* container, FileClickCallback on_file_click,
               MetadataFetchCallback on_metadata_fetch);

    /**
     * @brief Clean up resources (observers, spacers)
     */
    void cleanup();

    // Population

    /**
     * @brief Populate view with file list
     * @param file_list Reference to file data vector
     * @param preserve_scroll If true, preserve scroll position; otherwise reset to top
     *
     * Resets the visible range, updates visible rows, then restores the scroll
     * position or resets it to the top.
     */
    void populate(const std::vector<PrintFileData>& file_list, bool preserve_scroll = false);

    /**
     * @brief Update visible rows based on scroll position
     * @param file_list Reference to file data vector
     */
    void update_visible(const std::vector<PrintFileData>& file_list);

    /**
     * @brief Refresh content of visible rows without repositioning
     * @param file_list Reference to file data vector
     */
    void refresh_content(const std::vector<PrintFileData>& file_list);

    /**
     * @brief Animate visible rows with staggered entrance
     *
     * Each row slides up and fades in with a staggered delay.
     */
    void animate_entrance();

    // State Queries

    [[nodiscard]] bool is_initialized() const {
        return list_.slot_count() > 0;
    }

    /// File indices [start, end) shown now; both -1 when none are
    void get_visible_range(int& start, int& end) const {
        list_.visible_range(start, end);
    }

  private:
    VirtualRowList list_;
    std::vector<std::unique_ptr<ListRowWidgetData>> row_data_; ///< By list slot

    FileClickCallback on_file_click_;

    lv_obj_t* build_row(lv_obj_t* container);
    void configure_row(size_t slot, const PrintFileData& file);
    /// Drops the per-row data once the rows are gone.
    void drop_row_data();

    static void on_row_clicked(lv_event_t* e);
};

} // namespace helix::ui
