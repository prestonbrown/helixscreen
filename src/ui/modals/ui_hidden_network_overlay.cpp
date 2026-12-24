// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_hidden_network_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_nav.h"
#include "ui_utils.h"

#include "core/log_redact.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "wifi_manager.h"

#include <spdlog/spdlog.h>

#include <lvgl.h>
#include <string>
#include <utility>

namespace helix::ui {

HiddenNetworkOverlay::~HiddenNetworkOverlay() {
    join_lifetime_.invalidate();
}

void HiddenNetworkOverlay::init_subjects() {
    UI_MANAGED_SUBJECT_INT(connecting_, 0, "hidden_connecting", subjects_);
    UI_MANAGED_SUBJECT_STRING(error_, error_buf_, "", "hidden_network_error", subjects_);
    UI_MANAGED_SUBJECT_INT(has_error_, 0, "hidden_network_has_error", subjects_);
}

void HiddenNetworkOverlay::register_callbacks() {
    register_xml_callbacks({
        {"hidden_network_connect_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<HiddenNetworkOverlay>(e))
                 self->handle_connect();
         }},
    });
}

bool HiddenNetworkOverlay::open(std::shared_ptr<helix::WiFiManager> wifi,
                                HiddenJoinCallback on_event) {
    wifi_ = std::move(wifi);
    on_event_ = std::move(on_event);
    return show(lv_screen_active());
}

void HiddenNetworkOverlay::before_show() {
    FormPanelOverlay::before_show();
    lv_subject_set_int(&connecting_, 0);
    show_error("");
}

void HiddenNetworkOverlay::on_activate() {
    FormPanelOverlay::on_activate();
    // The name is the first thing typed. Focusing it raises the keyboard, so it waits
    // until the panel is on top of the stack: earlier, the panel would cover the keyboard.
    // A wake from sleep or a fault screen keeps the field the user is in.
    if (take_wake()) {
        return;
    }
    if (lv_obj_t* ssid_input = find_widget("ssid_input")) {
        if (lv_group_get_default() && !(lv_obj_get_state(ssid_input) & LV_STATE_FOCUSED)) {
            lv_group_focus_obj(ssid_input);
        }
    }
}

void HiddenNetworkOverlay::on_dismissed() {
    // A join in flight keeps what it captured; the next opening brings its own.
    wifi_.reset();
    on_event_ = nullptr;
}

lv_obj_t* HiddenNetworkOverlay::find_widget(const char* name) const {
    return get_root() ? lv_obj_find_by_name(get_root(), name) : nullptr;
}

bool HiddenNetworkOverlay::form_dirty() const {
    // Back during a join leaves it running; there is nothing to ask about.
    if (!get_root() || lv_subject_get_int(const_cast<lv_subject_t*>(&connecting_)) == 1) {
        return false;
    }
    for (const char* name : {"ssid_input", "password_input"}) {
        lv_obj_t* field = find_widget(name);
        const char* text = field ? lv_textarea_get_text(field) : nullptr;
        if (text && *text) {
            return true;
        }
    }
    return false;
}

void HiddenNetworkOverlay::show_error(const std::string& message) {
    lv_subject_set_string(&error_, message.c_str());
    lv_subject_set_int(&has_error_, message.empty() ? 0 : 1);
}

void HiddenNetworkOverlay::handle_connect() {
    lv_obj_t* ssid_input = find_widget("ssid_input");
    const char* typed = ssid_input ? lv_textarea_get_text(ssid_input) : nullptr;
    const std::string ssid = typed ? typed : "";
    if (ssid.empty()) {
        show_error(lv_tr("Network name cannot be empty"));
        return;
    }

    // Security index 0 is "None", which takes no password.
    lv_obj_t* security_dropdown = find_widget("security_dropdown");
    const uint32_t security = security_dropdown ? lv_dropdown_get_selected(security_dropdown) : 0;
    std::string password;
    if (security > 0) {
        lv_obj_t* password_input = find_widget("password_input");
        const char* pwd = password_input ? lv_textarea_get_text(password_input) : nullptr;
        password = pwd ? pwd : "";
        if (password.empty()) {
            show_error(lv_tr("Password is required for secured networks"));
            return;
        }
    }

    if (!wifi_) {
        spdlog::error("[HiddenNetworkOverlay] No WiFi manager");
        show_error(lv_tr("WiFi unavailable"));
        return;
    }

    if (lv_subject_get_int(&connecting_) == 1) {
        return; // a second tap while a join is out
    }
    spdlog::info("[HiddenNetworkOverlay] Joining hidden network {} (security {})",
                 helix::redact::ssid(ssid), security);
    show_error("");
    lv_subject_set_int(&connecting_, 1);
    const uint32_t generation = ++join_generation_;
    const unsigned opening = open_generation();
    if (on_event_) {
        on_event_(HiddenJoin::Started, ssid);
    }

    auto token = join_lifetime_.token();
    wifi_->connect(
        ssid, password,
        [this, token, ssid, generation, opening,
         on_event = on_event_](bool success, const std::string& error, WiFiResult result) {
            token.defer([this, ssid, generation, opening, on_event, success, error, result]() {
                // A later join or a later opening owns the form; this one only reports. A page
                // hidden by sleep or a fault screen is still this opening's.
                const bool current = generation == join_generation_ &&
                                     opening == open_generation() &&
                                     helix::nav::is_open(get_root());
                if (current) {
                    lv_subject_set_int(&connecting_, 0);
                }
                if (success) {
                    spdlog::info("[HiddenNetworkOverlay] Joined hidden network {}",
                                 helix::redact::ssid(ssid));
                    if (current) {
                        leave();
                    }
                } else {
                    spdlog::error("[HiddenNetworkOverlay] Joining hidden network failed: {}",
                                  helix::redact::names_in_text(error, ssid));
                    if (current) {
                        show_error(helix::connect_failure_message(
                            result, error, lv_tr("Connection failed. Check credentials.")));
                    }
                }
                if (on_event) {
                    on_event(success ? HiddenJoin::Joined : HiddenJoin::Failed, ssid);
                }
            });
        },
        // The SSID was typed, not picked from the scan list: the backend must not
        // match it against a scan cache.
        /*is_hidden=*/true);
}

bool show_hidden_network_overlay(std::shared_ptr<helix::WiFiManager> wifi,
                                 HiddenJoinCallback on_event) {
    auto& overlay = helix::lazy_global<HiddenNetworkOverlay>("HiddenNetworkOverlay");
    // A second open while the panel is up must not swap its manager or callback. A tree
    // the nav stack no longer holds was torn down behind the panel (a screen rebuild).
    if (overlay.is_visible()) {
        if (helix::nav::is_open(overlay.get_root())) {
            return true;
        }
        overlay.destroy_overlay_ui();
    }
    if (!overlay.open(std::move(wifi), std::move(on_event))) {
        spdlog::error("[HiddenNetworkOverlay] Failed to show");
        return false;
    }
    return true;
}

} // namespace helix::ui
