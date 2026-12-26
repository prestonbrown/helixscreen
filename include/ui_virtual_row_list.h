// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_container_delete_net.h"
#include "ui_virtual_list.h"
#include "ui_widget_ref.h"

#include <cstddef>
#include <functional>
#include <lvgl.h>
#include <sys/types.h>
#include <vector>

namespace helix::ui {

/**
 * @brief A scrolling list that shows any number of entries through a few recycled widgets
 *
 * Owns which entries are on screen, the pool of widgets that show them, the spacers that
 * stand in for the rest, and the pool's end when the widget tree dies. The screen supplies
 * how to build one widget and how to fill one with an entry, and calls populate() when its
 * data changes and update_visible() from the scroller's LV_EVENT_SCROLL.
 *
 * A widget's place in the pool is its slot, fixed for its life; the entry it shows changes
 * as the list scrolls. A screen keeps per-widget data in a vector indexed by slot.
 *
 * Rows are one entry each and measured once from a real row, or, after set_grid(), hold
 * several entries at a height the screen sets. LVGL thread only.
 */
class VirtualRowList : private ContainerDeleteNet {
  public:
    /// What a screen supplies once, at setup(). Only build is required.
    struct Rows {
        /// Creates the widget for slot slot_count() under the container; null on failure.
        std::function<lv_obj_t*(lv_obj_t* container)> build;
        /// Runs after a slot with nothing to show is hidden.
        std::function<void(size_t slot)> parked;
        /// Entries [first, last) are now shown. Runs on every window change and repopulate.
        std::function<void(size_t first, size_t last)> window_changed;
        /// Every widget is gone or about to be: drop the per-slot data.
        std::function<void()> dropped;
    };

    /// Fills slot's widget with entry index. The list shows and hides the widget itself.
    using Bind = std::function<void(size_t slot, size_t index)>;

    static constexpr int kBufferRows = 2; ///< Rows kept beyond each edge of a one-column list

    /**
     * @brief Adopt a container; a different one than before drops the pool built under it
     * @param scroller Scrolling ancestor of @p container, or null when it scrolls itself
     * @return false for a null container
     */
    bool setup(lv_obj_t* container, lv_obj_t* scroller, Rows rows);

    /// Forget the container and every widget without deleting any. A screen whose dropped
    /// hook reaches its own members calls this from its destructor.
    void cleanup();

    /// Hide every row and close the spacers, keeping the pool for the next populate().
    void reset();

    /// Rows of @p columns entries, @p row_height tall. No rows are kept beyond the viewport
    /// and widgets are built only as a window needs them, for entries slow to build.
    void set_grid(int columns, int row_height);

    /// Show @p count entries whose data may all have changed.
    /// @param preserve_scroll Keep the scroll position; otherwise go back to the top
    void populate(size_t count, bool preserve_scroll, const Bind& bind);

    /// Show what the scroll position reaches, filling only the widgets that change entry.
    void update_visible(size_t count, const Bind& bind);

    /// Refill every shown widget in place.
    void refresh(size_t count, const Bind& bind);

    /// Build widgets until the pool holds @p count.
    void ensure_slots(size_t count);

    /// Entries on screen with @p count of them and the list at its top.
    [[nodiscard]] size_t shown_at_top(size_t count) const;

    /// Mark every slot as showing nothing, so the next update_visible() refills them all.
    void forget_shown();

    [[nodiscard]] size_t slot_count() const {
        return slots_.size();
    }
    /// The slot's widget, or null once it has been deleted.
    [[nodiscard]] lv_obj_t* row(size_t slot) const {
        return slots_[slot];
    }
    /// The entry a slot shows, or -1.
    [[nodiscard]] ssize_t index_in(size_t slot) const {
        return shown_[slot];
    }
    /// The slot whose widget is @p row, or -1.
    [[nodiscard]] ssize_t slot_of(const lv_obj_t* row) const;

    /// Entries [first, last) shown now; both -1 when nothing is.
    void visible_range(int& first, int& last) const {
        first = first_row_ < 0 ? -1 : first_row_ * columns_;
        last = first_row_ < 0 ? -1 : last_row_ * columns_;
    }

    [[nodiscard]] lv_obj_t* container() const {
        return container_;
    }

  private:
    [[nodiscard]] int viewport_height() const;
    [[nodiscard]] int row_stride() const;
    [[nodiscard]] int row_count(size_t count) const;
    [[nodiscard]] VirtualWindow window_at(int scroll_y, size_t count) const;
    void create_spacers();
    void fill(size_t slot, size_t index, const Bind& bind);
    void drop_rows();
    void on_netted_container_destroyed() override;

    WidgetRef container_;
    WidgetRef scroller_;
    WidgetRef leading_spacer_; ///< Stands in for the rows above the window
    WidgetRef trailing_spacer_;
    Rows rows_;

    std::vector<WeakWidget> slots_;
    std::vector<ssize_t> shown_; ///< Slot -> entry it shows, -1 for none

    bool grid_ = false;
    int columns_ = 1;
    int row_height_ = 0; ///< Set by set_grid(), else measured; 0 until then

    int first_row_ = -1;
    int last_row_ = -1;
    ssize_t shown_count_ = 0; ///< Entry count of the last pass; -1 forces a full refill

    int last_leading_ = -1;
    int last_trailing_ = -1;
};

} // namespace helix::ui
