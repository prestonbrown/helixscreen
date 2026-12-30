// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "upgrade_banner.h"

#include "ui_nav.h"
#include "ui_panel_common.h"
#include "ui_settings_updates.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "printer_state.h"
#include "system/update_checker.h"
#include "upgrade_nudge.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>

namespace helix {

namespace {

// Subject-backed message text ("HelixScreen <version> is available — update
// now"). Buffer is static since one banner exists for the app's lifetime.
constexpr size_t kMessageBufSize = 128;
char g_message_buf[kMessageBufSize] = "";

// The banner root sits directly on lv_layer_top and carries its owner as user data.
UpgradeBanner* owner_of(lv_event_t* e) {
    auto* obj = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    lv_obj_t* top = lv_layer_top();
    while (obj && lv_obj_get_parent(obj) != top) {
        obj = lv_obj_get_parent(obj);
    }
    return obj ? static_cast<UpgradeBanner*>(lv_obj_get_user_data(obj)) : nullptr;
}

} // namespace

void UpgradeBanner::init() {
    if (banner_) {
        return; // already initialized
    }

    // Create + register the text subject before the XML is instantiated so
    // the `bind_text="upgrade_banner_text"` binding resolves to our buffer.
    if (!message_subject_initialized_) {
        message_subject_.init_string(g_message_buf, nullptr, kMessageBufSize, "");
        subjects_.publish("upgrade_banner_text", &message_subject_);
        // The navbar's Settings dot binds this; init() runs before the navbar XML is created.
        badge_subject_.init_int(0);
        subjects_.publish("upgrade_settings_badge", &badge_subject_);
        message_subject_initialized_ = true;
    }

    // Register XML event callbacks exactly once. lv_xml_register_event_cb
    // tolerates double-registration but we guard for clarity.
    lv_xml_register_event_cb(nullptr, "on_upgrade_banner_update",
                             &UpgradeBanner::on_update_clicked);
    lv_xml_register_event_cb(nullptr, "on_upgrade_banner_dismiss",
                             &UpgradeBanner::on_dismiss_clicked);

    // Create the banner as a child of lv_layer_top so it floats above panels.
    banner_ = helix::ui::create_xml_hidden(lv_layer_top(), "upgrade_banner");
    if (!banner_) {
        spdlog::error("[UpgradeBanner] Failed to instantiate upgrade_banner XML component");
        return;
    }

    // Align to the top edge of the screen; layer_top already covers the
    // full display, so the banner just sits at y=0.
    lv_obj_align(banner_, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_user_data(banner_, this);

    // Observe UpdateChecker status so the banner reappears/reevaluates when
    // a new version is detected. lifetime token keeps deferred callbacks
    // safe if init() is somehow called late (shouldn't happen, but defensive).
    auto tok = lifetime_.token();
    status_observer_ = helix::ui::observe<int>(
        UpdateChecker::instance().status_subject(), this,
        [tok](UpgradeBanner* self, int /*status*/) {
            if (tok.expired())
                return;
            self->refresh();
        },
        UpdateChecker::instance().get_subjects_lifetime());

    // Also re-render when the available version string changes — the text
    // shown in the banner comes from UpdateChecker::get_cached_update().
    version_observer_ = helix::ui::observe<const char*>(
        UpdateChecker::instance().new_version_subject(), this,
        [tok](UpgradeBanner* self, const char* /*version*/) {
            if (tok.expired())
                return;
            self->refresh();
        },
        UpdateChecker::instance().get_subjects_lifetime());

    refresh();
    spdlog::debug("[UpgradeBanner] Initialized (hidden)");
}

void UpgradeBanner::shutdown() {
    // Lifetimes reset before observers per #705 (same rule that bit thermistor).
    lifetime_.invalidate();
    status_observer_.reset();
    version_observer_.reset();

    if (banner_ && lv_is_initialized()) {
        lv_obj_delete(banner_);
    }
    banner_ = nullptr;

    subjects_.deinit_all();
    message_subject_initialized_ = false;
}

void UpgradeBanner::refresh() {
    // Re-read UpgradeNudge intensity in case it was toggled via settings
    // without an explicit reload call. Cheap: a single lock + Config read.
    UpgradeNudge::instance().reload();
    evaluate_visibility();
}

void UpgradeBanner::update_message_text() {
    std::string version = UpgradeNudge::instance().get_available_version();
    if (version == last_rendered_version_) {
        return;
    }
    last_rendered_version_ = version;

    // Schema: "HelixScreen <version> is available — tap Update". Keep it
    // short; wider locales may wrap. The label uses long_mode="dots" so
    // overflow truncates rather than overflowing the banner height.
    std::string text;
    if (version.empty()) {
        text = lv_tr("An update is available");
    } else {
        text = fmt::format(lv_tr("HelixScreen {} is available — tap Update"), version);
    }

    size_t n = std::min<size_t>(text.size(), kMessageBufSize - 1);
    std::memcpy(g_message_buf, text.data(), n);
    g_message_buf[n] = '\0';
    lv_subject_notify(&message_subject_);
}

void UpgradeBanner::evaluate_visibility() {
    if (!banner_) {
        return;
    }

    lv_subject_set_int(badge_subject_.get(),
                       UpgradeNudge::instance().should_show_settings_badge() ? 1 : 0);

    bool should_show = UpgradeNudge::instance().should_show_banner();
    if (should_show) {
        update_message_text();
        lv_obj_set_hidden(banner_, false);
    } else {
        lv_obj_set_hidden(banner_, true);
    }
}

void UpgradeBanner::on_update_clicked(lv_event_t* /*e*/) {
    spdlog::info("[UpgradeBanner] Update clicked - opening Settings > Updates");
    helix::nav::set_active(PanelId::Settings);
    helix::settings::get_updates_settings_overlay().show(lv_screen_active());
}

void UpgradeBanner::on_dismiss_clicked(lv_event_t* e) {
    spdlog::info("[UpgradeBanner] Dismissed for current version");
    UpgradeNudge::instance().dismiss_current_version();
    if (auto* self = owner_of(e)) {
        self->evaluate_visibility();
    }
}

} // namespace helix
