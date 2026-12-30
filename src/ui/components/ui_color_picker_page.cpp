// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_color_picker_page.h"

#include "ui_keyboard_manager.h"
#include "ui_nav.h"

#include "color_recents.h"
#include "color_utils.h"
#include "core/static_panel_registry.h"
#include "lane_translation.h"

#include <spdlog/spdlog.h>

namespace helix::ui {

namespace {
/// 1 while the page carries a host's controls ("color_picker_host_controls").
helix::Subject s_host_controls_shown;
/// 1 while the page shows Confirm ("color_picker_confirm_shown").
helix::Subject s_confirm_shown;

void ensure_page_subjects() {
    if (!s_host_controls_shown.is_live()) {
        s_host_controls_shown.init_int(0);
        lv_xml_register_subject(nullptr, "color_picker_host_controls", &s_host_controls_shown);
    }
    if (!s_confirm_shown.is_live()) {
        s_confirm_shown.init_int(0);
        lv_xml_register_subject(nullptr, "color_picker_confirm_shown", &s_confirm_shown);
        lv_xml_register_event_cb(nullptr, "color_picker_page_confirm_cb",
                                 [](lv_event_t*) { get_color_picker_page().confirm(); });
    }
}
} // namespace

ColorPickerPage& get_color_picker_page() {
    return lazy_global<ColorPickerPage>("ColorPickerPage");
}

bool ColorPickerPage::open(lv_obj_t* parent_screen, uint32_t initial_rgb,
                           const ColorPickerConfig& config, std::function<void(uint32_t)> on_change,
                           std::function<void()> on_close, std::string host_controls,
                           std::function<void(uint32_t)> on_confirm) {
    initial_ = initial_rgb & 0xFFFFFF;
    config_ = config;
    config_.tabs_in_body = false;
    on_change_ = std::move(on_change);
    on_close_ = std::move(on_close);
    host_controls_ = std::move(host_controls);
    on_confirm_ = std::move(on_confirm);
    ensure_color_picker_view_subjects();
    ensure_page_subjects();
    lv_subject_set_int(&s_confirm_shown, config_.confirm ? 1 : 0);
    lv_subject_set_int(&s_host_controls_shown, host_controls_.empty() ? 0 : 1);
    return show(parent_screen);
}

void ColorPickerPage::confirm() {
    // A second tap during the slide-out must not confirm again or pop the form underneath.
    if (closing_) {
        return;
    }
    closing_ = true;
    if (on_confirm_) {
        on_confirm_(view_.color());
    }
    close();
}

void ColorPickerPage::before_show() {
    closing_ = false;
    // The page covers the field the user was typing in; its keyboard would stay up behind it.
    if (KeyboardManager::instance().is_visible()) {
        KeyboardManager::instance().hide();
    }
    lv_obj_t* root = get_root();
    lv_obj_t* body = root ? lv_obj_find_by_name(root, "cpp_body") : nullptr;
    if (!body) {
        spdlog::error("[ColorPickerPage] cpp_body missing");
        return;
    }
    if (lv_obj_t* host = lv_obj_find_by_name(root, "cpp_host_controls");
        host && !host_controls_.empty()) {
        lv_xml_create(host, host_controls_.c_str(), nullptr);
    }
    view_.attach(body, initial_, config_);
    view_.on_change([this](uint32_t rgb) {
        if (on_change_) {
            on_change_(rgb);
        }
    });
}

void ColorPickerPage::on_dismissed() {
    view_.detach();
    auto on_close = std::move(on_close_);
    on_close_ = nullptr;
    on_change_ = nullptr;
    on_confirm_ = nullptr;
    if (on_close) {
        on_close();
    }
}

void ColorPickerPage::on_ui_destroyed() {
    view_.detach();
}

// ColorPickerPanel

/// What one open of the page knows. Callbacks and flags live here, so the panel object
/// may be destroyed while the page is up and the page never reaches a dead host.
struct ColorPickerPanel::Session {
    uint32_t original = 0;
    uint32_t last = 0; ///< the color the host last saw
    bool open = true;
    bool confirmed = false;
    bool previewed = false;
    bool finished = false; ///< the host has been told the picker is over
    bool live = true;      ///< false once the panel is gone: no callback fires
    ColorPickerConfig config;
    bool remember = false;
    ColorPickerPanel::ColorCallback color;
    std::function<void(uint32_t)> preview;
    std::function<void()> restore;
    std::function<void()> dismiss;

    /// The picker is over: a pick that was not confirmed is put back, then the host hears
    /// the close. Once only, whichever way the picker ends.
    void finish() {
        open = false;
        if (finished)
            return;
        finished = true;
        if (!live)
            return;
        if (!confirmed && previewed) {
            if (preview && last != original) {
                preview(original);
            }
            if (restore)
                restore();
        }
        if (dismiss)
            dismiss();
    }
};

ColorPickerPanel::~ColorPickerPanel() {
    if (session_ && session_->open) {
        session_->live = false;
        get_color_picker_page().view().detach();
        get_color_picker_page().close();
    }
}

bool ColorPickerPanel::is_visible() const {
    return session_ && session_->open;
}

void ColorPickerPanel::hide() {
    if (!is_visible()) {
        return;
    }
    // The host may be about to tell its light to disconnect: the original goes back now,
    // not when the page has finished sliding away.
    session_->finish();
    get_color_picker_page().view().detach();
    get_color_picker_page().close();
}

bool ColorPickerPanel::show_with_color(lv_obj_t* parent, uint32_t initial_rgb) {
    auto session = std::make_shared<Session>();
    session->original = initial_rgb & 0xFFFFFF;
    session->last = session->original;
    session->config = config_;
    session->config.confirm = true;
    session->remember = remember_on_confirm_;
    session->color = color_callback_;
    session->preview = preview_callback_;
    session->restore = restore_callback_;
    session->dismiss = dismiss_callback_;
    session_ = session;

    const bool shown = get_color_picker_page().open(
        parent, session->original, session->config,
        [session](uint32_t rgb) {
            if (!session->live || session->finished)
                return;
            session->previewed = true;
            session->last = rgb;
            if (session->preview)
                session->preview(rgb);
        },
        [session]() { session->finish(); }, {},
        [session](uint32_t raw) {
            if (!session->live || session->finished)
                return;
            session->confirmed = true;
            const uint32_t rgb = helix::ams::picked_color(raw);
            if (session->remember && session->config.strip != ColorStrip::Custom) {
                ColorRecents::remember(session->config.strip == ColorStrip::LedRecents
                                           ? ColorRecents::Kind::Led
                                           : ColorRecents::Kind::Filament,
                                       rgb);
            }
            spdlog::info("[ColorPickerPanel] confirmed #{:06X}", rgb);
            if (session->color)
                session->color(rgb, helix::get_color_name_from_hex(
                                        rgb, get_color_picker_page().view().translucent()));
        });
    if (!shown) {
        session->open = false;
        session->finished = true;
        return false;
    }
    spdlog::info("[ColorPickerPanel] shown with #{:06X}", session->original);
    return true;
}

} // namespace helix::ui
