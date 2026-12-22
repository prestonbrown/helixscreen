// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_network_settings_transport_refresh.cpp
 * @brief An open overlay refreshes its transport rows when the backend flips state
 *        underneath it, with no action callback of its own (#1398).
 */

#include "ui_nav_manager.h"
#include "ui_overlay_ipv4_settings.h"
#include "ui_overlay_network_settings.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/network_settings_overlay_test_access.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/wifi_manager_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "ethernet_backend_mock.h"
#include "ipv4_config_system.h"
#include "wifi_backend_mock.h"
#include "wifi_manager.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using Access = NetworkSettingsOverlayTestAccess;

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
                 "NetworkSettingsOverlay clears its network list without running queued work",
                 "[network_settings][drain_reentrancy]") {
    auto wm = make_manager();
    auto overlay = make_overlay(wm);

    bool ran = false;
    helix::ui::UpdateQueue::instance().queue("test::drain_canary", [&ran]() { ran = true; });
    Access::clear_network_list(*overlay);
    CHECK_FALSE(ran);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(ran);
}

TEST_CASE_METHOD(TransportRefreshFixture,
                 "NetworkSettingsOverlay keeps one state observer across screensaver wakes",
                 "[network_settings][observers][suspend]") {
    auto wm = make_manager();
    auto overlay = make_overlay(wm);
    overlay->on_activate();
    const size_t registered = helix::WiFiManagerTestAccess::state_observer_count(*wm);
    REQUIRE(registered > 0);

    // A wake keeps the observers the opening registered; adding more would run
    // every refresh once per screensaver cycle.
    for (int i = 0; i < 2; ++i) {
        overlay->on_deactivate(DeactivateReason::Suspended);
        overlay->on_activate();
    }
    CHECK(helix::WiFiManagerTestAccess::state_observer_count(*wm) == registered);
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
