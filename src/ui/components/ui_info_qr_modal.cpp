// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_info_qr_modal.h"

#include "ui_qr_code.h"

#include <lvgl.h>
#include <memory>

namespace helix::ui {

InfoQrModal::InfoQrModal(Config config) : config_(std::move(config)) {}

bool InfoQrModal::show_modal(lv_obj_t* parent) {
    const std::string ok_text = config_.ok_text.empty() ? lv_tr("OK") : config_.ok_text;
    const char* attrs[] = {
        "icon_name", config_.icon.c_str(),    "title",    config_.title.c_str(),
        "message",   config_.message.c_str(), "url_text", config_.url_text.c_str(),
        "ok_text",   ok_text.c_str(),         nullptr,
    };
    return show(parent, attrs);
}

bool InfoQrModal::show_owned(Config config) {
    auto modal = std::make_unique<InfoQrModal>(std::move(config));
    if (!modal->show_modal(lv_screen_active())) {
        return false; // the unique_ptr frees the never-shown instance
    }
    lv_obj_t* backdrop = modal->backdrop();
    ModalStack::instance().assume_ownership(backdrop, std::move(modal));
    return true;
}

void InfoQrModal::on_show() {
    wire_ok_button("btn_ok");
    create_qr_code();
}

void InfoQrModal::on_ok() {
    if (config_.on_ok) {
        config_.on_ok();
    }
    Modal::on_ok();
}

void InfoQrModal::on_escape() {
    if (!config_.stays_open) {
        Modal::on_escape();
    }
}

void InfoQrModal::on_backdrop_tap() {
    if (!config_.stays_open) {
        Modal::on_backdrop_tap();
    }
}

void InfoQrModal::create_qr_code() {
    // A proportion of the dialog width, clamped to a scannable range and to what leaves the
    // lines around it room on a short screen.
    lv_obj_update_layout(dialog());
    const int32_t tallest = lv_display_get_vertical_resolution(nullptr) * 49 / 100;
    const int32_t qr_size =
        LV_CLAMP(120, LV_MIN(lv_obj_get_content_width(dialog()) * 2 / 5, tallest), 200);
    lv_obj_t* qr = helix::ui::create_qr_code(dialog(), config_.url, qr_size, "InfoQrModal");
#if LV_USE_QRCODE
    if (qr && config_.quiet_zone) {
        lv_qrcode_set_quiet_zone(qr, true);
        lv_qrcode_update(qr, config_.url.data(), static_cast<uint32_t>(config_.url.size()));
    }
#else
    (void)qr;
#endif
}

} // namespace helix::ui
