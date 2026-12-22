// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_network_settings_wlan_toggle.cpp
 * @brief The WiFi switch shows the tapped state at once and takes no further tap
 *        until the radio has answered.
 */

#include "ui_overlay_network_settings.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/network_settings_overlay_test_access.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/wifi_manager_test_access.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "lvgl/src/misc/lv_event_private.h"
#include "wifi_backend_mock.h"
#include "wifi_manager.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "../catch_amalgamated.hpp"

using Access = NetworkSettingsOverlayTestAccess;

namespace {

/// Radio calls park once armed, until the test releases them.
class GatedRadioBackend : public WifiBackendMock {
  public:
    WiFiError set_radio_enabled(bool on) override {
        if (armed_.load()) {
            entered_.store(true);
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return released_; });
            if (fail_) {
                return WiFiError(WiFiResult::RF_KILL_BLOCKED, "gated failure",
                                 "Could not turn WiFi radio on");
            }
        }
        return WifiBackendMock::set_radio_enabled(on);
    }

    void arm(bool fail) {
        fail_ = fail;
        armed_.store(true);
    }
    bool entered() const {
        return entered_.load();
    }
    void release() {
        std::lock_guard<std::mutex> lock(mutex_);
        released_ = true;
        cv_.notify_all();
    }

  private:
    std::atomic<bool> armed_{false};
    std::atomic<bool> entered_{false};
    std::mutex mutex_;
    std::condition_variable cv_;
    bool released_ = false;
    bool fail_ = false;
};

bool drain_until(const std::function<bool()>& pred, int timeout_ms = 5000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        helix::ui::UpdateQueue::instance().drain();
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    helix::ui::UpdateQueue::instance().drain();
    return pred();
}

class WlanToggleFixture : public LVGLUITestFixture {
  protected:
    ScopedRuntimeConfig scoped_config;
    GatedRadioBackend* backend = nullptr;
    std::shared_ptr<helix::WiFiManager> wm;

    /// Opens the overlay over a radio that is off.
    lv_obj_t* open_overlay(NetworkSettingsOverlay& overlay) {
        helix::http::HttpExecutor::fast().start();
        get_runtime_config()->test_mode = true;
        get_runtime_config()->use_real_wifi = false;
        auto owned = std::make_unique<GatedRadioBackend>();
        backend = owned.get();
        wm = std::make_shared<helix::WiFiManager>(std::move(owned));
        wm->init_self_reference(wm);
        helix::ui::UpdateQueue::instance().drain();
        backend->set_radio_enabled(false);

        overlay.init_subjects();
        overlay.register_callbacks();
        Access::wifi_manager(overlay) = wm;
        lv_obj_t* root = overlay.create(test_screen());
        REQUIRE(root != nullptr);
        overlay.on_activate();
        helix::ui::UpdateQueue::instance().drain();
        return root;
    }

    /// What a tap does to a switch: flip CHECKED, then hand the change to this
    /// overlay's handler (the XML callback resolves the app's global overlay).
    static void tap(NetworkSettingsOverlay& overlay, lv_obj_t* sw) {
        if (lv_obj_has_state(sw, LV_STATE_CHECKED)) {
            lv_obj_remove_state(sw, LV_STATE_CHECKED);
        } else {
            lv_obj_add_state(sw, LV_STATE_CHECKED);
        }
        lv_event_t e{};
        e.code = LV_EVENT_VALUE_CHANGED;
        e.original_target = sw;
        e.current_target = sw;
        Access::wlan_toggle_changed(overlay, &e);
    }

    /// The parked radio call has not returned yet.
    bool backend_answered() const {
        return wm->is_enabled();
    }

    /// Open and return the switch.
    lv_obj_t* open_switch(NetworkSettingsOverlay& overlay) {
        lv_obj_t* sw = lv_obj_find_by_name(open_overlay(overlay), "wlan_toggle");
        REQUIRE(sw != nullptr);
        return sw;
    }

    /// Tap the switch with radio calls parked, and wait for the call to reach the backend.
    void tap_gated(NetworkSettingsOverlay& overlay, lv_obj_t* sw, bool fail = false) {
        backend->arm(fail);
        tap(overlay, sw);
        REQUIRE(drain_until([this] { return backend->entered(); }));
    }

    static void close(NetworkSettingsOverlay& overlay) {
        overlay.cleanup();
        helix::ui::UpdateQueue::instance().drain();
    }

    static bool locked(lv_obj_t* sw) {
        return lv_obj_has_state(sw, LV_STATE_DISABLED);
    }
};

} // namespace

TEST_CASE_METHOD(WlanToggleFixture,
                 "The WiFi switch holds the tapped state, locked, until the radio answers",
                 "[network_settings][wlan_toggle]") {
    struct Row {
        const char* name;
        bool fail;
    };
    for (const Row& row : {Row{"the radio accepts", false}, Row{"the radio refuses", true}}) {
        INFO(row.name);
        NetworkSettingsOverlay overlay;
        lv_obj_t* sw = open_switch(overlay);
        REQUIRE_FALSE(lv_obj_has_state(sw, LV_STATE_CHECKED));
        REQUIRE_FALSE(locked(sw));

        tap_gated(overlay, sw, row.fail);
        CHECK(lv_obj_has_state(sw, LV_STATE_CHECKED));
        CHECK(locked(sw));

        backend->release();
        REQUIRE(drain_until([sw] { return !locked(sw); }));
        CHECK(lv_obj_has_state(sw, LV_STATE_CHECKED) == !row.fail);
        close(overlay);
    }
}

TEST_CASE_METHOD(WlanToggleFixture,
                 "Closing Network Settings mid-change still unlocks the switch for the next visit",
                 "[network_settings][wlan_toggle]") {
    NetworkSettingsOverlay overlay;
    lv_obj_t* sw = open_switch(overlay);

    tap_gated(overlay, sw);
    REQUIRE(locked(sw));

    overlay.on_deactivate(DeactivateReason::NavigateAway);
    backend->release();
    REQUIRE(drain_until([sw] { return !locked(sw); }));

    overlay.on_activate();
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(locked(sw));
    CHECK(lv_obj_has_state(sw, LV_STATE_CHECKED));
    CHECK(wm->is_enabled());
    close(overlay);
}

TEST_CASE_METHOD(WlanToggleFixture, "The backstop unlocks a switch whose radio never answers",
                 "[network_settings][wlan_toggle]") {
    NetworkSettingsOverlay overlay;
    lv_obj_t* sw = open_switch(overlay);

    // Push the manager's own deadline for the radio call past the backstop's,
    // so only the backstop can answer.
    WiFiManagerTestAccess::set_user_op_timeouts(*wm, 45000, 600000, 900000);
    tap_gated(overlay, sw);
    REQUIRE(locked(sw));

    REQUIRE_FALSE(backend_answered());
    lv_tick_inc(46000);
    lv_timer_handler();
    REQUIRE_FALSE(backend_answered());
    CHECK_FALSE(locked(sw));
    // Reconciled against the radio, which is still off while its call is parked.
    CHECK_FALSE(lv_obj_has_state(sw, LV_STATE_CHECKED));

    backend->release();
    REQUIRE(drain_until([sw] { return lv_obj_has_state(sw, LV_STATE_CHECKED); }));
    close(overlay);
}

TEST_CASE_METHOD(WlanToggleFixture, "Without WiFi hardware the switch opens locked",
                 "[network_settings][wlan_toggle]") {
    get_runtime_config()->test_mode = true;
    get_runtime_config()->use_real_wifi = false;
    NetworkSettingsOverlay overlay;
    Access::wifi_manager(overlay) = std::make_shared<helix::WiFiManager>(nullptr, /*silent=*/true);
    overlay.init_subjects();
    overlay.register_callbacks();
    lv_obj_t* root = overlay.create(test_screen());
    REQUIRE(root != nullptr);
    lv_obj_t* sw = lv_obj_find_by_name(root, "wlan_toggle");
    REQUIRE(sw != nullptr);

    CHECK(lv_subject_get_int(&Access::wifi_hardware_available(overlay)) == 0);
    CHECK(locked(sw));
    close(overlay);
}

TEST_CASE_METHOD(WlanToggleFixture, "Cleanup unlocks an in-flight switch and ignores its answer",
                 "[network_settings][wlan_toggle]") {
    NetworkSettingsOverlay overlay;
    lv_obj_t* sw = open_switch(overlay);
    // A failed enable would revert wifi_enabled to 0 if its answer were folded in.
    tap_gated(overlay, sw, /*fail=*/true);
    REQUIRE(lv_subject_get_int(&Access::wifi_enabled(overlay)) == 1);
    REQUIRE(lv_subject_get_int(&Access::wifi_toggle_locked(overlay)) == 1);

    overlay.cleanup();
    CHECK(lv_subject_get_int(&Access::wifi_toggle_locked(overlay)) == 0);
    backend->release();
    // The worker finishes the radio call; give its delivery every chance to land.
    for (int i = 0; i < 50; ++i) {
        helix::ui::UpdateQueue::instance().drain();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(lv_subject_get_int(&Access::wifi_enabled(overlay)) == 1);
}

TEST_CASE_METHOD(WlanToggleFixture, "Turning WiFi off empties the network list and its count",
                 "[network_settings][wlan_toggle]") {
    NetworkSettingsOverlay overlay;
    lv_obj_t* root = open_overlay(overlay);
    lv_obj_t* count = lv_obj_find_by_name(root, "network_count_label");
    REQUIRE(count != nullptr);
    auto count_text = [count]() { return std::string(lv_label_get_text(count)); };
    lv_obj_t* list = lv_obj_find_by_name(root, "networks_list");
    REQUIRE(list != nullptr);
    auto rows = [list]() {
        int n = 0;
        for (uint32_t i = 0; i < lv_obj_get_child_count(list); ++i) {
            const char* name = lv_obj_get_name(lv_obj_get_child(list, static_cast<int32_t>(i)));
            if (name && std::string(name).rfind("network_item_", 0) == 0)
                ++n;
        }
        return n;
    };

    REQUIRE(backend->set_radio_enabled(true).success());
    REQUIRE(wm->is_enabled());
    std::vector<WiFiNetwork> three(3);
    three[0].ssid = "One";
    three[1].ssid = "Two";
    three[2].ssid = "Three";
    Access::scan_completed(overlay, three);
    REQUIRE(drain_until([&] { return count_text() == "(3)"; }));
    REQUIRE(rows() == 3);

    REQUIRE(backend->set_radio_enabled(false).success());
    Access::finish_wlan_toggle(overlay, /*requested=*/false, /*success=*/true, /*actual=*/false);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(count_text() == "(0)");
    CHECK(rows() == 0);

    // A scan that was in flight when the radio went off lists nothing.
    Access::scan_completed(overlay, three);
    CHECK_FALSE(drain_until([&] { return count_text() != "(0)"; }, 50));
    CHECK(rows() == 0);
    close(overlay);
}
