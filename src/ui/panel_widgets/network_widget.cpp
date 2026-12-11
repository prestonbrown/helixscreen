// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network_widget.h"

#include "ui_event_safety.h"
#include "ui_overlay_network_settings.h"

#include "lvgl.h"
#include "panel_widget_registry.h"
#include "src/ui/panel_widgets/network_model.h"
#include "wifi_manager.h"

#include <spdlog/spdlog.h>

namespace helix {
void register_network_widget() {
    register_widget_factory("network", [](const std::string& instance_id) {
        return std::make_unique<NetworkWidget>(instance_id);
    });
    register_widget_subjects("network", network_model::init_subjects);

    // Register XML event callbacks at startup (before any XML is parsed)
    lv_xml_register_event_cb(nullptr, "network_clicked_cb", NetworkWidget::network_clicked_cb);
}
} // namespace helix

using namespace helix;

NetworkWidget::NetworkWidget(const std::string& instance_id,
                             std::shared_ptr<WiFiManager> wifi_manager)
    : TiledPanelWidget(instance_id, TileSizing::Content{"", "", "Network", false}),
      injected_wifi_manager_(std::move(wifi_manager)) {
    // Before the manager parses the component, which drops a binding whose
    // subject is missing at parse time.
    network_model::init_subjects();
}

NetworkWidget::~NetworkWidget() {
    detach();
}

void NetworkWidget::attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) {
    widget_obj_ = widget_obj;
    parent_screen_ = parent_screen;
    install_delete_hook(widget_obj_);

    if (!held_) {
        held_ = true;
        network_model::hold(injected_wifi_manager_);
    }
    set_active(true);

    spdlog::debug("[NetworkWidget] Attached");
}

void NetworkWidget::set_active(bool active) {
    if (active == active_)
        return;
    active_ = active;
    if (active)
        network_model::activate();
    else
        network_model::deactivate();
}

void NetworkWidget::let_go() {
    set_active(false);
    if (held_) {
        held_ = false;
        network_model::release();
    }
    widget_obj_ = nullptr;
    parent_screen_ = nullptr;
}

void NetworkWidget::on_hooked_root_deleted() {
    // Runs inside LVGL's delete event. The tile is gone, so this copy stops
    // counting toward the connection watch and its poll.
    let_go();
}

void NetworkWidget::detach() {
    uninstall_delete_hook();
    let_go();
    spdlog::debug("[NetworkWidget] Detached");
}

void NetworkWidget::on_activate() {
    set_active(held_);
}

void NetworkWidget::on_deactivate() {
    set_active(false);
}

void NetworkWidget::handle_network_clicked() {
    spdlog::info("[NetworkWidget] Network icon clicked - opening network settings directly");

    // Open Network settings overlay directly (same call as the Network row of
    // the Connection settings overlay)
    get_network_settings_overlay().show(parent_screen_);
}

void NetworkWidget::network_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[NetworkWidget] network_clicked_cb");
    auto* self = panel_widget_from_event<NetworkWidget>(e);
    if (self) {
        self->record_interaction();
        self->handle_network_clicked();
    }
    LVGL_SAFE_EVENT_CB_END();
}
