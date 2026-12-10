// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network_widget.h"

#include "ui_event_safety.h"
#include "ui_overlay_network_settings.h"

#include "core/log_redact.h"
#include "core/subject.h"
#include "core/timer_guard.h"
#include "ethernet_manager.h"
#include "lvgl.h"
#include "panel_widget_registry.h"
#include "subject_debug_registry.h"
#include "subject_managed_panel.h"
#include "widget_subjects.h"
#include "wifi_manager.h"

#include <spdlog/spdlog.h>

// Signal polling interval (5 seconds)
static constexpr uint32_t kSignalPollIntervalMs = 5000;

// Subjects owned by NetworkWidget module — created before XML bindings resolve
static helix::Subject s_network_icon_state;
static helix::WidgetSubjects s_subjects{"NetworkWidgetSubjects"};

static void network_widget_init_subjects() {
    s_subjects.ensure_init([] {
        // Integer subject: 0=disconnected, 1-4=wifi strength, 5=ethernet,
        // 6=wifi joined without an address yet
        s_network_icon_state.init_int(0);
        s_subjects.publish("home_network_icon_state", &s_network_icon_state);
        HELIX_SUBJECT_DEBUG_REGISTER(&s_network_icon_state, "home_network_icon_state",
                                     LV_SUBJECT_TYPE_INT);

        spdlog::debug("[NetworkWidget] Subjects initialized (icon_state)");
    });
}

namespace helix {
void register_network_widget() {
    register_widget_factory("network", [](const std::string& instance_id) {
        return std::make_unique<NetworkWidget>(instance_id);
    });
    register_widget_subjects("network", network_widget_init_subjects);

    // Register XML event callbacks at startup (before any XML is parsed)
    lv_xml_register_event_cb(nullptr, "network_clicked_cb", NetworkWidget::network_clicked_cb);
}
} // namespace helix

using namespace helix;

NetworkWidget::NetworkWidget(const std::string& instance_id,
                             std::shared_ptr<WiFiManager> wifi_manager)
    : TiledPanelWidget(instance_id, TileSizing::Content{"", "", "Network", false}),
      injected_wifi_manager_(std::move(wifi_manager)) {}

NetworkWidget::~NetworkWidget() {
    detach();
}

void NetworkWidget::attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) {
    widget_obj_ = widget_obj;
    parent_screen_ = parent_screen;
    active_ = true;

    // Use module-owned subjects (initialized via network_widget_init_subjects)
    network_icon_state_ = &s_network_icon_state;

    // The manager the tile was given, or, at every attach, the global one.
    wifi_manager_ = injected_wifi_manager_ ? injected_wifi_manager_ : get_wifi_manager();

    install_delete_hook(widget_obj_);

    ethernet_manager_ = std::make_unique<EthernetManager>();

    // Subscribe to WiFi backend state changes so the widget refreshes itself
    // when async init lands (prestonbrown/helixscreen#819): NetworkWidget
    // attaches during home-panel load and races the backend worker thread.
    // Without this, an initial empty STATUS response pins the widget on
    // 'Disconnected' until the user navigates away and back.
    //
    // force=true applies CONNECTED/DISCONNECTED events whatever
    // current_network_ holds, so neither the initial connection race nor a
    // disconnect can leave a stale icon up (prestonbrown/helixscreen#1059).
    // Ethernet is the one state it does not override; detect_network_type()
    // says why.
    if (wifi_manager_) {
        wifi_manager_->add_state_observer(lifetime_.token(), [this]() {
            // Mark backend as ready: this fires on READY, CONNECTED and
            // DISCONNECTED events. Once true, a non-forced detect_network_type()
            // re-checks WiFi status while the tile shows Disconnected.
            backend_ready_ = true;
            detect_network_type(true);
            ensure_signal_poll_timer();
        });
    }

    detect_network_type();
    ensure_signal_poll_timer();

    spdlog::debug("[NetworkWidget] Attached");
}

// Neuter rather than unlink. Every caller of cancel_signal_poll_timer() can run
// from inside lv_timer_handler: on_hooked_root_deleted() through a deferred
// lv_obj_delete_async() in a home-panel rebuild, detach() through
// ~NetworkWidget(), on_deactivate(), and the ethernet probe's defer body
// through UpdateQueue::process_pending(). lv_timer_delete() would unlink the
// timer from the list LVGL is currently walking (#750, #751).
// lv_timer_cancel_safe() also self-guards on lv_is_initialized(), which is what
// makes it safe from the destructor after lv_deinit().
void NetworkWidget::on_hooked_root_deleted() {
    // Runs inside LVGL's delete event: pointer drops, timer stop, guard expiry.
    //
    // The poll timer is the reason this needs more than pointer drops. It
    // carries `this`, and the widget outlives the tree on this path, so its
    // `self` check still passes and nulling the root does not stop it. Its body
    // writes a module-owned static subject rather than the tree, so it is not a
    // use-after-free on its own — but it keeps polling a screen that is gone,
    // and at process teardown that subject dies before the timer does.
    // lv_timer_cancel_safe() neuters rather than unlinks, which is what makes
    // stopping it safe from inside a delete event.
    lifetime_.invalidate();
    cancel_signal_poll_timer();
    network_icon_state_ = nullptr;
    widget_obj_ = nullptr;
    parent_screen_ = nullptr;
}

void NetworkWidget::ensure_signal_poll_timer() {
    // A WiFi answer can land after on_deactivate(); a hidden tile never polls.
    if (!active_ || signal_poll_timer_ || current_network_ != NetworkType::Wifi) {
        return;
    }
    signal_poll_timer_ = lv_timer_create(signal_poll_timer_cb, kSignalPollIntervalMs, this);
    spdlog::debug("[NetworkWidget] Started signal polling timer ({}ms)", kSignalPollIntervalMs);
}

void NetworkWidget::cancel_signal_poll_timer() {
    if (!signal_poll_timer_) {
        return;
    }
    helix::ui::lv_timer_cancel_safe(signal_poll_timer_);
    signal_poll_timer_ = nullptr;
}

void NetworkWidget::detach() {
    // Expire every token first: the WiFi status reads, the state observer and
    // the ethernet probe in flight all capture `this`, and the managers they
    // run through are reset below.
    lifetime_.invalidate();
    uninstall_delete_hook();

    cancel_signal_poll_timer();

    ethernet_manager_.reset();
    wifi_manager_.reset();
    network_icon_state_ = nullptr;

    if (widget_obj_) {
        widget_obj_ = nullptr;
    }
    parent_screen_ = nullptr;

    spdlog::debug("[NetworkWidget] Detached");
}

void NetworkWidget::on_activate() {
    active_ = true;
    // Re-detect network type in case it changed while on another panel
    detect_network_type();

    // Start signal polling timer when panel becomes visible (only for WiFi)
    ensure_signal_poll_timer();
}

void NetworkWidget::on_deactivate() {
    active_ = false;
    // Stop signal polling timer when panel is hidden (saves CPU)
    if (signal_poll_timer_) {
        cancel_signal_poll_timer();
        spdlog::debug("[NetworkWidget] Stopped signal polling timer");
    }
}

void NetworkWidget::detect_network_type(bool force) {
    // Priority: Ethernet > WiFi > Disconnected
    // Ensures users on wired connections see the Ethernet icon even if WiFi is also available.
    //
    // Both probes can block (a wpa_supplicant round trip; libhv ifconfig and
    // sysfs reads for Ethernet), so both run asynchronously. The WiFi answer
    // applies WiFi or Disconnected; the Ethernet answer upgrades to Ethernet.

    auto apply_wifi_fallback = [this]() {
        if (!wifi_manager_) {
            spdlog::info("[NetworkWidget] No network connection detected");
            set_network(NetworkType::Disconnected);
            return;
        }
        wifi_manager_->get_status_async(
            lifetime_.token(),
            [this](const WifiBackend::ConnectionStatus& status) { apply_wifi_status(status); });
    };

    if (!ethernet_manager_) {
        apply_wifi_fallback();
        return;
    }

    // Which calls refresh WiFi.
    //
    // On first activation (Unknown), always refresh WiFi so WiFi or
    // Disconnected shows whenever there is no Ethernet.
    //
    // On re-activation, keep the last-known state instead of blindly falling
    // back to WiFi/Disconnected — otherwise Ethernet-only hosts flicker
    // "Disconnected" -> "Ethernet" every time the panel activates while waiting
    // for the async probe to finish.
    //
    // Exception: once the backend has fired a state event (backend_ready_ ==
    // true) and we're currently Disconnected, re-check WiFi status. A widget
    // that attached before the backend finished init would otherwise stay
    // pinned on Disconnected, since the READY event came too early to trigger
    // a refresh.
    //
    // When force=true (from state observer callback), always re-check WiFi so
    // CONNECTED/DISCONNECTED events are reflected even when current_network_
    // is already Wifi; without it a disconnect leaves the connected icon up and
    // a first connection shows late (prestonbrown/helixscreen#1059).
    //
    // But do NOT force when we're already on Ethernet: Ethernet is the highest
    // priority state, and applying the WiFi/Disconnected fallback would flip
    // the icon away from Ethernet until the async probe re-upgrades it — a
    // visible Ethernet -> (WiFi/Disconnected) -> Ethernet flicker on every WiFi
    // event. The async probe below still keeps Ethernet current.
    if ((force && current_network_ != NetworkType::Ethernet) ||
        current_network_ == NetworkType::Unknown ||
        (backend_ready_ && current_network_ == NetworkType::Disconnected)) {
        apply_wifi_fallback();
    }

    auto tok = lifetime_.token();
    ethernet_manager_->get_info_async([this, tok](const EthernetInfo& info) {
        // No bg-thread tok.expired() check: tok.defer() below gates atomically on the
        // main thread (.claude/rules/threading.md rule 2; a bare check here trips
        // the L081 Mechanism C runtime detector).
        if (!info.connected)
            return; // Wifi/disconnected already reflected
        EthernetInfo info_copy = info;
        tok.defer("NetworkWidget::apply_ethernet_detection", [this, info_copy]() {
            spdlog::debug("[NetworkWidget] Detected Ethernet connection on {} ({})",
                          info_copy.interface, info_copy.ip_address);
            set_network(NetworkType::Ethernet);
            // Stop polling timer — ethernet doesn't need signal polling
            cancel_signal_poll_timer();
        });
    });
}

void NetworkWidget::apply_wifi_status(const WifiBackend::ConnectionStatus& status) {
    // The Ethernet probe can land first; Ethernet outranks anything WiFi says.
    if (current_network_ == NetworkType::Ethernet) {
        return;
    }
    last_wifi_signal_ = status.signal_strength;
    last_wifi_phase_ = helix::ui::wifi::link_phase(status);
    if (status.connected) {
        spdlog::info("[NetworkWidget] Detected WiFi connection ({})",
                     helix::redact::ssid(status.ssid));
        set_network(NetworkType::Wifi);
        ensure_signal_poll_timer();
    } else {
        spdlog::info("[NetworkWidget] No network connection detected");
        set_network(NetworkType::Disconnected);
    }
}

void NetworkWidget::poll_wifi_signal() {
    if (!wifi_manager_) {
        return;
    }
    wifi_manager_->get_status_async(lifetime_.token(),
                                    [this](const WifiBackend::ConnectionStatus& status) {
                                        if (current_network_ != NetworkType::Wifi) {
                                            return;
                                        }
                                        last_wifi_signal_ = status.signal_strength;
                                        last_wifi_phase_ = helix::ui::wifi::link_phase(status);
                                        update_network_icon_state();
                                    });
}

void NetworkWidget::set_network(NetworkType type) {
    current_network_ = type;

    // Update the icon state from the cached WiFi signal
    update_network_icon_state();

    spdlog::debug("[NetworkWidget] Network type set to {} (icon state computed)",
                  static_cast<int>(type));
}

int NetworkWidget::compute_network_icon_state() const {
    // State values:
    // 0 = Disconnected (wifi_off, disabled variant)
    // 1 = WiFi strength 1 (<=25%, warning variant)
    // 2 = WiFi strength 2 (26-50%, secondary variant)
    // 3 = WiFi strength 3 (51-75%, secondary variant)
    // 4 = WiFi strength 4 (>75%, secondary variant)
    // 5 = Ethernet connected (success variant)
    // 6 = WiFi joined, IPv4 address still pending (wifi_alert, warning variant)

    if (current_network_ == NetworkType::Disconnected) {
        spdlog::trace("[NetworkWidget] Network disconnected -> state 0");
        return 0;
    }

    if (current_network_ == NetworkType::Ethernet) {
        spdlog::trace("[NetworkWidget] Network ethernet -> state 5");
        return 5;
    }

    if (last_wifi_phase_ == helix::ui::wifi::LinkPhase::GettingAddress ||
        last_wifi_phase_ == helix::ui::wifi::LinkPhase::NoAddress) {
        spdlog::trace("[NetworkWidget] WiFi joined, awaiting address -> state 6");
        return 6;
    }

    // WiFi - the signal strength the last status read returned
    const int signal = last_wifi_signal_;

    // Map signal percentage to icon state (1-4)
    int state;
    if (signal <= 25)
        state = 1; // Weak (warning)
    else if (signal <= 50)
        state = 2; // Fair
    else if (signal <= 75)
        state = 3; // Good
    else
        state = 4; // Strong

    spdlog::trace("[NetworkWidget] WiFi signal {}% -> state {}", signal, state);
    return state;
}

void NetworkWidget::update_network_icon_state() {
    if (!network_icon_state_) {
        return;
    }

    int new_state = compute_network_icon_state();
    int old_state = lv_subject_get_int(network_icon_state_);

    if (new_state != old_state) {
        lv_subject_set_int(network_icon_state_, new_state);
        spdlog::debug("[NetworkWidget] Network icon state: {} -> {}", old_state, new_state);
    }
}

void NetworkWidget::handle_network_clicked() {
    spdlog::info("[NetworkWidget] Network icon clicked - opening network settings directly");

    // Open Network settings overlay directly (same call as the Network row of
    // the Connection settings overlay)
    get_network_settings_overlay().show(parent_screen_);
}

void NetworkWidget::signal_poll_timer_cb(lv_timer_t* timer) {
    auto* self = static_cast<NetworkWidget*>(lv_timer_get_user_data(timer));
    if (self && self->current_network_ == NetworkType::Wifi) {
        self->poll_wifi_signal();
    }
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
