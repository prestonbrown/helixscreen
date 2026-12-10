// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_console_widget.h"

#include "ui_event_safety.h"
#include "ui_panel_console.h"
#include "ui_utils.h"

#include "console_line.h"
#include "grid_layout.h"
#include "panel_widget_registry.h"
#include "src/ui/panel_widgets/content_chrome.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

namespace helix {

namespace {

const lv_font_t* row_font() {
    const lv_font_t* font = theme_manager_get_font("font_mono");
    return font ? font : theme_manager_get_font("font_small");
}

} // namespace

void register_gcode_console_widget() {
    register_widget_factory("gcode_console", [](const std::string& instance_id) {
        return std::make_unique<GCodeConsoleWidget>(instance_id);
    });

    lv_xml_register_event_cb(nullptr, "gcode_console_clicked_cb", GCodeConsoleWidget::clicked_cb);
}

GCodeConsoleWidget::GCodeConsoleWidget(const std::string& instance_id)
    : TiledPanelWidget(instance_id, TileSizing::Content{"", "", "Console", false}) {
    // Added here, not in attach(): the manager parses this tile's XML before
    // attach() runs, and the parser drops a binding whose subject is missing at
    // parse time.
    view_subject_ = instance_subjects().add_int("tail_view", static_cast<int>(View::Icon));
}

GCodeConsoleWidget::~GCodeConsoleWidget() {
    detach();
}

void GCodeConsoleWidget::attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) {
    widget_obj_ = widget_obj;
    parent_screen_ = parent_screen;

    rows_ = lv_obj_find_by_name(widget_obj_, "gcode_console_tail_rows");
    install_delete_hook(widget_obj_);
}

void GCodeConsoleWidget::detach() {
    stop_listening();
    tail_active_ = false;
    if (widget_obj_) {
        publish_view();
    }
    uninstall_delete_hook();
    widget_obj_ = nullptr;
    rows_ = nullptr;
    parent_screen_ = nullptr;
}

void GCodeConsoleWidget::on_hooked_root_deleted() {
    stop_listening();
    widget_obj_ = nullptr;
    rows_ = nullptr;
    parent_screen_ = nullptr;
}

void GCodeConsoleWidget::on_activate() {
    if (tail_active_) {
        listen();
    }
}

void GCodeConsoleWidget::on_deactivate() {
    // Off screen the tail needs no live lines; the model refetches the store
    // when a tail next holds it.
    stop_listening();
}

void GCodeConsoleWidget::on_size_changed(int colspan, int rowspan, int width_px, int height_px) {
    sizing_.measure_and_publish(width_px, height_px);

    const lv_font_t* font = row_font();
    const int line_h = line_px(font);
    // One extra so a partial row fills the top edge instead of leaving a gap.
    max_rows_ = line_h > 0 ? static_cast<size_t>(height_px / line_h) + 1 : MAX_LINES;

    constexpr int kCell = GridLayout::TRACKS_PER_CELL;
    set_tail_active(rowspan >= 2 * kCell && colspan >= kCell);
}

void GCodeConsoleWidget::set_tail_active(bool active) {
    active = active && rows_ != nullptr;
    if (active == tail_active_) {
        if (active) {
            rebuild_rows();
        }
        return;
    }

    tail_active_ = active;
    if (active) {
        listen();
        rebuild_rows();
    } else {
        stop_listening();
        helix::ui::safe_clean_children(rows_);
    }
    publish_view();
}

void GCodeConsoleWidget::listen() {
    if (hold_id_ != 0) {
        return;
    }
    hold_id_ = gcode_console_model::hold(
        [this](gcode_console_model::Change change) { on_lines_changed(change); });
}

void GCodeConsoleWidget::stop_listening() {
    if (hold_id_ == 0) {
        return;
    }
    gcode_console_model::release(hold_id_);
    hold_id_ = 0;
}

void GCodeConsoleWidget::on_lines_changed(gcode_console_model::Change change) {
    if (!tail_active_ || !rows_) {
        return;
    }
    if (change == gcode_console_model::Change::Appended) {
        append_row();
    } else {
        rebuild_rows();
    }
    publish_view();
}

void GCodeConsoleWidget::append_row() {
    const auto& lines = gcode_console_model::lines();
    if (lines.empty()) {
        return;
    }
    create_row(lines.back());
    // Rows are oldest-first, so the one past the visible budget is child 0.
    // Bounded because the deferred delete is a no-op during shutdown.
    const uint32_t count = lv_obj_get_child_count(rows_);
    for (uint32_t i = static_cast<uint32_t>(max_rows_); i < count; ++i) {
        helix::ui::safe_delete_deferred_raw(lv_obj_get_child(rows_, 0));
    }
}

void GCodeConsoleWidget::rebuild_rows() {
    if (!rows_) {
        return;
    }
    helix::ui::safe_clean_children(rows_);
    if (hold_id_ == 0) {
        return;
    }
    const auto& lines = gcode_console_model::lines();
    const size_t start = lines.size() > max_rows_ ? lines.size() - max_rows_ : 0;
    for (size_t i = start; i < lines.size(); ++i) {
        create_row(lines[i]);
    }
}

void GCodeConsoleWidget::create_row(const Entry& entry) {
    // Streaming log rows: count and content come from the printer as it talks,
    // so they are built here rather than declared, as in the console overlay.
    lv_obj_t* row = lv_spangroup_create(rows_);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_style_text_font(row, row_font(), 0);
    lv_spangroup_set_max_lines(row, 1);
    lv_spangroup_set_overflow(row, LV_SPAN_OVERFLOW_ELLIPSIS);
    lv_obj_set_clickable(row, false);
    lv_obj_set_event_bubble(row, true);

    const bool is_command = entry.type == Entry::Type::COMMAND;
    for (const auto& run :
         helix::ui::console_line_spans(entry.message, is_command, entry.is_error)) {
        lv_span_t* span = lv_spangroup_add_span(row);
        lv_span_set_text(span, run.text.c_str());
        lv_style_set_text_color(lv_span_get_style(span), theme_manager_get_color(run.color_token));
    }
    lv_spangroup_refresh(row);
}

void GCodeConsoleWidget::publish_view() {
    View view = View::Icon;
    if (tail_active_) {
        view = hold_id_ == 0 || gcode_console_model::lines().empty() ? View::TailEmpty : View::Tail;
    }
    lv_subject_set_int(view_subject_, static_cast<int>(view));
}

void GCodeConsoleWidget::handle_click() {
    get_global_console_panel().show(parent_screen_);
}

void GCodeConsoleWidget::clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[GCodeConsoleWidget] clicked_cb");
    auto* self = panel_widget_from_event<GCodeConsoleWidget>(e);
    if (self) {
        self->record_interaction();
        self->handle_click();
    }
    LVGL_SAFE_EVENT_CB_END();
}

} // namespace helix
