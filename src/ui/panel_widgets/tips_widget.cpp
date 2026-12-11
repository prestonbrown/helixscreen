// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "tips_widget.h"

#include "ui_event_safety.h"
#include "ui_fonts.h"
#include "ui_icon_codepoints.h"
#include "ui_modal.h"
#include "ui_toast_manager.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/timer_guard.h"
#include "display_settings_manager.h"
#include "exception_policy.h"
#include "featured_tip.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_utils.h"
#include "helix_psram_attr.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "panel_widget_registry.h"
#include "panel_widget_size.h"
#include "src/ui/panel_widgets/tips_model.h"
#include "subject_debug_registry.h"
#include "subject_managed_panel.h"
#include "text_measure.h"
#include "theme_manager.h"
#include "widget_subjects.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <vector>

#include "hv/json.hpp"

static constexpr uint32_t kTipRotationIntervalMs = 60000;

static constexpr uint32_t kTipFadeDurationMs = 300;

/// Widest unbreakable run of any tip title in `font`. LVGL wraps after any of
/// LV_TXT_BREAK_CHARS (a space is dropped at the line end, the others stay on
/// it) and otherwise breaks inside a run wider than its line.
static int widest_title_run_px(const lv_font_t* font) {
    int widest = 0;
    for (const auto& title : helix::TipsManager::get_instance()->get_all_titles()) {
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
static int tips_component_px(const char* name) {
    const char* value = lv_xml_get_const(lv_xml_component_get_scope("panel_widget_tips"), name);
    return value ? lv_xml_atoi(value) : 0;
}

namespace helix {
void register_tips_widget() {
    register_widget_factory("tips", [](const std::string& instance_id) {
        return std::make_unique<TipsWidget>(instance_id);
    });

    // Register XML event callbacks at startup (before any XML is parsed)
    lv_xml_register_event_cb(nullptr, "tip_text_clicked_cb", TipsWidget::tip_text_clicked_cb);
}
} // namespace helix

using namespace helix;

TipsWidget::TipsWidget(const std::string& instance_id) : PanelWidget(instance_id) {
    // This copy's own line: each copy rotates its own tips and fits them to its box.
    status_text_ = instance_subjects().add_string("status_text", 512, "Welcome to HelixScreen");
    // 1 while the label shows a featured line, which hides the "Tip:" label
    featured_subject_ = instance_subjects().add_int("tip_is_featured", 0);
    tips_model::init_subjects();
}

TipsWidget::~TipsWidget() {
    detach();
}

void TipsWidget::attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) {
    widget_obj_ = widget_obj;
    parent_screen_ = parent_screen;

    // Set user_data on the tip_container child (where event_cb is registered in XML)
    // so the callback can recover this widget instance via lv_obj_get_user_data()
    auto* tip_container = lv_obj_find_by_name(widget_obj_, "tip_container");
    if (tip_container) {
        lv_obj_set_user_data(tip_container, this);
    }

    tip_label_ = lv_obj_find_by_name(widget_obj_, "status_text_label");
    if (!tip_label_) {
        spdlog::warn("[TipsWidget] Could not find status_text_label for tip animation");
    }

    update_tip_of_day();

    spdlog::debug("[TipsWidget] Attached");
}

void TipsWidget::detach() {
    if (lv_is_initialized()) {
        // Cancel any in-flight tip fade animations (var=this, not an lv_obj_t*)
        if (tip_animating_) {
            tip_animating_ = false;
            lv_anim_delete(this, nullptr);
        }
    }
    stop_timers();

    tip_label_ = nullptr;

    if (widget_obj_) {
        auto* tip_container = lv_obj_find_by_name(widget_obj_, "tip_container");
        if (tip_container) {
            lv_obj_set_user_data(tip_container, nullptr);
        }
        widget_obj_ = nullptr;
    }
    parent_screen_ = nullptr;

    spdlog::debug("[TipsWidget] Detached");
}

void TipsWidget::on_activate() {
    // Reset label opacity in case deactivation interrupted a mid-fade animation
    if (tip_label_) {
        // DECLARATIVE_OK: the tip fade animates this opacity frame by frame.
        lv_obj_set_style_opa(tip_label_, LV_OPA_COVER, LV_PART_MAIN);
    }

    if (!tip_rotation_timer_) {
        tip_rotation_timer_ = lv_timer_create(tip_rotation_timer_cb, kTipRotationIntervalMs, this);
        spdlog::debug("[TipsWidget] Started tip rotation timer ({}ms interval)",
                      kTipRotationIntervalMs);
    }
    if (!polling_held_) {
        polling_held_ = true;
        held_replaces_tips_ = featured_only_;
        tips_model::hold_polling(held_replaces_tips_);
    }
    // Fires at once too, so a line that arrived while this tile was away shows now.
    featured_observer_ = helix::ui::observe<int>(
        tips_model::version_subject(), this,
        [](TipsWidget* self, int /*version*/) { self->show_featured_if_held(); },
        tips_model::lifetime());
}

void TipsWidget::on_deactivate() {
    // Cancel any in-flight tip fade animations before the timer
    if (tip_animating_) {
        tip_animating_ = false;
        lv_anim_delete(this, nullptr);
    }

    stop_timers();
    spdlog::debug("[TipsWidget] Stopped tip timers");
}

void TipsWidget::stop_timers() {
    if (tip_rotation_timer_) {
        helix::ui::lv_timer_cancel_safe(tip_rotation_timer_);
        tip_rotation_timer_ = nullptr;
    }
    featured_observer_.reset();
    if (polling_held_) {
        polling_held_ = false;
        tips_model::release_polling(held_replaces_tips_);
    }
}

void TipsWidget::on_size_changed(int /*colspan*/, int /*rowspan*/, int width_px, int height_px) {
    if (!widget_obj_)
        return;

    bool compact = (width_px < widget_size::w_wide());
    const char* font_token = compact ? "font_body" : "font_heading";
    const lv_font_t* text_font = theme_manager_get_font(font_token);
    if (!text_font)
        return;

    const lv_font_t* icon_font = theme_manager_get_font("icon_font_md");
    if (!icon_font)
        icon_font = &mdi_icons_32;

    auto* tip_container = lv_obj_find_by_name(widget_obj_, "tip_container");
    if (!tip_container)
        return;

    tile_w_ = width_px;
    tile_h_ = height_px;
    fit_title_font();

    // The "Tip:" prefix label is the first child of tip_container (unnamed text_heading)
    lv_obj_t* prefix = lv_obj_get_child(tip_container, 0);
    if (prefix)
        lv_obj_set_style_text_font(prefix, text_font, 0);

    // The help_circle icon is the last child (icon component = lv_label with MDI font)
    uint32_t count = lv_obj_get_child_count(tip_container);
    if (count > 0) {
        lv_obj_t* icon = lv_obj_get_child(tip_container, static_cast<int32_t>(count - 1));
        if (icon)
            lv_obj_set_style_text_font(icon, icon_font, 0);
    }
}

bool TipsWidget::fits_at(int width_px, int /*height_px*/) const {
    // The title column is what the row leaves beside the accent bar, "Tip:" and
    // the help icon. Measured in font_heading, the larger of the two faces the
    // tile draws in, so the answer cannot turn from yes back to no where wider
    // tiles switch to it.
    const lv_font_t* text_font = theme_manager_get_font("font_heading");
    const lv_font_t* icon_font = theme_manager_get_font("icon_font_md");
    if (!text_font || !icon_font)
        return true;
    const int chrome =
        tips_component_px("accent_bar_width") + tips_component_px("accent_bar_gap") +
        helix::ui::measure_text_px(lv_tr("Tip:"), text_font) +
        helix::ui::measure_text_px(helix::ui::icon::lookup_codepoint("help_circle"), icon_font) +
        2 * theme_manager_get_spacing("space_sm");
    return width_px - chrome >= widest_title_run_px(text_font);
}

void TipsWidget::fit_title_font() {
    if (!tip_label_ || tile_w_ <= 0)
        return;
    // The title's height is capped at what the tile leaves inside the row's
    // padding, which a featured line drops: the XML max height resolves against
    // a content-height row, so without the cap a long title stops at one line
    // instead of wrapping into a tall tile and ending in its ellipsis there.
    auto* tip_container = lv_obj_get_parent(tip_label_);
    const int32_t pad_v = lv_obj_get_style_pad_top(tip_container, LV_PART_MAIN) +
                          lv_obj_get_style_pad_bottom(tip_container, LV_PART_MAIN);
    const int32_t max_h = std::max<int32_t>(0, tile_h_ - pad_v);
    lv_obj_set_style_max_height(tip_label_, max_h, 0);
    // Below wide-tier width the tile reads in the body face (on_size_changed).
    const bool compact = tile_w_ < widget_size::w_wide();
    const lv_font_t* font = theme_manager_get_font(compact ? "font_body" : "font_heading");
    if (!font)
        return;
    if (featured_tip::is_featured(current_tip_)) {
        // Only the smallest face may end in the ellipsis. Measured on the
        // laid-out label, which the hidden "Tip:" has just widened: the row
        // decides its width to the pixel, and a pixel short wraps the last word
        // into the ellipsis.
        lv_obj_update_layout(widget_obj_);
        std::vector<const lv_font_t*> faces;
        for (const char* face : {"font_heading", "font_body", "font_small"}) {
            if (compact && std::strcmp(face, "font_heading") == 0)
                continue;
            if (const lv_font_t* candidate = theme_manager_get_font(face))
                faces.push_back(candidate);
        }
        if (const lv_font_t* fitted = featured_tip::fit_font(
                current_tip_.title, faces, lv_obj_get_content_width(tip_label_), max_h,
                lv_obj_get_style_text_letter_space(tip_label_, LV_PART_MAIN),
                lv_obj_get_style_text_line_space(tip_label_, LV_PART_MAIN))) {
            font = fitted;
        }
    }
    lv_obj_set_style_text_font(tip_label_, font, 0);
}

void TipsWidget::set_displayed_tip(const PrintingTip& tip) {
    current_tip_ = tip;
    lv_subject_set_string(status_text_, tip.title.c_str());
    lv_subject_set_int(featured_subject_, featured_tip::is_featured(tip) ? 1 : 0);
    fit_title_font();
}

void TipsWidget::set_config(const nlohmann::json& config) {
    featured_only_ = featured_tip::featured_only(config);
}

bool TipsWidget::on_edit_configure() {
    featured_only_ = !featured_only_;
    nlohmann::json config = nlohmann::json::object();
    config[featured_tip::kConfigFeaturedOnly] = featured_only_;
    save_widget_config(config);
    spdlog::info("[TipsWidget] Featured lines {} tips", featured_only_ ? "replace" : "mix with");
    ToastManager::instance().show(ToastSeverity::INFO,
                                  featured_only_ ? lv_tr("Lines from other apps replace tips")
                                                 : lv_tr("Lines from other apps mix with tips"));
    return true;
}

void TipsWidget::update_tip_of_day() {
    if (tips_model::holds_tile(featured_only_)) {
        // Already up: a rotation does not fade the same line out and back in.
        if (current_tip_.id != tips_model::featured().id || tip_animating_) {
            show_tip(tips_model::featured());
        }
        return;
    }
    // Tip selection allocates on the heap; on memory-constrained ARM devices
    // (ad5x, k1) a std::bad_alloc here would otherwise unwind out of a
    // 60-second LVGL timer callback and terminate the process (#771).
    PrintingTip tip;
    if (!helix::contain_exceptions("[TipsWidget] get_random_unique_tip, skipping rotation", [&] {
            tip = TipsManager::get_instance()->get_random_unique_tip();
        })) {
        return;
    }

    if (!tip.title.empty()) {
        show_tip(tip);
    } else {
        spdlog::warn("[TipsWidget] Failed to get tip, keeping current");
    }
}

void TipsWidget::show_tip(const PrintingTip& tip) {
    if (tip_animating_) {
        // The fade in flight applies pending_tip_ when it reaches zero.
        pending_tip_ = tip;
        return;
    }
    if (tip_label_) {
        start_tip_fade_transition(tip);
        return;
    }
    // No label to animate (initial load): instant update
    set_displayed_tip(tip);
    spdlog::trace("[TipsWidget] Updated tip (instant): {}", tip.title);
}

void TipsWidget::show_featured_if_held() {
    if (!tips_model::holds_tile(featured_only_) || current_tip_.id == tips_model::featured().id)
        return;
    show_tip(tips_model::featured());
    // The featured line gets a full rotation interval before the next tip.
    if (tip_rotation_timer_) {
        lv_timer_reset(tip_rotation_timer_);
    }
}

void TipsWidget::start_tip_fade_transition(const PrintingTip& new_tip) {
    if (!tip_label_ || tip_animating_) {
        return;
    }

    pending_tip_ = new_tip;
    tip_animating_ = true;

    spdlog::debug("[TipsWidget] Starting tip fade transition to: {}", new_tip.title);

    if (!DisplaySettingsManager::instance().get_animations_enabled()) {
        set_displayed_tip(pending_tip_);
        // DECLARATIVE_OK: the tip fade animates this opacity frame by frame.
        lv_obj_set_style_opa(tip_label_, LV_OPA_COVER, LV_PART_MAIN);
        tip_animating_ = false;
        spdlog::debug("[TipsWidget] Animations disabled - applied tip instantly");
        return;
    }

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, this);
    lv_anim_set_values(&anim, 255, 0);
    lv_anim_set_duration(&anim, kTipFadeDurationMs);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_in);

    lv_anim_set_exec_cb(&anim, [](void* var, int32_t value) {
        auto* self = static_cast<TipsWidget*>(var);
        if (self->tip_label_) {
            // DECLARATIVE_OK: the tip fade animates this opacity frame by frame.
            lv_obj_set_style_opa(self->tip_label_, static_cast<lv_opa_t>(value), LV_PART_MAIN);
        }
    });

    lv_anim_set_completed_cb(&anim, [](lv_anim_t* a) {
        auto* self = static_cast<TipsWidget*>(a->var);
        self->apply_pending_tip();
    });

    lv_anim_start(&anim);
}

void TipsWidget::apply_pending_tip() {
    set_displayed_tip(pending_tip_);

    spdlog::debug("[TipsWidget] Applied pending tip: {}", pending_tip_.title);

    if (!DisplaySettingsManager::instance().get_animations_enabled()) {
        if (tip_label_) {
            // DECLARATIVE_OK: the tip fade animates this opacity frame by frame.
            lv_obj_set_style_opa(tip_label_, LV_OPA_COVER, LV_PART_MAIN);
        }
        tip_animating_ = false;
        return;
    }

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, this);
    lv_anim_set_values(&anim, 0, 255);
    lv_anim_set_duration(&anim, kTipFadeDurationMs);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);

    lv_anim_set_exec_cb(&anim, [](void* var, int32_t value) {
        auto* self = static_cast<TipsWidget*>(var);
        if (self->tip_label_) {
            // DECLARATIVE_OK: the tip fade animates this opacity frame by frame.
            lv_obj_set_style_opa(self->tip_label_, static_cast<lv_opa_t>(value), LV_PART_MAIN);
        }
    });

    // Completion callback: mark animation as done. A tip that arrived during
    // the fade-in is still waiting in pending_tip_, so it gets its own fade.
    lv_anim_set_completed_cb(&anim, [](lv_anim_t* a) {
        auto* self = static_cast<TipsWidget*>(a->var);
        self->tip_animating_ = false;
        if (self->pending_tip_.id != self->current_tip_.id) {
            self->start_tip_fade_transition(self->pending_tip_);
        }
    });

    lv_anim_start(&anim);
}

void TipsWidget::handle_tip_text_clicked() {
    record_interaction();
    if (current_tip_.title.empty()) {
        spdlog::warn("[TipsWidget] No tip available to display");
        return;
    }

    spdlog::info("[TipsWidget] Tip text clicked - showing detail dialog");

    // Use alert helper which auto-handles OK button to close
    const std::string& heading =
        current_tip_.heading.empty() ? current_tip_.title : current_tip_.heading;
    helix::ui::modal_alert(heading.c_str(), current_tip_.content.c_str(), ModalSeverity::Info);
}

void TipsWidget::handle_tip_rotation_timer() {
    update_tip_of_day();
}

void TipsWidget::tip_text_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[TipsWidget] tip_text_clicked_cb");

    auto* widget = panel_widget_from_event<TipsWidget>(e);
    if (widget) {
        widget->handle_tip_text_clicked();
    } else {
        spdlog::warn("[TipsWidget] tip_text_clicked_cb: could not recover widget instance");
    }

    LVGL_SAFE_EVENT_CB_END();
}

void TipsWidget::tip_rotation_timer_cb(lv_timer_t* timer) {
    auto* self = static_cast<TipsWidget*>(lv_timer_get_user_data(timer));
    if (self) {
        self->handle_tip_rotation_timer();
    }
}
