// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network_model.h"

#include "async_lifetime_guard.h"
#include "core/log_redact.h"
#include "core/subject.h"
#include "core/timer_guard.h"
#include "ethernet_manager.h"
#include "network_type.h"
#include "subject_managed_panel.h"
#include "widget_subjects.h"
#include "wifi_backend.h"
#include "wifi_manager.h"
#include "wifi_ui_utils.h"

#include <spdlog/spdlog.h>

namespace helix::network_model {

namespace {

constexpr uint32_t kSignalPollIntervalMs = 5000;

Subject s_icon_state;
WidgetSubjects s_subjects{"NetworkModelSubjects"};

int s_holders = 0;
int s_active = 0; // Held tiles on screen
std::shared_ptr<WiFiManager> s_wifi;
std::unique_ptr<EthernetManager> s_ethernet;

NetworkType s_current = NetworkType::Unknown;
int s_last_signal = 0; // Last signal strength a status read returned
// Last link phase a status read returned; GettingAddress or NoAddress shows the alert icon.
ui::wifi::LinkPhase s_last_phase = ui::wifi::LinkPhase::Disconnected;
// True once the WiFi backend has fired READY, CONNECTED or DISCONNECTED
bool s_backend_ready = false;
lv_timer_t* s_poll_timer = nullptr;

// Every token expires at the last release, so a WiFi status read or Ethernet
// probe that lands late applies nothing to managers that are gone.
AsyncLifetimeGuard s_lifetime;

int compute_icon_state() {
    if (s_current == NetworkType::Disconnected)
        return 0;
    if (s_current == NetworkType::Ethernet)
        return 5;
    if (s_last_phase == ui::wifi::LinkPhase::GettingAddress ||
        s_last_phase == ui::wifi::LinkPhase::NoAddress)
        return 6;
    // WiFi: the signal strength the last status read returned, in four steps.
    if (s_last_signal <= 25)
        return 1;
    if (s_last_signal <= 50)
        return 2;
    if (s_last_signal <= 75)
        return 3;
    return 4;
}

void update_icon_state() {
    if (!s_icon_state.is_live())
        return;
    const int new_state = compute_icon_state();
    const int old_state = lv_subject_get_int(&s_icon_state);
    if (new_state != old_state) {
        lv_subject_set_int(&s_icon_state, new_state);
        spdlog::debug("[NetworkModel] Network icon state: {} -> {}", old_state, new_state);
    }
}

void set_network(NetworkType type) {
    s_current = type;
    update_icon_state();
}

// Neuter rather than unlink: the callers can run from inside lv_timer_handler
// (a tile's delete event, the Ethernet probe's defer body through
// UpdateQueue::process_pending()), and lv_timer_cancel_safe() also self-guards
// on lv_is_initialized().
void cancel_poll_timer() {
    if (!s_poll_timer)
        return;
    ui::lv_timer_cancel_safe(s_poll_timer);
    s_poll_timer = nullptr;
}

void poll_wifi_signal() {
    if (!s_wifi)
        return;
    s_wifi->get_status_async(s_lifetime.token(), [](const WifiBackend::ConnectionStatus& status) {
        if (s_current != NetworkType::Wifi)
            return;
        s_last_signal = status.signal_strength;
        s_last_phase = ui::wifi::link_phase(status);
        update_icon_state();
    });
}

void on_poll_timer(lv_timer_t*) {
    if (s_current == NetworkType::Wifi)
        poll_wifi_signal();
}

void ensure_poll_timer() {
    // A WiFi answer can land after the last tile left the screen; then nothing polls.
    if (s_active == 0 || s_poll_timer || s_current != NetworkType::Wifi)
        return;
    s_poll_timer = lv_timer_create(on_poll_timer, kSignalPollIntervalMs, nullptr);
    spdlog::debug("[NetworkModel] Started signal polling timer ({}ms)", kSignalPollIntervalMs);
}

void apply_wifi_status(const WifiBackend::ConnectionStatus& status) {
    // The Ethernet probe can land first; Ethernet outranks anything WiFi says.
    if (s_current == NetworkType::Ethernet)
        return;
    s_last_signal = status.signal_strength;
    s_last_phase = ui::wifi::link_phase(status);
    if (status.connected) {
        spdlog::info("[NetworkModel] Detected WiFi connection ({})", redact::ssid(status.ssid));
        set_network(NetworkType::Wifi);
        ensure_poll_timer();
    } else {
        spdlog::info("[NetworkModel] No network connection detected");
        set_network(NetworkType::Disconnected);
    }
}

void detect(bool force = false) {
    // Priority: Ethernet > WiFi > Disconnected, so a wired host shows Ethernet
    // even with WiFi up. Both probes can block (a wpa_supplicant round trip;
    // libhv ifconfig and sysfs reads for Ethernet), so both run asynchronously.
    // The WiFi answer applies WiFi or Disconnected; the Ethernet answer
    // upgrades to Ethernet.
    auto apply_wifi_fallback = []() {
        if (!s_wifi) {
            spdlog::info("[NetworkModel] No network connection detected");
            set_network(NetworkType::Disconnected);
            return;
        }
        s_wifi->get_status_async(s_lifetime.token(), [](const WifiBackend::ConnectionStatus& st) {
            apply_wifi_status(st);
        });
    };

    if (!s_ethernet) {
        apply_wifi_fallback();
        return;
    }

    // Which calls refresh WiFi.
    //
    // The first time (Unknown), always, so WiFi or Disconnected shows whenever
    // there is no Ethernet.
    //
    // Later, keep the last-known state instead of falling back to
    // WiFi/Disconnected, or an Ethernet-only host flickers "Disconnected" ->
    // "Ethernet" on every activation while the async probe runs.
    //
    // Exception: once the backend has fired a state event and the tile shows
    // Disconnected, re-check WiFi: a tile that attached before the backend
    // finished init would otherwise stay on Disconnected.
    //
    // force (from the state observer) re-checks WiFi whatever is shown, so a
    // CONNECTED or DISCONNECTED event always lands (prestonbrown/helixscreen#1059),
    // except over Ethernet, the highest priority, where the WiFi fallback would
    // flick the icon away from Ethernet until the probe re-upgrades it.
    if ((force && s_current != NetworkType::Ethernet) || s_current == NetworkType::Unknown ||
        (s_backend_ready && s_current == NetworkType::Disconnected)) {
        apply_wifi_fallback();
    }

    auto tok = s_lifetime.token();
    s_ethernet->get_info_async([tok](const EthernetInfo& info) {
        // No bg-thread tok.expired() check: tok.defer() below gates atomically on
        // the main thread (.claude/rules/threading.md rule 2).
        if (!info.connected)
            return; // Wifi/disconnected already reflected
        EthernetInfo info_copy = info;
        tok.defer("network_model::apply_ethernet_detection", [info_copy]() {
            spdlog::debug("[NetworkModel] Detected Ethernet connection on {} ({})",
                          info_copy.interface, info_copy.ip_address);
            set_network(NetworkType::Ethernet);
            // Ethernet needs no signal polling
            cancel_poll_timer();
        });
    });
}

} // namespace

void init_subjects() {
    s_subjects.ensure_init(
        [] { UI_MANAGED_SUBJECT_INT(s_icon_state, 0, "home_network_icon_state", s_subjects); });
}

void hold(std::shared_ptr<WiFiManager> wifi_manager) {
    if (s_holders++ > 0)
        return;
    s_wifi = wifi_manager ? std::move(wifi_manager) : get_wifi_manager();
    s_ethernet = std::make_unique<EthernetManager>();
    s_current = NetworkType::Unknown;
    s_backend_ready = false;

    // Refresh when the backend's async init lands (prestonbrown/helixscreen#819):
    // tiles attach during home-panel load and race the backend worker thread,
    // and an initial empty STATUS answer would otherwise pin them on
    // Disconnected. This fires on READY, CONNECTED and DISCONNECTED.
    if (s_wifi) {
        s_wifi->add_state_observer(s_lifetime.token(), []() {
            s_backend_ready = true;
            detect(true);
            ensure_poll_timer();
        });
    }
}

void release() {
    if (s_holders == 0 || --s_holders > 0)
        return;
    // Expire every token first: the status reads, the state observer and the
    // Ethernet probe in flight run through the managers reset below.
    s_lifetime.invalidate();
    cancel_poll_timer();
    s_ethernet.reset();
    s_wifi.reset();
}

void activate() {
    if (s_active++ == 0) {
        // Detect, or re-detect in case the connection changed while no tile was on screen.
        detect();
    }
    ensure_poll_timer();
}

void deactivate() {
    if (s_active == 0 || --s_active > 0)
        return;
    if (s_poll_timer) {
        cancel_poll_timer();
        spdlog::debug("[NetworkModel] Stopped signal polling timer");
    }
}

lv_timer_t* poll_timer() {
    return s_poll_timer;
}

} // namespace helix::network_model
