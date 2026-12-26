// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_history_list_view.h"

#include "core/gcode_filename.h"
#include "display_format.h"
#include "filament_chip_model.h"
#include "format_utils.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"

namespace helix::ui {

bool HistoryListView::setup(lv_obj_t* container, lv_obj_t* scroll_parent,
                            RowClickCallback on_click) {
    VirtualRowList::Rows rows;
    rows.build = [this](lv_obj_t* parent) {
        auto* row = static_cast<lv_obj_t*>(lv_xml_create(parent, "history_list_row", nullptr));
        if (row) {
            lv_obj_add_event_cb(row, on_row_click_static, LV_EVENT_CLICKED, this);
        }
        return row;
    };
    if (!list_.setup(container, scroll_parent, std::move(rows))) {
        return false;
    }
    on_click_ = std::move(on_click);
    return true;
}

// Static Callbacks

void HistoryListView::on_row_click_static(lv_event_t* e) {
    auto* view = static_cast<HistoryListView*>(lv_event_get_user_data(e));
    auto* row = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    const ssize_t slot = view->list_.slot_of(row);
    const ssize_t index = slot < 0 ? -1 : view->list_.index_in(static_cast<size_t>(slot));
    if (index >= 0 && view->on_click_) {
        view->on_click_(static_cast<size_t>(index));
    }
}

// Row Configuration

// Status color helper (duplicated from HistoryListPanel to keep view self-contained)
static const char* get_status_color(PrintJobStatus status) {
    switch (status) {
    case PrintJobStatus::COMPLETED:
        return "#00C853"; // Green
    case PrintJobStatus::CANCELLED:
        return "#FF9800"; // Orange
    case PrintJobStatus::ERROR:
        return "#F44336"; // Red
    case PrintJobStatus::IN_PROGRESS:
        return "#2196F3"; // Blue
    default:
        return "#9E9E9E"; // Gray
    }
}

void HistoryListView::configure_row(lv_obj_t* row, const PrintHistoryJob& job) {
    lv_obj_t* filename_label = helix::ui::find_required(row, "row_filename", "HistoryListView");
    if (filename_label) {
        const std::string shown = helix::gcode::strip_slicer_suffix(job.filename);
        helix::gcode::note_displayed_filename(shown);
        // DECLARATIVE_OK: a recycled pool row rebound to the job it now shows
        lv_label_set_text(filename_label, shown.c_str());
    }

    lv_obj_t* date_label = helix::ui::find_required(row, "row_date", "HistoryListView");
    if (date_label) {
        // DECLARATIVE_OK: a recycled pool row rebound to the job it now shows
        lv_label_set_text(date_label, helix::display_format::format_modified_date(
                                          static_cast<time_t>(job.start_time))
                                          .c_str());
    }

    lv_obj_t* duration_label = helix::ui::find_required(row, "row_duration", "HistoryListView");
    if (duration_label) {
        // DECLARATIVE_OK: a recycled pool row rebound to the job it now shows
        lv_label_set_text(duration_label,
                          helix::format::duration(static_cast<int>(job.print_duration)).c_str());
    }

    lv_obj_t* filament_label = helix::ui::find_required(row, "row_filament", "HistoryListView");
    if (filament_label) {
        const std::string materials = helix::filament_type_text(job.filament_type);
        // DECLARATIVE_OK: a recycled pool row rebound to the job it now shows
        lv_label_set_text(filament_label, materials.empty() ? lv_tr("Unknown") : materials.c_str());
    }

    const char* status_text = lv_tr(status_to_label(job.status));
    const char* status_color = get_status_color(job.status);

    lv_obj_t* status_label = helix::ui::find_required(row, "row_status", "HistoryListView");
    if (status_label) {
        // DECLARATIVE_OK: a recycled pool row rebound to the job it now shows
        lv_label_set_text(status_label, status_text);
        lv_color_t color = theme_manager_parse_hex_color(status_color);
        // DECLARATIVE_OK: a recycled pool row rebound to the job it now shows
        lv_obj_set_style_text_color(status_label, color, LV_PART_MAIN);
    }

    // Status bar color (left edge indicator)
    lv_obj_t* status_bar = helix::ui::find_required(row, "status_bar", "HistoryListView");
    if (status_bar) {
        lv_color_t color = theme_manager_parse_hex_color(status_color);
        // DECLARATIVE_OK: a recycled pool row rebound to the job it now shows
        lv_obj_set_style_bg_color(status_bar, color, LV_PART_MAIN);
    }
}

// Population / Visibility

void HistoryListView::populate(const std::vector<PrintHistoryJob>& jobs, bool preserve_scroll) {
    list_.populate(jobs.size(), preserve_scroll, [this, &jobs](size_t slot, size_t index) {
        configure_row(list_.row(slot), jobs[index]);
    });
}

void HistoryListView::update_visible(const std::vector<PrintHistoryJob>& jobs) {
    list_.update_visible(jobs.size(), [this, &jobs](size_t slot, size_t index) {
        configure_row(list_.row(slot), jobs[index]);
    });
}

} // namespace helix::ui
