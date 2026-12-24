// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"
#include "ui_wizard_wifi.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/overlay_nav_scope.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/wifi_manager_test_access.h"
#include "../test_helpers/wizard_wifi_test_access.h"
#include "../ui_test_utils.h"
#include "async_lifetime_guard.h"
#include "config.h"
#include "core/http_executor.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "runtime_config.h"
#include "wifi_backend_mock.h"
#include "wifi_manager.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using Access = WizardWifiStepTestAccess;

namespace {

constexpr const char* kSsid = "HomeNet";

constexpr const char* kIp = "192.168.1.77";

constexpr const char* kMockMac = "MAC: de:ad:be:ef:ca:fe"; // WifiBackendMock::get_status

bool names(const std::string& text, const std::string& ssid) {
    return text.find(ssid) != std::string::npos;
}

class WizardWifiStatusFixture : public LVGLUITestFixture {
  protected:
    ScopedRuntimeConfig scoped_config;
    WifiBackendMock* wifi = nullptr;

    WizardWifiStatusFixture() {
        get_runtime_config()->test_mode = true;
        get_runtime_config()->use_real_wifi = false;
        helix::http::HttpExecutor::fast().start();

        step_.init_subjects();
        step_.register_callbacks();
        REQUIRE(step_.create(test_screen()) != nullptr);

        auto backend = std::make_unique<WifiBackendMock>();
        REQUIRE(backend->start().success());
        wifi = backend.get();
        manager_ = std::make_shared<helix::WiFiManager>(std::move(backend), /*silent=*/true);
        manager_->init_self_reference(manager_);
        Access::wifi_manager(step_) = manager_;

        wifi->set_connected_state(true, kSsid, kIp, 70);
        wifi->clear_status_callers();
    }

    ~WizardWifiStatusFixture() override {
        wifi->release_held_status();
    }

    WizardWifiStep& step() {
        return step_;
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

    /// Answers are delivered in the order they were read, so once a probe
    /// issued now is answered, every earlier answer has been applied.
    void await_earlier_answers() {
        auto delivered = std::make_shared<bool>(false);
        manager_->get_status_async(
            probe_guard_.token(),
            [delivered](const WifiBackend::ConnectionStatus&) { *delivered = true; });
        REQUIRE(wait_until([&]() { return *delivered; }));
    }

    /// Stands in for the XML dialog: the input the connect handler reads.
    lv_obj_t* make_modal() {
        lv_obj_t* modal = lv_obj_create(test_screen());
        REQUIRE(modal != nullptr);
        lv_obj_t* input = lv_textarea_create(modal);
        lv_obj_set_name(input, "password_input");
        lv_textarea_set_text(input, "some-password");
        return modal;
    }

    /// A network the mock stocks, so its join stays in flight for the mock's
    /// 2-3s connect delay instead of being refused on the spot.
    std::string stocked_ssid() {
        std::vector<WiFiNetwork> networks;
        REQUIRE(wifi->get_scan_results(networks).success());
        REQUIRE_FALSE(networks.empty());
        const auto strongest =
            std::max_element(networks.begin(), networks.end(), [](const auto& a, const auto& b) {
                return a.signal_strength < b.signal_strength;
            });
        return strongest->ssid;
    }

    bool shows_connection(const char* ip) {
        return names(Access::status(step_), kSsid) && Access::ip(step_) == ip &&
               Access::mac(step_) == kMockMac;
    }

  private:
    WizardWifiStep step_;
    std::shared_ptr<helix::WiFiManager> manager_;
    helix::AsyncLifetimeGuard probe_guard_;
};

/// A step with its subjects live, which show_password_modal() writes the SSID
/// into before building the dialog.
class WizardWifiModalFixture : public LVGLUITestFixture {
  protected:
    WizardWifiStep& step() {
        if (!started_) {
            step_.init_subjects();
            started_ = true;
        }
        return step_;
    }

  private:
    WizardWifiStep step_;
    bool started_ = false;
};

/// An SSID no mock backend stocks, so connect_network() refuses it at once
/// and the step's deferred failure body is queued as soon as the manager's
/// control lane answers: an in-flight join with no backend thread and no wait.
constexpr const char* kUnknownSsid = "NoSuchNetwork";

class WizardWifiTeardownFixture : public LVGLUITestFixture {
  protected:
    ScopedRuntimeConfig scoped_config;

    /// A step with its screen up and a mock-backed manager, the state a user
    /// tapping Connect is in.
    WizardWifiStep& live_step() {
        if (!started_) {
            step_.init_subjects();
            step_.register_callbacks();
            REQUIRE(step_.create(test_screen()) != nullptr);

            get_runtime_config()->test_mode = true;
            get_runtime_config()->use_real_wifi = false;
            auto backend = std::make_unique<WifiBackendMock>();
            REQUIRE(backend->start().success());
            manager_ = std::make_shared<helix::WiFiManager>(std::move(backend), /*silent=*/true);
            manager_->init_self_reference(manager_);
            Access::wifi_manager(step_) = manager_;

            Access::set_current_ssid(step_, kUnknownSsid);
            Access::password_modal(step_) = make_modal();
            started_ = true;
        }
        return step_;
    }

    /// Stands in for the XML dialog: the input the connect handler reads.
    lv_obj_t* make_modal() {
        lv_obj_t* modal = lv_obj_create(test_screen());
        REQUIRE(modal != nullptr);
        lv_obj_t* input = lv_textarea_create(modal);
        lv_obj_set_name(input, "password_input");
        lv_textarea_set_text(input, "some-password"); // the handler refuses an empty one
        return modal;
    }

    /// 1 from the moment Connect is clicked until the deferred result clears
    /// it, so it reads "the body has not run yet" and nothing else writes it.
    static int connecting(WizardWifiStep& step) {
        return lv_subject_get_int(&Access::wifi_connecting(step));
    }

    /// Lets the join answer and every body it queues run.
    void settle() {
        REQUIRE(helix::WiFiManagerTestAccess::settle(*manager_));
    }

  private:
    WizardWifiStep step_;
    std::shared_ptr<helix::WiFiManager> manager_;
    bool started_ = false;
};

class WizardWifiToggleFixture : public LVGLUITestFixture {
  protected:
    ScopedRuntimeConfig scoped_config;

    /// A step holding a mock-backed manager. init_wifi_manager() would take the
    /// process-wide one and build an EthernetManager with it; the toggle path
    /// needs neither, and no screen — it reads its state off the switch it is
    /// handed.
    WizardWifiStep& step_with_manager() {
        if (!started_) {
            step_.init_subjects();
            get_runtime_config()->test_mode = true;
            get_runtime_config()->use_real_wifi = false;
            auto backend = std::make_unique<WifiBackendMock>();
            REQUIRE(backend->start().success());
            manager_ = std::make_shared<helix::WiFiManager>(std::move(backend), /*silent=*/true);
            manager_->init_self_reference(manager_);
            Access::wifi_manager(step_) = manager_;
            // The mock fires READY from the constructor, which queues the
            // stored-radio-state reassert. Run it now so it cannot land in the
            // middle of an assertion below.
            helix::ui::UpdateQueue::instance().drain();
            started_ = true;
        }
        return step_;
    }

    lv_obj_t* switch_widget() {
        lv_obj_t* toggle = lv_obj_create(test_screen());
        REQUIRE(toggle != nullptr);
        return toggle;
    }

    /// Spins the queue on this thread until the stored expectation reads
    /// `want`; the radio answers from an HttpExecutor lane, so there is no
    /// handle to join.
    static bool wait_for_expectation(Config* config, bool want, int timeout_ms = 5000) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            helix::ui::UpdateQueue::instance().drain();
            if (config->is_wifi_expected() == want) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        helix::ui::UpdateQueue::instance().drain();
        return config->is_wifi_expected() == want;
    }

  private:
    WizardWifiStep step_;
    std::shared_ptr<helix::WiFiManager> manager_;
    bool started_ = false;
};

} // namespace

// The wizard's WiFi step reads the connection through
// WiFiManager::get_status_async(): on wpa_supplicant a status read is a
// control-socket round trip that can wait 10s, so no path may make one on the
// UI thread.

TEST_CASE_METHOD(WizardWifiStatusFixture,
                 "wizard wifi: page, network list and join read the connection off the UI thread",
                 "[wizard_wifi][wifi_status_async]") {
    Access::apply_backend_state(step());
    REQUIRE(wait_until([&]() { return shows_connection(kIp); }));
    CHECK(no_read_on_this_thread());

    // Each later read is told apart by the address it brings.
    wifi->clear_status_callers();
    wifi->set_connected_state(true, kSsid, "192.168.1.78", 70);
    Access::refresh_list(step(),
                         {WiFiNetwork("Other", 90, true, "WPA3"), WiFiNetwork(kSsid, 70, true)});
    lv_obj_t* list = Access::network_list(step());
    auto connected_rows = [&]() {
        int n = 0;
        for (uint32_t i = 0; i < lv_obj_get_child_count(list); ++i) {
            n += lv_obj_has_state(lv_obj_get_child(list, i), LV_STATE_CHECKED) ? 1 : 0;
        }
        return n;
    };
    REQUIRE(
        wait_until([&]() { return connected_rows() == 1 && shows_connection("192.168.1.78"); }));
    CHECK(no_read_on_this_thread());

    // Each row shows its own security type and signal icon.
    lv_obj_t* other = nullptr;
    for (uint32_t i = 0; i < lv_obj_get_child_count(list) && !other; ++i) {
        lv_obj_t* ssid = lv_obj_find_by_name(lv_obj_get_child(list, i), "ssid_label");
        if (ssid && std::string(lv_label_get_text(ssid)) == "Other") {
            other = lv_obj_get_child(list, i);
        }
    }
    REQUIRE(other != nullptr);
    CHECK(std::string(lv_label_get_text(lv_obj_find_by_name(other, "security_label"))) == "WPA3");
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(other, "sig_4_lock")));
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(other, "sig_4")));

    wifi->clear_status_callers();
    wifi->set_connected_state(true, kSsid, "192.168.1.79", 70);
    Access::set_current_ssid(step(), kSsid);
    Access::announce_connected(step());
    REQUIRE(wait_until([&]() { return shows_connection("192.168.1.79"); }));
    CHECK(no_read_on_this_thread());
}

TEST_CASE_METHOD(WizardWifiStatusFixture,
                 "wizard wifi: a status answer landing after a join starts keeps the join's status",
                 "[wizard_wifi][wifi_status_async]") {
    // The apply's read takes "connected to HomeNet", then parks.
    wifi->hold_next_status();
    Access::apply_backend_state(step());
    REQUIRE(wait_until([&]() { return !wifi->status_callers().empty(); }));

    const std::string joining = stocked_ssid();
    REQUIRE(joining != kSsid);
    Access::set_current_ssid(step(), joining);
    Access::password_modal(step()) = make_modal();
    Access::password_connect_clicked(step());
    const std::string connecting = Access::status(step());
    REQUIRE(names(connecting, joining));

    wifi->release_held_status();
    await_earlier_answers();
    CHECK(Access::status(step()) == connecting);
}

TEST_CASE_METHOD(WizardWifiStatusFixture,
                 "wizard wifi: clearing the network list runs no queued callback",
                 "[wizard_wifi][drain_reentrancy]") {
    REQUIRE(Access::network_list(step()) != nullptr);
    bool ran = false;
    helix::ui::UpdateQueue::instance().queue("test::drain_canary", [&ran]() { ran = true; });
    Access::clear_list(step());
    CHECK_FALSE(ran);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(ran);
}

TEST_CASE_METHOD(WizardWifiStatusFixture,
                 "wizard wifi: Add Hidden Network joins a typed SSID as hidden",
                 "[wizard_wifi][hidden]") {
    helix::test::OverlayNavScope nav(test_screen());
    Access::add_hidden_clicked(step());
    process_lvgl(400);
    lv_obj_t* modal =
        helix::lazy_global<helix::ui::HiddenNetworkOverlay>("HiddenNetworkOverlay").get_root();
    REQUIRE(modal != nullptr);
    lv_obj_t* ssid_input = lv_obj_find_by_name(modal, "ssid_input");
    lv_obj_t* security = lv_obj_find_by_name(modal, "security_dropdown");
    lv_obj_t* connect = lv_obj_find_by_name(modal, "btn_hidden_connect");
    REQUIRE((ssid_input && security && connect));
    // An open network the mock stocks, so the join succeeds after its connect delay,
    // which the sim speed shortens (the fixture restores the config).
    get_runtime_config()->sim_speedup = 100.0;
    const std::string joining = "Guest-Access";
    REQUIRE_FALSE(names(Access::status(step()), joining));
    lv_textarea_set_text(ssid_input, joining.c_str());
    lv_dropdown_set_selected(security, 0);

    lv_obj_send_event(connect, LV_EVENT_CLICKED, nullptr);

    // "Connected to <ssid>" names the SSID the Started report recorded.
    REQUIRE(
        wait_until([&]() { return Access::status(step()) == "Connected to " + joining; }, 10000));
    CHECK(wifi->last_connect_hidden());
    helix::lazy_global<helix::ui::HiddenNetworkOverlay>("HiddenNetworkOverlay")
        .destroy_overlay_ui();
}

// The wizard WiFi step's cached modal pointer must not outlive its modal.
//
// WizardWifiStep keeps the password modal that ComponentModal::show_owned() returns, and the
// deferred connect-result callback walks it with lv_obj_find_by_name(). Every
// modal carries an unconditional backdrop-tap and ESC handler that closes it
// through Modal::hide() without telling the caller, so a dismissal the step did
// not drive must still leave a null behind while the in-flight join is running
// (prestonbrown/helixscreen#1579).
//
// The lifetime token the callback already carries cannot cover this: it guards
// the step, which outlives every modal it opens.

TEST_CASE_METHOD(WizardWifiModalFixture,
                 "Closing the password modal clears the step's cached pointer",
                 "[wizard][wifi][modal_lifetime][1579]") {
    enum class Close { BackdropTap, Escape, Page };
    const Close close = GENERATE(Close::BackdropTap, Close::Escape, Close::Page);
    CAPTURE(static_cast<int>(close));
    WizardWifiStep& s = step();

    s.show_password_modal("TestNetwork");
    lv_obj_t* dialog = Access::password_modal(s);
    REQUIRE(dialog != nullptr);

    if (close == Close::Page) {
        s.hide_password_modal();
    } else {
        lv_obj_t* backdrop = ModalStack::instance().backdrop_for(dialog);
        REQUIRE(backdrop != nullptr);
        uint32_t key = LV_KEY_ESC;
        lv_obj_send_event(backdrop, close == Close::Escape ? LV_EVENT_KEY : LV_EVENT_CLICKED,
                          close == Close::Escape ? &key : nullptr);
    }
    process_lvgl(50);

    // The in-flight connect callback null-checks this before walking it.
    REQUIRE(Access::password_modal(s) == nullptr);
}

TEST_CASE_METHOD(WizardWifiModalFixture, "A dying modal clears only its own cached pointer",
                 "[wizard][wifi][modal_lifetime][1579]") {
    WizardWifiStep& s = step();

    lv_obj_t* live = lv_obj_create(lv_screen_active());
    lv_obj_t* stale = lv_obj_create(lv_screen_active());
    REQUIRE(live != nullptr);
    REQUIRE(stale != nullptr);
    // The step moved on to `live`; `stale` is a previous dialog on its way out.
    Access::password_modal(s) = stale;
    Access::password_modal(s) = live;
    lv_obj_delete(stale);
    process_lvgl(50);

    REQUIRE(Access::password_modal(s) == live);
}

TEST_CASE_METHOD(WizardWifiModalFixture,
                 "Connect with no password shows the error until the modal opens again",
                 "[wizard][wifi][modal_lifetime]") {
    WizardWifiStep& s = step();
    auto status_shown = [&]() {
        lv_obj_t* status = lv_obj_find_by_name(Access::password_modal(s), "modal_status");
        REQUIRE(status != nullptr);
        return lv_obj_is_hidden(status) ? std::string() : std::string(lv_label_get_text(status));
    };

    s.show_password_modal("TestNetwork");
    CHECK(status_shown().empty());
    Access::password_connect_clicked(s);
    CHECK(status_shown() == "Password cannot be empty");

    s.hide_password_modal();
    process_lvgl(50);
    s.show_password_modal("TestNetwork");
    CHECK(status_shown().empty());
    s.hide_password_modal();
    process_lvgl(50);
}

// cleanup() must expire the step's outstanding async work.
//
// Six async results in WizardWifiStep run on the main thread long after the
// click that started them, writing subjects and walking widgets. Nothing in
// those bodies re-checks that the step is still on screen; what makes them safe
// is that cleanup() invalidates the lifetime guard, so LifetimeToken::defer
// drops a body whose generation has moved on — at enqueue, and again at
// dispatch.
//
// That is a property every one of those bodies depends on and none of them
// states. This pins it at the connect result, which is the longest-lived of
// them: a join can be in flight for the whole time a user needs to leave the
// step.

TEST_CASE_METHOD(WizardWifiTeardownFixture, "cleanup() expires a connect result still in flight",
                 "[wizard][wifi][threading]") {
    WizardWifiStep& s = live_step();

    // A live step first: the same click, the same queued body, no teardown.
    // Without this half the assertion below would also hold against a join that
    // never answered or a body that was never queued.
    Access::password_connect_clicked(s);
    REQUIRE(connecting(s) == 1); // queued, not yet run
    settle();
    REQUIRE(connecting(s) == 0); // the deferred body ran and cleared it

    // Now the same sequence with the step torn down between the click and the
    // queue tick that would deliver the result.
    Access::password_connect_clicked(s);
    REQUIRE(connecting(s) == 1);

    s.cleanup();
    settle();

    // Still 1: the body's first statement never ran. Delete
    // lifetime_.invalidate() from cleanup() and this reads 0.
    CHECK(connecting(s) == 1);

    process_lvgl(50);
    helix::ui::UpdateQueue::instance().drain();
}

// A wizard tap must not record a radio state nobody has confirmed.
//
// The stored WiFi expectation is what a later boot believes this printer was
// set up with, and the wizard saves its config when the user finishes. A tap on
// the switch knows only what was asked for: driving the radio takes seconds and
// can fail, so the value belongs to the answer, written by the manager that
// heard it.
//
// The two halves are told apart by timing alone, which is the point: the tap is
// synchronous, the answer arrives through the UpdateQueue. A value that appears
// before anything is drained can only have been written by the tap.

TEST_CASE_METHOD(WizardWifiToggleFixture,
                 "A wizard WiFi tap stores nothing until the radio answers",
                 "[wizard][wifi][radio]") {
    Config* config = Config::get_instance();

    WizardWifiStep& step = step_with_manager();
    config->set_wifi_expected(false);

    // Tapped ON deliberately: the off branch clears the network list, which
    // drains the queue itself and would let the answer land before the check
    // below could tell the two writers apart.
    Access::toggle_changed(step, switch_widget(), /*checked=*/true);

    // Nothing has been drained, so the answer cannot have arrived: anything
    // stored at this point was stored by the tap.
    CHECK_FALSE(config->is_wifi_expected());

    // Now let it answer. The radio went on, and that is what gets recorded —
    // without this half, the check above would hold just as well against a
    // toggle nobody ever records.
    REQUIRE(wait_for_expectation(config, true));
    CHECK(config->is_wifi_expected());

    helix::ui::UpdateQueue::instance().drain();
}
