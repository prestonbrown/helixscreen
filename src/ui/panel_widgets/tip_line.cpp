// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "src/ui/panel_widgets/tip_line.h"

#include "ui_event_safety.h"
#include "ui_fonts.h"
#include "ui_icon_codepoints.h"
#include "ui_modal.h"

#include "core/observer_factory.h"
#include "core/timer_guard.h"
#include "display_settings_manager.h"
#include "exception_policy.h"
#include "featured_tip.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_utils.h"
#include "src/ui/panel_widgets/tips_model.h"
#include "text_measure.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

namespace helix {

namespace {

constexpr uint32_t kTipRotationIntervalMs = 60000;
constexpr uint32_t kTipFadeDurationMs = 300;

/// Widest unbreakable run of any tip title in `font`. LVGL wraps after any of
/// LV_TXT_BREAK_CHARS (a space is dropped at the line end, the others stay on
/// it) and otherwise breaks inside a run wider than its line.
int widest_title_run_px(const lv_font_t* font) {
    int widest = 0;
    for (const auto& title : TipsManager::get_instance()->get_all_titles()) {
        std::string run;
        for (size_t i = 0; i <= title.size(); ++i) {
            const char c = i < title.size() ? title[i] : ' ';
            if (std::strchr(LV_TXT_BREAK_CHARS, c) == nullptr) {
                run += c;
                continue;
            }
            if (c != ' ')
                run += c;
            widest = std::max(widest, helix::ui::measure_text_px(run.c_str(), font));
            run.clear();
        }
    }
    return widest;
}

/// A px const declared in the tips component's <consts>.
int tips_component_px(const char* name) {
    const char* value = lv_xml_get_const(lv_xml_component_get_scope("panel_widget_tips"), name);
    return value ? lv_xml_atoi(value) : 0;
}

} // namespace

TipLine::TipLine(lv_subject_t* text, lv_subject_t* featured, std::function<void()> on_tap)
    : text_(text), featured_(featured), on_tap_(std::move(on_tap)) {
    tips_model::init_subjects();
}

TipLine::~TipLine() {
    detach();
}

void TipLine::register_xml_callbacks() {
    lv_xml_register_event_cb(nullptr, "tip_text_clicked_cb", clicked_cb);
}

void TipLine::attach(lv_obj_t* tips_root) {
    root_ = tips_root;
    // The tap callback finds this line through the container's user data.
    if (auto* container = lv_obj_find_by_name(tips_root, "tip_container")) {
        lv_obj_set_user_data(container, this);
    }
    label_ = lv_obj_find_by_name(tips_root, "status_text_label");
    if (!label_) {
        spdlog::warn("[TipLine] Could not find status_text_label for tip animation");
    }
    next_tip();
}

void TipLine::detach() {
    stop();
    label_ = nullptr;
    if (root_) {
        if (auto* container = lv_obj_find_by_name(root_, "tip_container")) {
            lv_obj_set_user_data(container, nullptr);
        }
        root_ = nullptr;
    }
}

void TipLine::set_featured_only(bool featured_only) {
    featured_only_ = featured_only;
}

void TipLine::start() {
    // A fade the last stop() interrupted leaves the label part-transparent.
    if (label_) {
        // DECLARATIVE_OK: the tip fade animates this opacity frame by frame.
        lv_obj_set_style_opa(label_, LV_OPA_COVER, LV_PART_MAIN);
    }
    if (!rotation_timer_) {
        rotation_timer_ = lv_timer_create(rotation_timer_cb, kTipRotationIntervalMs, this);
    }
    if (!polling_held_) {
        polling_held_ = true;
        held_replaces_tips_ = featured_only_;
        tips_model::hold_polling(held_replaces_tips_);
    }
    // Fires at once too, so a line that arrived while this one was away shows now.
    featured_observer_ = helix::ui::observe<int>(
        tips_model::version_subject(), this,
        [](TipLine* self, int /*version*/) { self->show_featured_if_held(); },
        tips_model::lifetime());
}

void TipLine::stop() {
    cancel_fade();
    if (rotation_timer_) {
        helix::ui::lv_timer_cancel_safe(rotation_timer_);
        rotation_timer_ = nullptr;
    }
    featured_observer_.reset();
    if (polling_held_) {
        polling_held_ = false;
        tips_model::release_polling(held_replaces_tips_);
    }
}

void TipLine::cancel_fade() {
    if (animating_ && lv_is_initialized()) {
        // var is this, not an lv_obj_t*
        lv_anim_delete(this, nullptr);
    }
    animating_ = false;
}

void TipLine::set_box(int width_px, int height_px, bool compact) {
    box_w_ = width_px;
    box_h_ = height_px;
    compact_ = compact;
    if (!root_)
        return;
    const lv_font_t* text_font = theme_manager_get_font(compact ? "font_body" : "font_heading");
    const lv_font_t* icon_font = theme_manager_get_font("icon_font_md");
    if (!icon_font)
        icon_font = &mdi_icons_32;
    fit_title_font();
    auto* container = lv_obj_find_by_name(root_, "tip_container");
    if (!container || !text_font)
        return;
    // The "Tip:" prefix is the container's first child, the help icon its last.
    if (lv_obj_t* prefix = lv_obj_get_child(container, 0))
        lv_obj_set_style_text_font(prefix, text_font, 0);
    const uint32_t count = lv_obj_get_child_count(container);
    if (count > 0) {
        if (lv_obj_t* icon = lv_obj_get_child(container, static_cast<int32_t>(count - 1)))
            lv_obj_set_style_text_font(icon, icon_font, 0);
    }
}

int TipLine::min_width_px(bool compact) {
    const lv_font_t* text_font = theme_manager_get_font(compact ? "font_body" : "font_heading");
    const lv_font_t* icon_font = theme_manager_get_font("icon_font_md");
    if (!text_font || !icon_font)
        return 0;
    const int chrome =
        tips_component_px("accent_bar_width") + tips_component_px("accent_bar_gap") +
        helix::ui::measure_text_px(lv_tr("Tip:"), text_font) +
        helix::ui::measure_text_px(helix::ui::icon::lookup_codepoint("help_circle"), icon_font) +
        2 * theme_manager_get_spacing("space_sm");
    return chrome + widest_title_run_px(text_font);
}

void TipLine::fit_title_font() {
    if (!label_ || box_w_ <= 0)
        return;
    // The title's height is capped at what the box leaves inside the row's
    // padding, which a featured line drops: the XML max height resolves against
    // a content-height row, so without the cap a long title stops at one line
    // instead of wrapping into a tall box and ending in its ellipsis there.
    auto* container = lv_obj_get_parent(label_);
    const int32_t pad_v = lv_obj_get_style_pad_top(container, LV_PART_MAIN) +
                          lv_obj_get_style_pad_bottom(container, LV_PART_MAIN);
    // The box is the tile's model of the slot; the slot flex laid out is the
    // truth, and a title capped to the model overruns a slot that came out shorter.
    int32_t box_h = box_h_;
    if (root_) {
        lv_obj_update_layout(root_);
        const int32_t laid_out = lv_obj_get_content_height(root_);
        if (laid_out > 0)
            box_h = std::min(box_h, laid_out);
    }
    const int32_t max_h = std::max<int32_t>(0, box_h - pad_v);
    lv_obj_set_style_max_height(label_, max_h, 0);
    const lv_font_t* font = theme_manager_get_font(compact_ ? "font_body" : "font_heading");
    if (!font)
        return;
    if (featured_tip::is_featured(current_tip_)) {
        // Only the smallest face may end in the ellipsis. Measured on the
        // laid-out label, which the hidden "Tip:" has just widened: the row
        // decides its width to the pixel, and a pixel short wraps the last word
        // into the ellipsis.
        lv_obj_update_layout(root_);
        std::vector<const lv_font_t*> faces;
        for (const char* face : {"font_heading", "font_body", "font_small"}) {
            if (compact_ && std::strcmp(face, "font_heading") == 0)
                continue;
            if (const lv_font_t* candidate = theme_manager_get_font(face))
                faces.push_back(candidate);
        }
        if (const lv_font_t* fitted = featured_tip::fit_font(
                current_tip_.title, faces, lv_obj_get_content_width(label_), max_h,
                lv_obj_get_style_text_letter_space(label_, LV_PART_MAIN),
                lv_obj_get_style_text_line_space(label_, LV_PART_MAIN))) {
            font = fitted;
        }
    }
    lv_obj_set_style_text_font(label_, font, 0);
}

void TipLine::set_displayed_tip(const PrintingTip& tip) {
    current_tip_ = tip;
    lv_subject_set_string(text_, tip.title.c_str());
    lv_subject_set_int(featured_, featured_tip::is_featured(tip) ? 1 : 0);
    fit_title_font();
}

void TipLine::next_tip() {
    if (tips_model::holds_tile(featured_only_)) {
        // Already up: a rotation does not fade the same line out and back in.
        if (current_tip_.id != tips_model::featured().id || animating_) {
            show_tip(tips_model::featured());
        }
        return;
    }
    // Tip selection allocates on the heap; on memory-constrained ARM devices
    // (ad5x, k1) a std::bad_alloc here would otherwise unwind out of a
    // 60-second LVGL timer callback and terminate the process (#771).
    PrintingTip tip;
    if (!helix::contain_exceptions("[TipLine] get_random_unique_tip, skipping rotation", [&] {
            tip = TipsManager::get_instance()->get_random_unique_tip();
        })) {
        return;
    }
    if (!tip.title.empty()) {
        show_tip(tip);
    } else {
        spdlog::warn("[TipLine] Failed to get tip, keeping current");
    }
}

void TipLine::show_tip(const PrintingTip& tip) {
    if (animating_) {
        // The fade in flight applies pending_tip_ when it reaches zero.
        pending_tip_ = tip;
        return;
    }
    if (label_) {
        start_fade(tip);
        return;
    }
    set_displayed_tip(tip);
}

void TipLine::show_featured_if_held() {
    if (!tips_model::holds_tile(featured_only_) || current_tip_.id == tips_model::featured().id)
        return;
    show_tip(tips_model::featured());
    // The featured line gets a full rotation interval before the next tip.
    if (rotation_timer_) {
        lv_timer_reset(rotation_timer_);
    }
}

void TipLine::start_fade(const PrintingTip& tip) {
    if (!label_ || animating_)
        return;
    pending_tip_ = tip;
    animating_ = true;

    if (!DisplaySettingsManager::instance().get_animations_enabled()) {
        set_displayed_tip(pending_tip_);
        // DECLARATIVE_OK: the tip fade animates this opacity frame by frame.
        lv_obj_set_style_opa(label_, LV_OPA_COVER, LV_PART_MAIN);
        animating_ = false;
        return;
    }

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, this);
    lv_anim_set_values(&anim, 255, 0);
    lv_anim_set_duration(&anim, kTipFadeDurationMs);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_in);
    lv_anim_set_exec_cb(&anim, [](void* var, int32_t value) {
        auto* self = static_cast<TipLine*>(var);
        if (self->label_) {
            // DECLARATIVE_OK: the tip fade animates this opacity frame by frame.
            lv_obj_set_style_opa(self->label_, static_cast<lv_opa_t>(value), LV_PART_MAIN);
        }
    });
    lv_anim_set_completed_cb(
        &anim, [](lv_anim_t* a) { static_cast<TipLine*>(a->var)->apply_pending_tip(); });
    lv_anim_start(&anim);
}

void TipLine::apply_pending_tip() {
    set_displayed_tip(pending_tip_);

    if (!DisplaySettingsManager::instance().get_animations_enabled()) {
        if (label_) {
            // DECLARATIVE_OK: the tip fade animates this opacity frame by frame.
            lv_obj_set_style_opa(label_, LV_OPA_COVER, LV_PART_MAIN);
        }
        animating_ = false;
        return;
    }

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, this);
    lv_anim_set_values(&anim, 0, 255);
    lv_anim_set_duration(&anim, kTipFadeDurationMs);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&anim, [](void* var, int32_t value) {
        auto* self = static_cast<TipLine*>(var);
        if (self->label_) {
            // DECLARATIVE_OK: the tip fade animates this opacity frame by frame.
            lv_obj_set_style_opa(self->label_, static_cast<lv_opa_t>(value), LV_PART_MAIN);
        }
    });
    // A tip that arrived during the fade-in is still waiting in pending_tip_,
    // so it gets its own fade.
    lv_anim_set_completed_cb(&anim, [](lv_anim_t* a) {
        auto* self = static_cast<TipLine*>(a->var);
        self->animating_ = false;
        if (self->pending_tip_.id != self->current_tip_.id) {
            self->start_fade(self->pending_tip_);
        }
    });
    lv_anim_start(&anim);
}

void TipLine::handle_clicked() {
    if (on_tap_)
        on_tap_();
    if (current_tip_.title.empty()) {
        spdlog::warn("[TipLine] No tip available to display");
        return;
    }
    const std::string& heading =
        current_tip_.heading.empty() ? current_tip_.title : current_tip_.heading;
    helix::ui::modal_alert(heading.c_str(), current_tip_.content.c_str(), ModalSeverity::Info);
}

void TipLine::clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[TipLine] tip_text_clicked_cb");
    // The tip sits inside tiles whose own tap navigates (Print Status), and the
    // home grid makes every child bubble: the tip's tap is the tip's alone.
    lv_event_stop_bubbling(e);
    auto* target = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    if (auto* self = target ? static_cast<TipLine*>(lv_obj_get_user_data(target)) : nullptr) {
        self->handle_clicked();
    } else {
        spdlog::warn("[TipLine] tip_text_clicked_cb: no tip line on the container");
    }
    LVGL_SAFE_EVENT_CB_END();
}

void TipLine::rotation_timer_cb(lv_timer_t* timer) {
    if (auto* self = static_cast<TipLine*>(lv_timer_get_user_data(timer))) {
        if (self->on_rotate_)
            self->on_rotate_();
        self->next_tip();
    }
}

} // namespace helix
