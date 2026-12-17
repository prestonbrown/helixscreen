// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_widget_ref.h"

#include "core/observer_guard.h"
#include "lvgl.h"
#include "tips_manager.h"

#include <functional>
#include <utility>

namespace helix {

/// One rotating tip line, drawn by a `panel_widget_tips` component instance: it
/// picks tips, fades between them, shows the featured line while that holds the
/// line (tips_model), fits the title's font to its box and opens a tip's detail
/// on tap. The tile that draws the component owns one, and runs it only while the
/// line is on screen, so nothing it holds outlives that.
class TipLine {
  public:
    /// @p text and @p featured are the owning tile's `<inst>_status_text` and
    /// `<inst>_tip_is_featured` subjects. @p on_tap runs before a tap opens the detail.
    TipLine(lv_subject_t* text, lv_subject_t* featured, std::function<void()> on_tap);
    ~TipLine();
    TipLine(const TipLine&) = delete;
    TipLine& operator=(const TipLine&) = delete;

    /// Takes the component instance @p tips_root (the parent of `tip_container`)
    /// and puts a first tip on it.
    void attach(lv_obj_t* tips_root);
    void detach();

    /// Featured lines replace the tips instead of mixing in with them.
    void set_featured_only(bool featured_only);

    /// Rotation and the featured-line poll run from start() to stop().
    void start();
    void stop();

    /// @p on_rotate runs at each rotation, before the next tip shows.
    void set_on_rotate(std::function<void()> on_rotate) {
        on_rotate_ = std::move(on_rotate);
    }

    /// The box the line draws in; @p compact reads it in the body face.
    void set_box(int width_px, int height_px, bool compact);

    [[nodiscard]] const PrintingTip& current() const {
        return current_tip_;
    }

    /// The narrowest box whose title column holds the widest unbreakable run of
    /// any tip title, measured in the @p compact face or else in font_heading.
    [[nodiscard]] static int min_width_px(bool compact);

    /// Registers `tip_text_clicked_cb` with the XML engine. Idempotent.
    static void register_xml_callbacks();

  private:
    lv_subject_t* text_;
    lv_subject_t* featured_;
    std::function<void()> on_tap_;
    std::function<void()> on_rotate_;

    helix::ui::WidgetRef root_;
    helix::ui::WidgetRef label_;

    PrintingTip current_tip_;
    PrintingTip pending_tip_;
    bool animating_ = false;
    bool featured_only_ = false;

    lv_timer_t* rotation_timer_ = nullptr;
    bool polling_held_ = false;
    bool held_replaces_tips_ = false;
    ObserverGuard featured_observer_;

    int box_w_ = 0;
    int box_h_ = 0;
    bool compact_ = true;

    void next_tip();
    void show_tip(const PrintingTip& tip);
    void set_displayed_tip(const PrintingTip& tip);
    void fit_title_font();
    void show_featured_if_held();
    void cancel_fade();
    void start_fade(const PrintingTip& tip);
    void apply_pending_tip();
    void handle_clicked();

    static void clicked_cb(lv_event_t* e);
    static void rotation_timer_cb(lv_timer_t* timer);
};

} // namespace helix
