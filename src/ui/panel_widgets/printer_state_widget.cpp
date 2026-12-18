// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_state_widget.h"

#include "ui_event_safety.h"
#include "ui_panel_print_status.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "observe_language.h"
#include "panel_widget_registry.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/content_chrome.h"
#include "src/ui/panel_widgets/printer_state_model.h"
#include "text_measure.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

namespace helix {

void register_printer_state_widget() {
    register_widget_factory("printer_state", [](const std::string& instance_id) {
        return std::make_unique<PrinterStateWidget>(instance_id, get_printer_state());
    });
    register_widget_subjects("printer_state", printer_state_model::init_subjects);
    lv_xml_register_event_cb(nullptr, "printer_state_clicked_cb", PrinterStateWidget::clicked_cb);
}

PrinterStateWidget::PrinterStateWidget(const std::string& instance_id, PrinterState& printer_state)
    : PanelWidget(instance_id), printer_state_(printer_state) {
    show_word_ = instance_subjects().add_int("show_word", 1);
}

PrinterStateWidget::~PrinterStateWidget() {
    detach();
}

int PrinterStateWidget::shown_word_px() const {
    lv_obj_t* words = root() ? lv_obj_find_by_name(root(), "printer_state_words") : nullptr;
    if (!words) {
        return 0;
    }
    const uint32_t count = lv_obj_get_child_count(words);
    for (uint32_t i = 0; i < count; ++i) {
        lv_obj_t* word = lv_obj_get_child(words, static_cast<int32_t>(i));
        if (!lv_obj_is_hidden(word)) {
            return ui::measure_text_px(lv_label_get_text(word),
                                       lv_obj_get_style_text_font(word, LV_PART_MAIN));
        }
    }
    return 0;
}

PrinterStateVerdict PrinterStateWidget::decide(int width_px, int height_px) const {
    // The root's padding; the gap between the dot and the word is charged in the decision,
    // only when the word is drawn.
    const ContentChrome chrome = content_padding_or_estimate(root(), "space_sm", "space_xxs");
    PrinterStateInput in;
    in.content_w = width_px - chrome.w;
    in.content_h = height_px - chrome.h;
    in.dot_d = theme_manager_get_spacing("space_md");
    in.gap = theme_manager_get_spacing("space_sm");
    // A measured-exact fit renders a few pixels past the box, so the word keeps a margin.
    in.word_w = shown_word_px() + theme_manager_get_spacing("space_xs");
    in.line_h = line_px(theme_manager_get_font("font_body"));
    spdlog::trace("[PrinterStateWidget] box {}x{} content {}x{} dot={} gap={} word={} line={}",
                  width_px, height_px, in.content_w, in.content_h, in.dot_d, in.gap, in.word_w,
                  in.line_h);
    return decide_printer_state_layout(in);
}

void PrinterStateWidget::attach(lv_obj_t* /*widget_obj*/, lv_obj_t* parent_screen) {
    parent_screen_ = parent_screen;
    const auto token = lifetime_.token();
    // The word changes width with the state and the language, so either re-decides.
    status_observer_ = ui::observe<int>(
        printer_state_model::status_subject(), this,
        [token](PrinterStateWidget* self, int) {
            if (!token.expired())
                self->relayout_for_granted_size();
        },
        printer_state_model::lifetime());
    language_observer_ = ui::observe_language_change(this, [token](PrinterStateWidget* self) {
        if (!token.expired())
            self->relayout_for_granted_size();
    });
    // Instances are recycled across rebuilds: the verdict is republished here too.
    relayout_for_granted_size();
}

void PrinterStateWidget::detach() {
    lifetime_.invalidate();
    status_observer_.reset();
    language_observer_.reset();
    parent_screen_ = nullptr;
}

void PrinterStateWidget::on_size_changed(int /*colspan*/, int /*rowspan*/, int width_px,
                                         int height_px) {
    const PrinterStateVerdict v = decide(width_px, height_px);
    if (lv_subject_get_int(show_word_) != (v.show_word ? 1 : 0)) {
        lv_subject_set_int(show_word_, v.show_word ? 1 : 0);
    }
    spdlog::debug("[PrinterStateWidget] on_size_changed {}x{} show_word={} fits={}", width_px,
                  height_px, v.show_word, v.fits);
}

bool PrinterStateWidget::fits_at(int width_px, int height_px) const {
    return decide(width_px, height_px).fits;
}

void PrinterStateWidget::clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PrinterStateWidget] clicked_cb");
    if (auto* self = panel_widget_from_event<PrinterStateWidget>(e)) {
        self->record_interaction();
        // The Print Status tile's rule: the overlay while a job holds the printer.
        if (!self->printer_state_.print_state().can_start_new_print() && self->parent_screen_) {
            if (!PrintStatusPanel::push_overlay(self->parent_screen_))
                spdlog::error("[PrinterStateWidget] Failed to push print status overlay");
        }
    }
    LVGL_SAFE_EVENT_CB_END();
}

} // namespace helix
