// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "src/ui/panel_widgets/gcode_console_model.h"
#include "src/ui/panel_widgets/tiled_panel_widget.h"

#include <string>

namespace helix {

/// Console tile. Below two cells tall, or narrower than one cell, it is the
/// adaptive icon tile; at two cells or taller and a cell wide it shows a live
/// tail of the G-code console output. Either face opens the full console
/// overlay when tapped. The lines come from gcode_console_model, shared by
/// every copy; a copy keeps only its rows and view.
class GCodeConsoleWidget : public TiledPanelWidget {
    friend class GCodeConsoleWidgetTestAccess;

  public:
    /// What the tile draws, published on its view subject for XML to bind.
    enum class View : int { Icon = 0, TailEmpty = 1, Tail = 2 };

    /// Lines kept for the tail (gcode_console_model::kMaxLines).
    static constexpr size_t MAX_LINES = gcode_console_model::kMaxLines;

    explicit GCodeConsoleWidget(const std::string& instance_id);
    ~GCodeConsoleWidget() override;

    void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) override;
    void detach() override;
    void on_activate() override;
    void on_deactivate() override;

    void on_size_changed(int colspan, int rowspan, int width_px, int height_px) override;

    static void clicked_cb(lv_event_t* e);

  protected:
    void on_hooked_root_deleted() override;

  private:
    using Entry = gcode_console_model::Entry;

    lv_obj_t* widget_obj_ = nullptr;
    lv_obj_t* rows_ = nullptr;
    lv_obj_t* parent_screen_ = nullptr;

    void handle_click();

    void set_tail_active(bool active);
    /// Hold the model while the tail is live and on screen; idempotent.
    void listen();
    void stop_listening();
    void on_lines_changed(gcode_console_model::Change change);
    void append_row();
    void rebuild_rows();
    void create_row(const Entry& entry);
    void publish_view();

    bool tail_active_ = false;
    size_t max_rows_ = MAX_LINES;
    /// The model hold id, 0 while not listening.
    int hold_id_ = 0;

    /// This copy's View, bound as `${inst}_tail_view`.
    lv_subject_t* view_subject_ = nullptr;
};

void register_gcode_console_widget();

} // namespace helix
