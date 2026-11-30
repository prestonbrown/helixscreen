// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_dryer_halo.h"

#include "ui_unit_art.h"

#include "lvgl/src/misc/cache/instance/lv_image_cache.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

namespace helix::ui {

namespace {

constexpr float kPi = 3.14159265f;
/// The mask's strongest alpha: the halo is a glow, never a solid fill.
constexpr float kPeakAlpha = 230.0f;
/// How far the glow reaches past the picture, as a share of the picture's larger side.
constexpr float kReachOfPicture = 0.3f;

/// Opacity range of a breath, low to high: brighter while heating.
struct BreathRange {
    float lo;
    float hi;
};

BreathRange breath_range(DryerHalo::Phase phase) {
    return phase == DryerHalo::Phase::Heating ? BreathRange{120.0f, 255.0f}
                                              : BreathRange{50.0f, 120.0f};
}

} // namespace

DryerHalo::~DryerHalo() {
    // The halo object can outlive its owner; its draw and delete hooks must not reach a
    // freed one.
    detach();
}

lv_opa_t DryerHalo::opacity_at(Phase phase, uint32_t ms) {
    if (phase == Phase::Off) {
        return LV_OPA_TRANSP;
    }
    const float t = static_cast<float>(ms % kBreathPeriodMs) / kBreathPeriodMs;
    const float s = 0.5f - 0.5f * std::cos(2.0f * kPi * t);
    const BreathRange r = breath_range(phase);
    return static_cast<lv_opa_t>(std::lround(r.lo + (r.hi - r.lo) * s));
}

void DryerHalo::attach(lv_obj_t* halo, lv_obj_t* picture) {
    detach();
    halo_ = halo;
    picture_ = picture;
    if (!halo_) {
        return;
    }
    // DECLARATIVE_OK: a draw hook and the delete that ends it; neither has an XML form.
    lv_obj_add_event_cb(halo_, draw_cb, LV_EVENT_DRAW_MAIN, this);
    lv_obj_add_event_cb(
        halo_,
        [](lv_event_t* e) {
            auto* self = static_cast<DryerHalo*>(lv_event_get_user_data(e));
            self->stop_timer();
            self->halo_ = nullptr;
            self->picture_ = nullptr;
        },
        LV_EVENT_DELETE, this);
}

void DryerHalo::detach() {
    stop_timer();
    if (halo_ && lv_is_initialized()) {
        lv_obj_remove_event_cb_with_user_data(halo_, nullptr, this);
    }
    halo_ = nullptr;
    picture_ = nullptr;
    phase_ = Phase::Off;
    free_mask();
}

void DryerHalo::set_picture(lv_obj_t* picture) {
    if (picture != picture_) {
        picture_ = picture;
        mask_w_ = 0; // re-measure at the next frame
    }
}

void DryerHalo::stop_timer() {
    timer_.reset();
}

void DryerHalo::free_mask() {
    if (mask_ && lv_is_initialized()) {
        lv_image_cache_drop(mask_);
        lv_draw_buf_destroy(mask_);
    }
    mask_ = nullptr;
    mask_w_ = 0;
    mask_h_ = 0;
}

bool DryerHalo::hidden_on_screen() const {
    for (lv_obj_t* o = halo_; o; o = lv_obj_get_parent(o)) {
        if (lv_obj_is_hidden(o)) {
            return true;
        }
    }
    return false;
}

void DryerHalo::update(Phase phase, bool animate) {
    if (!halo_ || hidden_on_screen()) {
        phase = Phase::Off;
    }
    const Phase was = phase_;
    phase_ = phase;
    if (phase == Phase::Off) {
        stop_timer();
        if (was != Phase::Off && halo_) {
            lv_obj_invalidate(halo_);
        }
        return;
    }
    if (animate) {
        opa_ = opacity_at(phase, lv_tick_get());
        if (!timer_) {
            timer_.reset(lv_timer_create(tick_cb, kFramePeriodMs, this));
        }
    } else {
        // Still: the middle of the breath, once.
        stop_timer();
        const BreathRange r = breath_range(phase);
        opa_ = static_cast<lv_opa_t>(std::lround((r.lo + r.hi) / 2.0f));
    }
    lv_obj_invalidate(halo_);
}

void DryerHalo::tick_cb(lv_timer_t* timer) {
    auto* self = static_cast<DryerHalo*>(lv_timer_get_user_data(timer));
    if (!self || !self->halo_) {
        return;
    }
    if (self->hidden_on_screen()) {
        self->stop_timer();
        return;
    }
    const lv_opa_t opa = opacity_at(self->phase_, lv_tick_get());
    if (opa == self->opa_) {
        return; // nothing changed: no redraw
    }
    self->opa_ = opa;
    lv_obj_invalidate(self->halo_);
}

void DryerHalo::rebuild_mask() {
    const int32_t w = lv_obj_get_width(halo_);
    const int32_t h = lv_obj_get_height(halo_);
    if (w <= 0 || h <= 0) {
        free_mask();
        return;
    }
    lv_area_t halo_coords;
    lv_obj_get_coords(halo_, &halo_coords);

    // The picture's drawn box, halo-relative: the unit drawing's own drawn area, or the
    // area a logo fills once contained in its box.
    lv_area_t box{w / 4, h / 4, w * 3 / 4, h * 3 / 4};
    if (picture_) {
        lv_area_t pic;
        lv_obj_get_coords(picture_, &pic);
        const int32_t pw = lv_area_get_width(&pic);
        const int32_t ph = lv_area_get_height(&pic);
        lv_area_t drawn{0, 0, pw - 1, ph - 1};
        if (lv_obj_has_class(picture_, &lv_image_class)) {
            // A logo is contained and centered in its box.
            const int32_t iw = lv_image_get_src_width(picture_);
            const int32_t ih = lv_image_get_src_height(picture_);
            if (iw > 0 && ih > 0) {
                const float scale =
                    std::min(static_cast<float>(pw) / iw, static_cast<float>(ph) / ih);
                const int32_t dw = static_cast<int32_t>(iw * scale);
                const int32_t dh = static_cast<int32_t>(ih * scale);
                drawn = {(pw - dw) / 2, (ph - dh) / 2, (pw - dw) / 2 + dw - 1,
                         (ph - dh) / 2 + dh - 1};
            }
        } else if (!unit_art_drawn_area(picture_, drawn)) {
            drawn = {0, 0, pw - 1, ph - 1};
        }
        box = {pic.x1 + drawn.x1 - halo_coords.x1, pic.y1 + drawn.y1 - halo_coords.y1,
               pic.x1 + drawn.x2 - halo_coords.x1, pic.y1 + drawn.y2 - halo_coords.y1};
    }
    if (mask_ && mask_w_ == w && mask_h_ == h && box.x1 == mask_box_.x1 && box.y1 == mask_box_.y1 &&
        box.x2 == mask_box_.x2 && box.y2 == mask_box_.y2) {
        return;
    }
    free_mask();
    mask_ = lv_draw_buf_create(static_cast<uint32_t>(w), static_cast<uint32_t>(h),
                               LV_COLOR_FORMAT_A8, LV_STRIDE_AUTO);
    if (!mask_) {
        spdlog::warn("[DryerHalo] No memory for a {}x{} halo", w, h);
        return;
    }
    mask_w_ = w;
    mask_h_ = h;
    mask_box_ = box;

    // Full strength over the middle of the picture, fading to nothing a margin past it.
    const float cx = (box.x1 + box.x2) / 2.0f;
    const float cy = (box.y1 + box.y2) / 2.0f;
    const float hw = lv_area_get_width(&box) / 2.0f;
    const float hh = lv_area_get_height(&box) / 2.0f;
    // The glow reaches out about a third of the picture's size, as far as the room
    // allows, so it stays a halo round the unit rather than a band across the stage.
    const float reach = kReachOfPicture * std::max(hw, hh) * 2.0f;
    const float mx =
        std::max(1.0f, std::min(reach, std::min(cx, static_cast<float>(w - 1) - cx) - hw));
    const float my =
        std::max(1.0f, std::min(reach, std::min(cy, static_cast<float>(h - 1) - cy) - hh));
    for (int32_t y = 0; y < h; ++y) {
        uint8_t* row = mask_->data + y * mask_->header.stride;
        for (int32_t x = 0; x < w; ++x) {
            const float dx = std::max(std::fabs(x - cx) - hw * 0.5f, 0.0f) / (mx + hw * 0.5f);
            const float dy = std::max(std::fabs(y - cy) - hh * 0.5f, 0.0f) / (my + hh * 0.5f);
            float a = std::clamp(1.0f - std::sqrt(dx * dx + dy * dy), 0.0f, 1.0f);
            a = a * a * (3.0f - 2.0f * a); // smoothstep falloff
            row[x] = static_cast<uint8_t>(std::lround(kPeakAlpha * a));
        }
    }
}

void DryerHalo::draw_cb(lv_event_t* e) {
    auto* self = static_cast<DryerHalo*>(lv_event_get_user_data(e));
    if (!self || !self->halo_ || self->phase_ == Phase::Off || self->opa_ == LV_OPA_TRANSP) {
        return;
    }
    self->rebuild_mask();
    if (!self->mask_) {
        return;
    }
    lv_area_t coords;
    lv_obj_get_coords(self->halo_, &coords);
    lv_draw_image_dsc_t dsc;
    lv_draw_image_dsc_init(&dsc);
    dsc.src = self->mask_;
    dsc.opa = self->opa_;
    // An alpha mask draws in its recolor: warm while heating, muted while holding.
    dsc.recolor =
        theme_manager_get_color(self->phase_ == Phase::Heating ? "warning" : "text_muted");
    dsc.recolor_opa = LV_OPA_COVER;
    const lv_area_t area{coords.x1, coords.y1, coords.x1 + self->mask_w_ - 1,
                         coords.y1 + self->mask_h_ - 1};
    lv_draw_image(lv_event_get_layer(e), &dsc, &area);
}

} // namespace helix::ui
