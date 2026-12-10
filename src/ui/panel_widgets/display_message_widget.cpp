// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "display_message_widget.h"

#include "ui_icon_codepoints.h"

#include "panel_widget_registry.h"
#include "src/ui/panel_widgets/content_chrome.h"
#include "text_measure.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

namespace helix {

void register_display_message_widget() {
    register_widget_factory("display_message", [](const std::string& instance_id) {
        return std::make_unique<DisplayMessageWidget>(instance_id);
    });
}

DisplayMessageWidget::DisplayMessageWidget(const std::string& instance_id)
    : PanelWidget(instance_id) {
    auto& own = instance_subjects();
    subj_.multiline = own.add_int("widget_multiline", 0);
    subj_.show_icon = own.add_int("widget_icon", 1);
}

DisplayMessageVerdict DisplayMessageWidget::decide(int width_px, int height_px) const {
    // The root's padding alone: the gap between the icon and the text is charged in the
    // decision, only when the icon is drawn.
    const ContentChrome chrome = content_padding_or_estimate(root(), "space_sm", "space_sm");
    const lv_font_t* body = theme_manager_get_font("font_body");
    const lv_font_t* icon_font = theme_manager_get_font("icon_font_sm");

    DisplayMessageInput in;
    in.content_w = width_px - chrome.w;
    in.content_h = height_px - chrome.h;
    in.line_h = line_px(body);
    in.icon_w = ui::measure_text_px(ui::icon::lookup_codepoint("message"), icon_font);
    in.icon_h = line_px(icon_font);
    in.gap = theme_manager_get_spacing("space_sm");
    // Roughly eight characters of body text: below that the icon costs more than it says.
    in.min_text_w = 4 * in.line_h;
    return decide_display_message_layout(in);
}

void DisplayMessageWidget::attach(lv_obj_t* /*widget_obj*/, lv_obj_t* /*parent_screen*/) {
    // Instances are recycled across rebuilds: the verdict is republished here too.
    relayout_for_granted_size();
    publish();
}

void DisplayMessageWidget::detach() {}

void DisplayMessageWidget::on_size_changed(int /*colspan*/, int /*rowspan*/, int width_px,
                                           int height_px) {
    verdict_ = decide(width_px, height_px);
    publish();
    spdlog::debug("[DisplayMessageWidget] on_size_changed {}x{} multiline={} icon={} fits={}",
                  width_px, height_px, verdict_.multiline, verdict_.show_icon, verdict_.fits);
}

bool DisplayMessageWidget::fits_at(int width_px, int height_px) const {
    return decide(width_px, height_px).fits;
}

void DisplayMessageWidget::publish() {
    lv_subject_set_int(subj_.multiline, verdict_.multiline ? 1 : 0);
    lv_subject_set_int(subj_.show_icon, verdict_.show_icon ? 1 : 0);
}

} // namespace helix
