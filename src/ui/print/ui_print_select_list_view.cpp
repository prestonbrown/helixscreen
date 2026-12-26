// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_select_list_view.h"

#include "ui_panel_print_select.h" // For PrintFileData

#include "core/gcode_filename.h"
#include "core/subject.h"
#include "display_format.h"
#include "display_settings_manager.h"
#include "system/subject_registry.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <cstring>

using helix::gcode::strip_gcode_extension;

namespace helix::ui {

// Construction / Destruction

PrintSelectListView::PrintSelectListView() {
    spdlog::trace("[PrintSelectListView] Constructed");
}

PrintSelectListView::~PrintSelectListView() {
    cleanup();
    spdlog::trace("[PrintSelectListView] Destroyed");
}

// Setup / Cleanup

bool PrintSelectListView::setup(lv_obj_t* container, FileClickCallback on_file_click,
                                MetadataFetchCallback on_metadata_fetch) {
    VirtualRowList::Rows rows;
    rows.build = [this](lv_obj_t* parent) { return build_row(parent); };
    rows.window_changed = std::move(on_metadata_fetch);
    rows.dropped = [this] { drop_row_data(); };
    if (!list_.setup(container, nullptr, std::move(rows))) {
        return false;
    }
    on_file_click_ = std::move(on_file_click);
    return true;
}

void PrintSelectListView::drop_row_data() {
    // Reset subjects - this properly removes all attached observers.
    // We reset each subject instead of calling lv_observer_delete() because
    // widget-bound observers can be auto-removed by LVGL when widgets are
    // deleted, leaving dangling pointers.
    if (lv_is_initialized()) {
        for (auto& data : row_data_) {
            if (data) {
                data->filename_subject.reset();
                data->size_subject.reset();
                data->modified_subject.reset();
                data->time_subject.reset();
            }
        }
    }

    row_data_.clear();
}

void PrintSelectListView::cleanup() {
    list_.cleanup();
}

// Pool Initialization

lv_obj_t* PrintSelectListView::build_row(lv_obj_t* container) {
    const char* attrs[] = {"filename", "",           "file_size", "",  "modified_date",
                           "",         "print_time", "",          NULL};

    lv_obj_t* row = static_cast<lv_obj_t*>(lv_xml_create(container, "print_file_list_row", attrs));
    if (!row) {
        return nullptr;
    }

    // Attach click handler ONCE at pool creation
    lv_obj_add_event_cb(row, on_row_clicked, LV_EVENT_CLICKED, this);

    auto data = std::make_unique<ListRowWidgetData>();

    data->filename_subject.init_string(data->filename_buf, nullptr, sizeof(data->filename_buf), "");
    data->size_subject.init_string(data->size_buf, nullptr, sizeof(data->size_buf), "--");
    data->modified_subject.init_string(data->modified_buf, nullptr, sizeof(data->modified_buf),
                                       "--");
    data->time_subject.init_string(data->time_buf, nullptr, sizeof(data->time_buf), "--");

    lv_obj_t* filename_label = helix::ui::find_required(row, "row_filename", "PrintSelectListView");
    if (filename_label) {
        data->filename_observer = lv_label_bind_text(filename_label, &data->filename_subject, "%s");
    }

    lv_obj_t* size_label = helix::ui::find_required(row, "row_size", "PrintSelectListView");
    if (size_label) {
        data->size_observer = lv_label_bind_text(size_label, &data->size_subject, "%s");
    }

    lv_obj_t* modified_label = helix::ui::find_required(row, "row_modified", "PrintSelectListView");
    if (modified_label) {
        data->modified_observer = lv_label_bind_text(modified_label, &data->modified_subject, "%s");
    }

    lv_obj_t* time_label = helix::ui::find_required(row, "row_print_time", "PrintSelectListView");
    if (time_label) {
        data->time_observer = lv_label_bind_text(time_label, &data->time_subject, "%s");
    }

    // Find status display widgets (controlled programmatically, no subject binding)
    data->status_printing_icon =
        helix::ui::find_required(row, "status_printing", "PrintSelectListView");
    data->status_success_container =
        helix::ui::find_required(row, "status_success_container", "PrintSelectListView");
    data->status_success_count =
        helix::ui::find_required(row, "status_success_count", "PrintSelectListView");
    data->status_failed_icon =
        helix::ui::find_required(row, "status_failed", "PrintSelectListView");
    data->status_cancelled_icon =
        helix::ui::find_required(row, "status_cancelled", "PrintSelectListView");

    row_data_.push_back(std::move(data));
    return row;
}

// Row Configuration

void PrintSelectListView::configure_row(size_t slot, const PrintFileData& file) {
    ListRowWidgetData* data = row_data_[slot].get();

    if (file.is_dir)
        helix::gcode::note_displayed_filename(file.filename);
    std::string display_name = file.is_dir ? helix::gcode::compose_hangul(file.filename) + "/"
                                           : strip_gcode_extension(file.filename);

    // Update labels via subjects. A metadata refresh re-applies every row, so
    // unchanged text and indicators must not redraw it.
    copy_string_if_changed(&data->filename_subject, display_name.c_str());
    copy_string_if_changed(&data->size_subject, file.size_str.c_str());
    const std::string modified =
        file.modified_timestamp > 0
            ? helix::display_format::format_modified_date(file.modified_timestamp)
            : "";
    copy_string_if_changed(&data->modified_subject, modified.c_str());
    copy_string_if_changed(&data->time_subject, file.print_time_str.c_str());

    // One status indicator for the file's history; directories have none.
    const FileHistoryStatus status =
        file.is_dir ? FileHistoryStatus::NEVER_PRINTED : file.history_status;
    const auto show = [](lv_obj_t* obj, bool shown) {
        if (obj) {
            lv_obj_set_hidden(obj, !shown);
        }
    };
    show(data->status_printing_icon, status == FileHistoryStatus::CURRENTLY_PRINTING);
    show(data->status_failed_icon, status == FileHistoryStatus::FAILED);
    show(data->status_cancelled_icon, status == FileHistoryStatus::CANCELLED);
    const bool completed = status == FileHistoryStatus::COMPLETED && data->status_success_count;
    if (completed) {
        // Count of successful prints, e.g. "3"
        char count_buf[8];
        snprintf(count_buf, sizeof(count_buf), "%d", file.success_count);
        if (std::strcmp(lv_label_get_text(data->status_success_count), count_buf) != 0) {
            // DECLARATIVE_OK: a recycled pool row rebound to the file it now shows
            lv_label_set_text(data->status_success_count, count_buf);
        }
    }
    show(data->status_success_container, completed);
}

// Population / Visibility

void PrintSelectListView::populate(const std::vector<PrintFileData>& file_list,
                                   bool preserve_scroll) {
    list_.populate(
        file_list.size(), preserve_scroll,
        [this, &file_list](size_t slot, size_t index) { configure_row(slot, file_list[index]); });
}

void PrintSelectListView::update_visible(const std::vector<PrintFileData>& file_list) {
    list_.update_visible(file_list.size(), [this, &file_list](size_t slot, size_t index) {
        configure_row(slot, file_list[index]);
    });
}

void PrintSelectListView::refresh_content(const std::vector<PrintFileData>& file_list) {
    list_.refresh(file_list.size(), [this, &file_list](size_t slot, size_t index) {
        configure_row(slot, file_list[index]);
    });
}

// Animation

void PrintSelectListView::animate_entrance() {
    if (!DisplaySettingsManager::instance().get_animations_enabled()) {
        for (size_t i = 0; i < list_.slot_count(); i++) {
            lv_obj_t* row = list_.row(i);
            if (row && !lv_obj_is_hidden(row)) {
                lv_obj_set_style_translate_y(row, 0, LV_PART_MAIN);
                lv_obj_set_style_opa(row, LV_OPA_COVER, LV_PART_MAIN);
            }
        }
        spdlog::debug("[PrintSelectListView] Animations disabled - showing rows instantly");
        return;
    }

    size_t animated_count = 0;
    for (size_t i = 0; i < list_.slot_count() && animated_count < kMaxAnimatedRows; i++) {
        lv_obj_t* row = list_.row(i);

        if (!row || lv_obj_is_hidden(row)) {
            continue;
        }

        lv_obj_set_style_translate_y(row, kSlideOffsetY, LV_PART_MAIN);
        lv_obj_set_style_opa(row, LV_OPA_TRANSP, LV_PART_MAIN);

        int32_t delay = static_cast<int32_t>(animated_count) * kStaggerDelayMs;

        lv_anim_t slide_anim;
        lv_anim_init(&slide_anim);
        lv_anim_set_var(&slide_anim, row);
        lv_anim_set_values(&slide_anim, kSlideOffsetY, 0);
        lv_anim_set_duration(&slide_anim, kEntranceDurationMs);
        lv_anim_set_delay(&slide_anim, delay);
        lv_anim_set_path_cb(&slide_anim, lv_anim_path_ease_out);
        lv_anim_set_exec_cb(&slide_anim, [](void* obj, int32_t value) {
            lv_obj_set_style_translate_y(static_cast<lv_obj_t*>(obj), value, LV_PART_MAIN);
        });
        lv_anim_start(&slide_anim);

        lv_anim_t fade_anim;
        lv_anim_init(&fade_anim);
        lv_anim_set_var(&fade_anim, row);
        lv_anim_set_values(&fade_anim, LV_OPA_TRANSP, LV_OPA_COVER);
        lv_anim_set_duration(&fade_anim, kEntranceDurationMs);
        lv_anim_set_delay(&fade_anim, delay);
        lv_anim_set_path_cb(&fade_anim, lv_anim_path_ease_out);
        lv_anim_set_exec_cb(&fade_anim, [](void* obj, int32_t value) {
            lv_obj_set_style_opa(static_cast<lv_obj_t*>(obj), static_cast<lv_opa_t>(value),
                                 LV_PART_MAIN);
        });
        lv_anim_start(&fade_anim);

        animated_count++;
    }

    spdlog::debug("[PrintSelectListView] Entrance animation started ({} rows)", animated_count);
}

// Static Callbacks

void PrintSelectListView::on_row_clicked(lv_event_t* e) {
    auto* self = static_cast<PrintSelectListView*>(lv_event_get_user_data(e));
    auto* row = static_cast<lv_obj_t*>(lv_event_get_current_target(e));

    const ssize_t slot = self->list_.slot_of(row);
    const ssize_t index = slot < 0 ? -1 : self->list_.index_in(static_cast<size_t>(slot));
    if (index >= 0 && self->on_file_click_) {
        self->on_file_click_(static_cast<size_t>(index));
    }
}

} // namespace helix::ui
