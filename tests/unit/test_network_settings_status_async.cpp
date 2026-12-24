// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_overlay_ipv4_settings.h"
#include "ui_overlay_network_settings.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/lvgl_event_hook_probe.h"
#include "../test_helpers/network_settings_overlay_test_access.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/wifi_manager_test_access.h"
#include "../ui_test_utils.h"
#include "async_lifetime_guard.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "ethernet_backend_mock.h"
#include "ipv4_config_system.h"
#include "runtime_config.h"
#include "wifi_backend_mock.h"
#include "wifi_manager.h"

#include <algorithm>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

// The Network settings overlay reads the connection through
// WiFiManager::get_status_async(): on wpa_supplicant a status read is a
// control-socket round trip that can wait 10s, so no path may make one on the
// UI thread, and an answer the user has since overtaken must not land.

using Access = NetworkSettingsOverlayTestAccess;

namespace {

constexpr const char* kSsid = "HomeNet";
constexpr const char* kIp = "192.168.1.77";
constexpr const char* kMockMac = "de:ad:be:ef:ca:fe"; // WifiBackendMock::get_status

class OverlayStatusFixture : public LVGLUITestFixture {
  protected:
    ScopedRuntimeConfig scoped_config;
    WifiBackendMock* wifi = nullptr;

    OverlayStatusFixture() {
        get_runtime_config()->test_mode = true;
        get_runtime_config()->use_real_wifi = false;
        helix::http::HttpExecutor::fast().start();

        auto backend = std::make_unique<WifiBackendMock>();
        REQUIRE(backend->start().success());
        wifi = backend.get();
        manager_ = std::make_shared<helix::WiFiManager>(std::move(backend), /*silent=*/true);
        manager_->init_self_reference(manager_);

        overlay_ = std::make_unique<NetworkSettingsOverlay>();
        overlay_->init_subjects();
        overlay_->register_callbacks();
        Access::wifi_manager(*overlay_) = manager_;
        REQUIRE(overlay_->create(test_screen()) != nullptr);
        // create() issues a status read of its own; settle it first.
        await_earlier_answers();

        wifi->set_connected_state(true, kSsid, kIp, 70);
        wifi->clear_status_callers();
    }

    ~OverlayStatusFixture() override {
        wifi->release_held_status();
        Access::password_modal(*overlay_) = nullptr;
    }

    NetworkSettingsOverlay& overlay() {
        return *overlay_;
    }

    /// Answers are delivered in the order they were read, so once a probe
    /// issued now is answered, every earlier answer has been applied.
    void await_earlier_answers() {
        auto delivered = std::make_shared<bool>(false);
        manager_->get_status_async(
            probe_guard_.token(),
            [delivered](const WifiBackend::ConnectionStatus&) { *delivered = true; });
        REQUIRE(wait_until([&]() { return *delivered; }));
    }

    bool no_read_on_this_thread() {
        const auto callers = wifi->status_callers();
        REQUIRE_FALSE(callers.empty());
        for (const auto& id : callers) {
            if (id == std::this_thread::get_id()) {
                return false;
            }
        }
        return true;
    }

    bool shows_connection() {
        return lv_subject_get_int(&Access::wifi_connected(*overlay_)) == 1 &&
               Access::ssid(*overlay_) == kSsid && Access::ip(*overlay_) == kIp &&
               Access::mac(*overlay_) == kMockMac;
    }

    /// A network the mock stocks, so its join stays in flight for the mock's
    /// 2-3s connect delay instead of being refused on the spot.
    std::string stocked_ssid() {
        std::vector<WiFiNetwork> networks;
        REQUIRE(wifi->get_scan_results(networks).success());
        REQUIRE_FALSE(networks.empty());
        return std::max_element(networks.begin(), networks.end(),
                                [](const auto& a, const auto& b) {
                                    return a.signal_strength < b.signal_strength;
                                })
            ->ssid;
    }

    lv_obj_t* make_password_modal() {
        lv_obj_t* modal = lv_obj_create(lv_screen_active());
        REQUIRE(modal != nullptr);
        lv_obj_t* input = lv_textarea_create(modal);
        lv_obj_set_name(input, "password_input");
        lv_textarea_set_text(input, "some-password");
        lv_obj_t* status = lv_label_create(modal);
        lv_obj_set_name(status, "modal_status");
        return modal;
    }

    helix::WiFiManager& manager() {
        return *manager_;
    }

  private:
    std::shared_ptr<helix::WiFiManager> manager_;
    std::unique_ptr<NetworkSettingsOverlay> overlay_;
    helix::AsyncLifetimeGuard probe_guard_;
};

} // namespace

TEST_CASE_METHOD(OverlayStatusFixture,
                 "network settings: the list marks the connected row from an async read",
                 "[network_settings][wifi_status_async]") {
    Access::scan_completed(overlay(),
                           {WiFiNetwork("Other", 90, true), WiFiNetwork(kSsid, 70, true)});

    auto connected_rows = [&]() {
        lv_obj_t* list = Access::networks_list(overlay());
        int n = 0;
        for (uint32_t i = 0; list && i < lv_obj_get_child_count(list); ++i) {
            if (lv_obj_has_state(lv_obj_get_child(list, i), LV_STATE_CHECKED)) {
                n++;
            }
        }
        return n;
    };
    REQUIRE(wait_until([&]() { return connected_rows() == 1; }));
    CHECK(no_read_on_this_thread());
}

TEST_CASE_METHOD(OverlayStatusFixture,
                 "network settings: Forget asks the backend off the UI thread",
                 "[network_settings][wifi_status_async]") {
    Access::forget_clicked(overlay());
    REQUIRE(wait_until([&]() { return Access::pending_forget_ssid(overlay()) == kSsid; }));
    CHECK(no_read_on_this_thread());
}

TEST_CASE_METHOD(OverlayStatusFixture,
                 "network settings: a status answer landing after a join starts is dropped",
                 "[network_settings][wifi_status_async]") {
    // The display shows no connection; a read then takes "connected to
    // HomeNet" and parks.
    REQUIRE(lv_subject_get_int(&Access::wifi_connected(overlay())) == 0);
    wifi->hold_next_status();
    Access::update_wifi_status(overlay());
    REQUIRE(wait_until([&]() { return !wifi->status_callers().empty(); }));

    Access::password_modal(overlay()) = make_password_modal();
    Access::set_current_ssid(overlay(), stocked_ssid());
    Access::password_connect_clicked(overlay());

    wifi->release_held_status();
    await_earlier_answers();
    CHECK(lv_subject_get_int(&Access::wifi_connected(overlay())) == 0);
    CHECK(Access::ssid(overlay()).empty());
}

TEST_CASE_METHOD(OverlayStatusFixture, "network settings: a failed join reads the status again",
                 "[network_settings][wifi_status_async]") {
    // The join's start drops any answer in flight, so the failure has to ask
    // again or the header keeps whatever it showed before.
    REQUIRE(lv_subject_get_int(&Access::wifi_connected(overlay())) == 0);
    Access::password_modal(overlay()) = make_password_modal();
    Access::set_current_ssid(overlay(), "NoSuchNetwork"); // the mock refuses it at once
    Access::password_connect_clicked(overlay());

    REQUIRE(wait_until([&]() { return shows_connection(); }));
    CHECK(no_read_on_this_thread());
}

TEST_CASE_METHOD(OverlayStatusFixture,
                 "network settings: Forget behind a stalled lane says WiFi isn't responding",
                 "[network_settings][wifi_status_async][wifi_control_lane]") {
    // A CONNECTED event leaves the cache connected with no network name, and a
    // stalled lane answers polls from that cache.
    helix::WiFiManagerTestAccess::set_breaker_config(manager(), {50, 3, 400, 2000});
    helix::WiFiManagerTestAccess::fire_connected(manager());
    wifi->hold_next_status();
    helix::AsyncLifetimeGuard parked;
    manager().get_status_async(parked.token(), [](const WifiBackend::ConnectionStatus&) {});
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    auto toasts = std::make_shared<std::vector<std::string>>();
    helix::ui::set_test_notification_event_hook(
        [toasts](const helix::ui::NotificationEvent& e) { toasts->push_back(e.message); });
    Access::forget_clicked(overlay());
    const bool toasted = wait_until([&]() { return !toasts->empty(); }, 2000);
    helix::ui::set_test_notification_event_hook(nullptr);

    REQUIRE(toasted);
    CHECK(toasts->front() == "WiFi isn't responding");
    CHECK(Access::pending_forget_ssid(overlay()).empty());
}

// The overlay must leave no modal DELETE hook behind when it dies
//
// The destructor closes an open modal with an exit animation, so the modal tree
// outlives the overlay and must not keep a hook into it (#1298, #1341).
//
// Tested by reading LVGL's event list rather than triggering the crash, so it
// fails in a plain build.

namespace {

class NetworkOverlayTeardownFixture : public LVGLTestFixture {
  protected:
    /// A locally owned overlay, not get_network_settings_overlay(): the
    /// production instance is destroyed by StaticPanelRegistry::destroy_all(),
    /// and running that destructor while the widget tree still stands is the
    /// whole point of these tests.
    std::unique_ptr<NetworkSettingsOverlay> make_overlay() {
        return std::make_unique<NetworkSettingsOverlay>();
    }

    /// A stand-in for a modal: a real screen child. Assigning it to one of the
    /// overlay's handles arms the watch, exactly as show_password_modal() and
    /// friends do.
    lv_obj_t* watched_modal() {
        lv_obj_t* modal = lv_obj_create(test_screen());
        REQUIRE(modal != nullptr);
        return modal;
    }
};

} // namespace

TEST_CASE_METHOD(NetworkOverlayTeardownFixture,
                 "NetworkSettingsOverlay uninstalls every modal delete hook when destroyed",
                 "[network_settings][teardown][uaf]") {
    auto overlay = make_overlay();

    lv_obj_t* password = watched_modal();
    lv_obj_t* test_modal = watched_modal();
    lv_obj_t* step = watched_modal();
    Access::password_modal(*overlay) = password;
    Access::test_modal(*overlay) = test_modal;
    Access::step_widget(*overlay) = step;
    // Each hook carries the address of its handle, which lives inside the overlay.
    const void* dead_password = &Access::password_modal(*overlay);
    const void* dead_test = &Access::test_modal(*overlay);
    const void* dead_step = &Access::step_widget(*overlay);
    REQUIRE(event_hook_installed(password, dead_password));
    REQUIRE(event_hook_installed(test_modal, dead_test));
    REQUIRE(event_hook_installed(step, dead_step));

    // The modal system kills one while the overlay is still alive; its hook clears
    // that slot and the destructor must walk past it (#1341).
    lv_obj_delete(password);
    REQUIRE(Access::password_modal(*overlay) == nullptr);

    overlay.reset();
    CHECK_FALSE(event_hook_installed(test_modal, dead_test));
    CHECK_FALSE(event_hook_installed(step, dead_step));

    // These outlive the overlay, as they do when an exit animation ends after
    // destroy_all(); a hook still installed would write into freed memory.
    lv_obj_delete(test_modal);
    lv_obj_delete(step);
    process_lvgl(50);
}

// An open overlay refreshes its transport rows when the backend flips state
//        underneath it, with no action callback of its own (#1398).

namespace {

class TransportRefreshFixture : public LVGLUITestFixture {
  protected:
    ScopedRuntimeConfig scoped_config;

    /// A locally owned manager in test mode (idle mock backend, no wpa_supplicant probing).
    std::shared_ptr<helix::WiFiManager> make_manager() {
        get_runtime_config()->test_mode = true;
        get_runtime_config()->use_real_wifi = false;
        auto wm = std::make_shared<helix::WiFiManager>(/*silent=*/true);
        wm->init_self_reference(wm);
        return wm;
    }

    /// An overlay created over our own manager, so no other wifi test's state leaks in.
    std::unique_ptr<NetworkSettingsOverlay> make_overlay(std::shared_ptr<helix::WiFiManager> wm,
                                                         bool create = true) {
        auto overlay = std::make_unique<NetworkSettingsOverlay>();
        overlay->init_subjects();
        overlay->register_callbacks();
        // Set before create(), which would otherwise grab the process-global singleton.
        Access::wifi_manager(*overlay) = wm;
        if (create) {
            REQUIRE(overlay->create(test_screen()) != nullptr);
        }
        return overlay;
    }
};

} // namespace

TEST_CASE_METHOD(TransportRefreshFixture,
                 "NetworkSettingsOverlay refreshes transport rows on a backend state change",
                 "[network_settings][1398][observers]") {
    auto wm = make_manager();
    auto overlay = make_overlay(wm);

    // on_activate() is where the transport refresh subscribes.
    overlay->on_activate();
    REQUIRE(lv_subject_get_int(&Access::wifi_connected(*overlay)) == 0);
    lv_obj_t* ipv4_row = lv_obj_find_by_name(test_screen(), "wifi_ipv4_row");
    REQUIRE(ipv4_row != nullptr);
    CHECK(lv_obj_is_hidden(ipv4_row));
    // The IPv4 row reads the setting on open, and again on each transport change.
    const auto ipv4_row_reads = [this](const helix::net::Ipv4Config& config) {
        return wait_until([&] {
            helix::ui::UpdateQueue::instance().drain();
            return lv_subject_get_string(lv_xml_get_subject(nullptr, "wifi_ipv4_summary")) ==
                   helix::settings::ipv4_row_summary(config);
        });
    };
    CHECK(ipv4_row_reads(helix::net::Ipv4Config{}));
    helix::net::Ipv4Config fixed;
    fixed.dhcp = false;
    fixed.address = "192.168.1.50";
    fixed.prefix = 24;
    fixed.gateway = "192.168.1.1";
    REQUIRE(helix::net::mock_ipv4_store(helix::net::Ipv4Link::Wifi).apply(fixed).ok());

    // A backend-initiated flip: no overlay action callback runs, only the
    // state observer -> refresh_transport_status() -> update_wifi_status().
    helix::WiFiManagerTestAccess::fire_connected(*wm, "");
    helix::ui::UpdateQueue::instance().drain();

    // Converge, not one drain: the ethernet half resolves on an HttpExecutor worker.
    REQUIRE(wait_until([&] {
        helix::ui::UpdateQueue::instance().drain();
        return lv_subject_get_int(&Access::wifi_connected(*overlay)) == 1;
    }));
    CHECK(ipv4_row_reads(fixed));
    helix::net::mock_ipv4_store(helix::net::Ipv4Link::Wifi).apply(helix::net::Ipv4Config{});

    CHECK_FALSE(lv_obj_is_hidden(ipv4_row));

    // On DHCP the form opens with the address the printer has now.
    helix::settings::open_ipv4_settings(test_screen(), helix::net::Ipv4Link::Wifi, "192.168.1.77");
    CHECK(wait_until([&] {
        helix::ui::UpdateQueue::instance().drain();
        return std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "ipv4_address"))) ==
               "192.168.1.77";
    }));
    NavigationManager::instance().go_back();
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(TransportRefreshFixture,
                 "NetworkSettingsOverlay follows an Ethernet cable change while open",
                 "[network_settings][1976][observers]") {
    auto wm = make_manager();
    auto overlay = make_overlay(wm, /*create=*/false);
    auto eth = std::make_shared<EthernetBackendMock>();
    Access::ethernet_manager(*overlay) = std::make_unique<EthernetManager>(eth);
    // Releases the held probe however the case ends: a held worker would starve the fast lane.
    std::shared_ptr<void> release_held(nullptr, [eth](void*) { eth->release_held_info(); });
    const auto probes_idle = [&] {
        helix::ui::UpdateQueue::instance().drain();
        return Access::eth_refresh_idle(*overlay);
    };
    eth->hold_next_info();
    REQUIRE(overlay->create(test_screen()) != nullptr);
    overlay->on_activate();

    // on_activate() waits behind the probe create() left out: two probes out
    // together can answer in either order, and a stale "connected" landing
    // last would hide the pulled cable below.
    CHECK_FALSE(wait_until(probes_idle, 200));

    // Closed while that probe is out, its answer is dropped, so reopening
    // must not wait for it.
    overlay->on_deactivate(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain();
    overlay->on_activate();
    REQUIRE(wait_until([&] {
        return probes_idle() && lv_subject_get_int(&Access::eth_connected(*overlay)) == 1;
    }));
    eth->release_held_info();

    // The cable comes out; only the manager's link watch sees it.
    eth->set_connected_state(false);
    Access::ethernet_manager(*overlay)->check_link();
    REQUIRE(wait_until([&] {
        helix::ui::UpdateQueue::instance().drain();
        return lv_subject_get_int(&Access::eth_connected(*overlay)) == 0;
    }));
}
