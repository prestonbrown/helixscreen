// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_widget_ref.h"

#include "core/observer_guard.h"
#include "json_fwd.h"
#include "panel_widget.h"
#include "tips_manager.h"

namespace helix {

class TipsWidget : public PanelWidget {
  public:
    explicit TipsWidget(const std::string& instance_id);
    ~TipsWidget() override;

    void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) override;
    void detach() override;
    void on_activate() override;
    void on_deactivate() override;
    void on_size_changed(int colspan, int rowspan, int width_px, int height_px) override;
    void set_config(const nlohmann::json& config) override;
    bool has_edit_configure() const override {
        return true;
    }
    /// Flips whether featured lines replace the tips, saves it and asks for a rebuild.
    bool on_edit_configure() override;
    /// Refuses a width whose title column cannot hold the widest unbreakable run of any tip title.
    bool fits_at(int width_px, int height_px) const override;

    /// XML event callback — shows full tip detail
    static void tip_text_clicked_cb(lv_event_t* e);

  private:
    helix::ui::WidgetRef widget_obj_;
    helix::ui::WidgetRef parent_screen_;

    // Cached label for fade animation (looked up by name in widget_obj_)
    helix::ui::WidgetRef tip_label_;

    PrintingTip current_tip_;
    PrintingTip pending_tip_;
    bool tip_animating_ = false;

    // Timer for rotating tips every 60 seconds
    lv_timer_t* tip_rotation_timer_ = nullptr;

    // While active, this copy holds tips_model's featured-line poll and watches for new lines.
    bool polling_held_ = false;
    bool held_replaces_tips_ = false;
    ObserverGuard featured_observer_;

    // This copy's line and whether it is a featured one, bound as `${inst}_status_text`
    // and `${inst}_tip_is_featured`. Owned by instance_subjects().
    lv_subject_t* status_text_ = nullptr;
    lv_subject_t* featured_subject_ = nullptr;

    // Featured lines mix in with the tips unless the tile opts into replacing them (featured_tip.h)
    bool featured_only_ = false;

    // The tile's size from on_size_changed; 0 until it is sized
    int tile_w_ = 0;
    int tile_h_ = 0;

    void update_tip_of_day();
    void show_tip(const PrintingTip& tip);
    /// Puts @p tip on the label now: text, the "Tip:" label, and its font.
    void set_displayed_tip(const PrintingTip& tip);
    /// The tile's text font, stepped down for a featured line until all of it fits.
    void fit_title_font();
    /// Shows the shared featured line if it holds this tile and is not up already.
    void show_featured_if_held();
    void stop_timers();
    void start_tip_fade_transition(const PrintingTip& new_tip);
    void apply_pending_tip();
    void handle_tip_text_clicked();
    void handle_tip_rotation_timer();

    static void tip_rotation_timer_cb(lv_timer_t* timer);
};

} // namespace helix
