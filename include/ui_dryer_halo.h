// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_dryer_halo.h
 * @brief The breathing glow behind a drying unit's picture on the dryer page.
 *
 * A soft warm halo stands behind the unit while it dries and breathes slowly: brighter
 * while the dryer climbs to its target, dimmer while it holds there. It draws on an
 * XML-declared object that sits behind the picture and covers the room around it.
 *
 * The halo is rendered once into an alpha mask the size of that object and only its
 * opacity changes from frame to frame, on a 125 ms timer that skips a frame whose
 * opacity did not change. With the Animations setting off it is drawn once at a fixed
 * strength and no timer runs. Nothing runs while the halo or any parent is hidden.
 *
 * @threading Main thread only
 */

#pragma once

#include "ui_widget_ref.h"

#include "core/timer_guard.h"

#include <cstdint>
#include <lvgl.h>

namespace helix::ui {

class DryerHalo {
  public:
    /// What the dryer is doing, as the halo shows it.
    enum class Phase { Off, Heating, Holding };

    /// Timer period: 8 frames a second, enough for a breath several seconds long.
    static constexpr uint32_t kFramePeriodMs = 125;
    /// One breath, in and out.
    static constexpr uint32_t kBreathPeriodMs = 4000;

    DryerHalo() = default;
    ~DryerHalo();
    DryerHalo(const DryerHalo&) = delete;
    DryerHalo& operator=(const DryerHalo&) = delete;

    /// Draw on @p halo, the object behind @p picture whose box the glow may fill.
    void attach(lv_obj_t* halo, lv_obj_t* picture);
    /// The widgets are gone: stop and forget them.
    void detach();

    /// Show @p phase, breathing when @p animate and drawn once at a fixed strength
    /// otherwise. Phase::Off, or a hidden halo, stops the timer and draws nothing.
    void update(Phase phase, bool animate);

    /// The picture @p update() glows behind changed: the next frame re-measures it.
    void set_picture(lv_obj_t* picture);

    /// True while the breathing timer runs.
    [[nodiscard]] bool animating() const {
        return static_cast<bool>(timer_);
    }
    /// The opacity the halo is drawn at; 0 when it draws nothing.
    [[nodiscard]] lv_opa_t opacity() const {
        return phase_ == Phase::Off ? LV_OPA_TRANSP : opa_;
    }

    /// The halo's opacity @p ms into the breath for @p phase.
    [[nodiscard]] static lv_opa_t opacity_at(Phase phase, uint32_t ms);

  private:
    void stop_timer();
    void free_mask();
    /// Re-render the mask when the halo's size or the picture's drawn box moved.
    void rebuild_mask();
    [[nodiscard]] bool hidden_on_screen() const;

    static void draw_cb(lv_event_t* e);
    static void tick_cb(lv_timer_t* timer);

    WidgetRef halo_;
    WidgetRef picture_;
    LvglTimerGuard timer_;
    lv_draw_buf_t* mask_ = nullptr;
    lv_area_t mask_box_{}; ///< picture's drawn box the mask was built for, halo-relative
    int32_t mask_w_ = 0;
    int32_t mask_h_ = 0;
    Phase phase_ = Phase::Off;
    lv_opa_t opa_ = LV_OPA_TRANSP;
};

} // namespace helix::ui
