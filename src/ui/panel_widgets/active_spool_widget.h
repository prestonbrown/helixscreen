// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_widget_ref.h"

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "src/ui/panel_widgets/tiled_panel_widget.h"

#include <memory>

namespace helix {
class IMoonrakerAPI;

class ActiveSpoolWidget : public TiledPanelWidget {
  public:
    ActiveSpoolWidget(const std::string& instance_id, IMoonrakerAPI* api);
    ~ActiveSpoolWidget() override;

    void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) override;
    void detach() override;
    void on_size_changed(int colspan, int rowspan, int width_px, int height_px) override;
    /// The wide row lays itself out in any box it is given; the compact form
    /// is a sized tile and refuses what TileSizing cannot draw.
    bool fits_at(int width_px, int height_px) const override {
        return is_wide_at(width_px, height_px) || sizing_.fits(width_px, height_px);
    }
    static void clicked_cb(lv_event_t* e);

  private:
    IMoonrakerAPI* api_;

    helix::ui::WidgetRef widget_obj_;
    helix::ui::WidgetRef parent_screen_;

    helix::ui::WidgetRef spool_compact_;

    helix::ui::WidgetRef spool_wide_;

    /// 1 while this copy's box shows the wide row, bound as `${inst}_wide`. The
    /// spool's texts are shared, from active_spool_model.
    lv_subject_t* wide_subject_ = nullptr;

    ObserverGuard spool_color_observer_;
    ObserverGuard current_slot_observer_;
    ObserverGuard slots_version_observer_;

    // MUST stay declared after the last observer:
    // reverse-declaration destruction tears it down before any of them,
    // invalidating every captured token before any observer destructs. Without
    // this, queued observer callbacks captured via tok.defer() see
    // token.expired() == false after the observers are already gone and
    // dereference a half-destroyed widget. See temp_stack_widget.h.
    helix::AsyncLifetimeGuard lifetime_;

    bool is_wide_ = false;

    /// Wide once the box holds the text row beside a full-size spool.
    static bool is_wide_at(int width_px, int height_px);
    static int wide_spool_edge();

    void update_spool_display();
    void resize_spool_canvases();
    void handle_clicked();
    void open_external_spool_edit();
};

} // namespace helix
