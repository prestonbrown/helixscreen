// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_virtual_row_list.h"

#include <spdlog/spdlog.h>

#include <algorithm>

namespace helix::ui {

namespace {
/// Stands in for a row that measured no height, so the window stays bounded.
constexpr int kUnmeasuredRowHeight = 44;
} // namespace

bool VirtualRowList::setup(lv_obj_t* container, lv_obj_t* scroller, Rows rows) {
    if (!container) {
        spdlog::error("[VirtualRowList] Cannot setup - null container");
        return false;
    }
    // A different container means the tree the pool was built under is gone: a hot-reload
    // rebuild re-creates it under the same surviving panel. Retargeting drops that pool,
    // through the old hooks, before the new tree is adopted.
    retarget_container_net(container);
    container_ = container;
    scroller_ = scroller ? scroller : container;
    rows_ = std::move(rows);
    return true;
}

void VirtualRowList::cleanup() {
    detach_container_net();
    on_netted_container_destroyed();
}

void VirtualRowList::on_netted_container_destroyed() {
    container_ = nullptr;
    scroller_ = nullptr;
    drop_rows();
}

void VirtualRowList::drop_rows() {
    slots_.clear();
    shown_.clear();
    leading_spacer_ = nullptr;
    trailing_spacer_ = nullptr;
    first_row_ = last_row_ = -1;
    shown_count_ = 0;
    row_height_ = 0;
    last_leading_ = last_trailing_ = -1;
    if (rows_.dropped) {
        rows_.dropped();
    }
}

void VirtualRowList::reset() {
    for (lv_obj_t* row : slots_) {
        if (row) {
            lv_obj_set_hidden(row, true);
        }
    }
    forget_shown();
    shown_count_ = 0;
    if (container_) {
        sync_list_spacers(container_, leading_spacer_, trailing_spacer_, VirtualWindow{},
                          last_leading_, last_trailing_);
    }
}

void VirtualRowList::forget_shown() {
    std::fill(shown_.begin(), shown_.end(), static_cast<ssize_t>(-1));
    first_row_ = last_row_ = -1;
}

void VirtualRowList::set_grid(int columns, int row_height) {
    grid_ = true;
    columns_ = std::max(1, columns);
    row_height_ = row_height;
}

int VirtualRowList::viewport_height() const {
    // A list that is hidden, or not laid out yet, can measure its whole content as its own
    // height; no more than a screenful is ever in view.
    return std::min(lv_obj_get_height(scroller_),
                    lv_display_get_vertical_resolution(lv_obj_get_display(scroller_)));
}

int VirtualRowList::row_stride() const {
    return (row_height_ > 0 ? row_height_ : kUnmeasuredRowHeight) +
           lv_obj_get_style_pad_row(container_, LV_PART_MAIN);
}

int VirtualRowList::row_count(size_t count) const {
    const size_t columns = static_cast<size_t>(columns_);
    return static_cast<int>((count + columns - 1) / columns);
}

VirtualWindow VirtualRowList::window_at(int scroll_y, size_t count) const {
    return compute_window(scroll_y, viewport_height(), row_stride(), row_count(count),
                          grid_ ? 0 : kBufferRows);
}

size_t VirtualRowList::shown_at_top(size_t count) const {
    if (!container_) {
        return 0;
    }
    return std::min(count, static_cast<size_t>(window_at(0, count).last * columns_));
}

void VirtualRowList::create_spacers() {
    for (WidgetRef* spacer : {&leading_spacer_, &trailing_spacer_}) {
        if (!*spacer) {
            lv_obj_t* obj = lv_obj_create(container_);
            lv_obj_remove_style_all(obj);
            lv_obj_set_clickable(obj, false);
            lv_obj_set_size(obj, lv_pct(100), 0);
            *spacer = obj;
        }
    }
}

void VirtualRowList::ensure_slots(size_t count) {
    if (!container_ || !rows_.build) {
        return;
    }
    create_spacers();
    while (slots_.size() < count) {
        lv_obj_t* row = rows_.build(container_);
        if (!row) {
            return;
        }
        lv_obj_set_hidden(row, true); // XML_HIDDEN_OK: pooled row, shown by show_window
        slots_.emplace_back(row);
        shown_.push_back(-1);
    }
}

void VirtualRowList::fill(size_t slot, size_t index, const Bind& bind) {
    if (lv_obj_t* row = slots_[slot]) {
        bind(slot, index);
        lv_obj_set_hidden(row, false);
    }
}

void VirtualRowList::populate(size_t count, bool preserve_scroll, const Bind& bind) {
    if (!container_) {
        return;
    }
    create_spacers();

    if (!grid_ && row_height_ == 0 && count > 0) {
        ensure_slots(1);
        if (!slots_.empty()) {
            fill(0, 0, bind);
            lv_obj_update_layout(container_);
            row_height_ = slots_[0] ? lv_obj_get_height(slots_[0]) : 0;
        }
    }

    // Refill every widget. One that stays on screen keeps its entry, so a press held on it
    // still releases onto the same index; a list going back to the top fills in order.
    shown_count_ = -1;
    first_row_ = last_row_ = -1;
    if (!preserve_scroll) {
        std::fill(shown_.begin(), shown_.end(), static_cast<ssize_t>(-1));
    }

    if (!grid_) {
        // Sized for every scroll position now, so scrolling builds nothing. The viewport is
        // read from a laid-out scroller; one that was just unhidden has no height yet.
        lv_obj_update_layout(scroller_);
        ensure_slots(
            pool_rows_for_viewport(viewport_height(), row_stride(), row_count(count), kBufferRows));
    }

    // Before the window is read, so only the rows that will show are filled.
    if (!preserve_scroll) {
        lv_obj_scroll_to_y(scroller_, 0, LV_ANIM_OFF);
    }
    update_visible(count, bind);

    if (preserve_scroll) {
        // A list that shrank can be scrolled past its new end. The layout pass clamps it;
        // show the rows that brings into view.
        lv_obj_update_layout(scroller_);
        update_visible(count, bind);
    }
}

void VirtualRowList::update_visible(size_t count, const Bind& bind) {
    // The spacers exist from the first populate() on; before it there is nothing to scroll.
    if (!container_ || !leading_spacer_ || count == 0) {
        reset();
        return;
    }

    const VirtualWindow win = window_at(lv_obj_get_scroll_y(scroller_), count);
    const bool refill_all = shown_count_ != static_cast<ssize_t>(count);
    if (!refill_all && win.first == first_row_ && win.last == last_row_) {
        return;
    }
    shown_count_ = static_cast<ssize_t>(count);

    const size_t first = static_cast<size_t>(win.first * columns_);
    const size_t last = std::min(count, static_cast<size_t>(win.last * columns_));
    spdlog::trace("[VirtualRowList] Showing {}-{} of {}", first, last, count);

    sync_list_spacers(container_, leading_spacer_, trailing_spacer_, win, last_leading_,
                      last_trailing_);
    // Only a grid, or a viewport that grew since populate(), builds here.
    ensure_slots(last - first);
    show_window(
        container_, shown_, static_cast<int>(first), static_cast<int>(last), refill_all,
        [this](size_t slot) -> lv_obj_t* { return slots_[slot]; },
        [&](size_t slot, ssize_t index) { fill(slot, static_cast<size_t>(index), bind); },
        [this](size_t slot) {
            if (lv_obj_t* row = slots_[slot]) {
                lv_obj_set_hidden(row, true);
            }
            if (rows_.parked) {
                rows_.parked(slot);
            }
        });

    first_row_ = win.first;
    last_row_ = win.last;
    if (rows_.window_changed) {
        rows_.window_changed(first, last);
    }
}

void VirtualRowList::refresh(size_t count, const Bind& bind) {
    for (size_t slot = 0; slot < slots_.size(); slot++) {
        const ssize_t index = shown_[slot];
        if (index >= 0 && static_cast<size_t>(index) < count) {
            fill(slot, static_cast<size_t>(index), bind);
        }
    }
}

ssize_t VirtualRowList::slot_of(const lv_obj_t* row) const {
    for (size_t slot = 0; slot < slots_.size(); slot++) {
        if (row && slots_[slot].get() == row) {
            return static_cast<ssize_t>(slot);
        }
    }
    return -1;
}

} // namespace helix::ui
