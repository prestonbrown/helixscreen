// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_hidden_network_overlay.h"
#include "ui_modal.h"
#include "ui_overlay_network_settings.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/network_settings_overlay_test_access.h"
#include "../test_helpers/overlay_nav_scope.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/wifi_manager_test_access.h"
#include "../ui_test_utils.h"
#include "core/log_redact.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "wifi_backend_mock.h"
#include "wifi_manager.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::HiddenJoin;

// What the network overlay puts in front of a user whose Wi-Fi join
//        failed.
//
// Every one of the overlay's three join paths has a different surface - the
// password modal's status label, the hidden-network modal's error label
// (below), and a toast for an open network,
// which opens no modal at all. All three must
// carry the reason the join failed. A canned "check your password" is correct
// for exactly one WiFiResult; substituting it for a daemon that is down, a
// network out of range or a transport that took the link tells a user whose
// password is correct to retype it indefinitely.

using Access = NetworkSettingsOverlayTestAccess;

namespace {

/// An SSID no mock backend knows, so connect_network() refuses it
/// synchronously with its own NETWORK_NOT_FOUND reason - a failure that is
/// emphatically NOT a credential rejection.
constexpr const char* kUnknownSsid = "NoSuchNetwork";

class ConnectFailureFixture : public LVGLUITestFixture {
  protected:
    ScopedRuntimeConfig scoped_config;

    /// A locally owned manager over an empty mock backend.
    std::shared_ptr<helix::WiFiManager> make_manager() {
        get_runtime_config()->test_mode = true;
        get_runtime_config()->use_real_wifi = false;
        auto backend = std::make_unique<WifiBackendMock>();
        REQUIRE(backend->start().success());
        auto wm = std::make_shared<helix::WiFiManager>(std::move(backend), /*silent=*/true);
        wm->init_self_reference(wm);
        return wm;
    }

    static std::string label_text(lv_obj_t* modal, const char* name) {
        lv_obj_t* label = lv_obj_find_by_name(modal, name);
        REQUIRE(label != nullptr);
        const char* text = lv_label_get_text(label);
        return text ? text : "";
    }

    /// The row click handler routes through the process-wide overlay, so these paths can only
    /// be driven on that instance. Returns the manager it had before.
    std::shared_ptr<helix::WiFiManager> open(NetworkSettingsOverlay& overlay,
                                             std::shared_ptr<helix::WiFiManager> wm) {
        auto previous = Access::wifi_manager(overlay);
        Access::wifi_manager(overlay) = std::move(wm);
        Access::republish_subjects(overlay);
        overlay.register_callbacks();
        REQUIRE(overlay.create(test_screen()) != nullptr);
        return previous;
    }

    /// Row names carry a process-wide counter, so a row is found by its rendered SSID.
    static lv_obj_t* find_row(NetworkSettingsOverlay& overlay, const std::string& ssid) {
        for (uint32_t i = 0; i < 256; i++) {
            char name[32];
            snprintf(name, sizeof(name), "network_item_%u", i);
            lv_obj_t* candidate = lv_obj_find_by_name(overlay.get_root(), name);
            lv_obj_t* label = candidate ? lv_obj_find_by_name(candidate, "ssid_label") : nullptr;
            if (label && std::string(lv_label_get_text(label)) == ssid) {
                return candidate;
            }
        }
        return nullptr;
    }

    /// Tap a row and return the dialog that is then on top.
    static lv_obj_t* tap_row(NetworkSettingsOverlay& overlay, const std::string& ssid) {
        lv_obj_t* row = find_row(overlay, ssid);
        REQUIRE(row != nullptr);
        lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
        return ModalStack::instance().top_dialog();
    }

    static void click(lv_obj_t* modal, const char* name) {
        lv_obj_send_event(lv_obj_find_by_name(modal, name), LV_EVENT_CLICKED, nullptr);
    }
};

/// Captures the error toasts raised for the duration of one test.
struct ErrorToastCapture {
    std::vector<std::string> errors;

    ErrorToastCapture() {
        helix::ui::set_test_notification_error_hook(
            [this](const std::string& msg) { errors.push_back(msg); });
    }
    ~ErrorToastCapture() {
        helix::ui::set_test_notification_error_hook(nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(ConnectFailureFixture, "Tapping a network that fails to join tells the user why",
                 "[network_settings][1542][wifi]") {
    ErrorToastCapture toasts;

    auto& overlay = get_network_settings_overlay();
    auto wm = make_manager();
    auto previous = open(overlay, wm);

    WiFiNetwork open_net;
    open_net.ssid = kUnknownSsid; // in the list, unknown to the backend
    open_net.is_secured = false;
    open_net.signal_strength = 70;
    WiFiNetwork secured_net;
    secured_net.ssid = "#LockedNet"; // a leading '#' must reach the label as typed
    secured_net.is_secured = true;
    secured_net.security_type = "WPA2";
    secured_net.signal_strength = 30;
    Access::populate(overlay, {open_net, secured_net});

    // The one signal icon a row shows, by name.
    auto shown_signal_icon = [](lv_obj_t* row) {
        std::string shown;
        for (const char* name : {"sig_1", "sig_2", "sig_3", "sig_4", "sig_1_lock", "sig_2_lock",
                                 "sig_3_lock", "sig_4_lock"}) {
            lv_obj_t* icon = lv_obj_find_by_name(row, name);
            REQUIRE(icon != nullptr);
            if (!lv_obj_is_hidden(icon)) {
                REQUIRE(shown.empty());
                shown = name;
            }
        }
        return shown;
    };
    auto security_text = [](lv_obj_t* row) {
        lv_obj_t* label = lv_obj_find_by_name(row, "security_label");
        REQUIRE(label != nullptr);
        return std::string(lv_label_get_text(label));
    };

    lv_obj_t* locked_row = find_row(overlay, secured_net.ssid);
    REQUIRE(locked_row != nullptr);
    CHECK(security_text(locked_row) == "WPA2");
    CHECK(shown_signal_icon(locked_row).find("_lock") != std::string::npos);

    lv_obj_t* list_row = find_row(overlay, kUnknownSsid);
    REQUIRE(list_row != nullptr);
    CHECK(security_text(list_row).empty());
    const std::string open_icon = shown_signal_icon(list_row);
    CHECK_FALSE(open_icon.empty());
    CHECK(open_icon.find("_lock") == std::string::npos);

    lv_obj_send_event(list_row, LV_EVENT_CLICKED, nullptr);
    REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));

    // An open network opens no modal, so a toast is the only surface. Silence
    // here is a tap that visibly does nothing at all. The toast is logged, so
    // the reason names the network by its token.
    REQUIRE_FALSE(toasts.errors.empty());
    bool named_the_reason = false;
    for (const auto& e : toasts.errors) {
        CHECK(e.find(kUnknownSsid) == std::string::npos);
        if (e.find(helix::redact::ssid(kUnknownSsid)) != std::string::npos)
            named_the_reason = true;
    }
    REQUIRE(named_the_reason);

    // A secured row opens the password modal, whose status line says why
    // Connect did nothing, then carries the backend's reason rather than a
    // canned password prompt.
    lv_obj_t* modal = tap_row(overlay, secured_net.ssid);
    REQUIRE(modal != nullptr);
    lv_obj_t* status = lv_obj_find_by_name(modal, "modal_status");
    lv_obj_t* connect = lv_obj_find_by_name(modal, "modal_connect_btn");
    REQUIRE(status != nullptr);
    REQUIRE(connect != nullptr);
    REQUIRE(lv_obj_is_hidden(status));
    click(modal, "modal_connect_btn");
    CHECK(label_text(modal, "modal_status") == lv_tr("Password cannot be empty"));
    CHECK_FALSE(lv_obj_is_hidden(status));

    lv_textarea_set_text(lv_obj_find_by_name(modal, "password_input"), "some-password");
    click(modal, "modal_connect_btn");
    REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
    const std::string shown = label_text(modal, "modal_status");
    // Not empty first: an empty label would pass the inequality having tested nothing.
    REQUIRE_FALSE(shown.empty());
    CHECK(shown != lv_tr("Connection failed. Check password."));
    CHECK(shown.find(secured_net.ssid) != std::string::npos);
    CHECK_FALSE(lv_obj_is_hidden(status));
    click(modal, "modal_cancel_btn");

    Access::wifi_manager(overlay) = previous;
}

namespace {

/// Refuses every join at once, as a network that turns the screen away does.
class RefusingBackend : public WifiBackendMock {
  public:
    WiFiError connect_network(const std::string&, const std::string&, bool) override {
        return WiFiError(WiFiResult::CONNECTION_FAILED, "refused");
    }
    /// A failure retyping the password cannot fix, so the overlay shows a
    /// toast rather than reopening the password entry.
    WiFiError connect_saved_network(const std::string&) override {
        return WiFiError(WiFiResult::UNKNOWN_ERROR, "refused");
    }
};

} // namespace

// [slow]: builds the whole network overlay and its list twice (~165 ms).
TEST_CASE_METHOD(ConnectFailureFixture,
                 "A failed join to a WPA3-only network adds a line saying why",
                 "[network_settings][join_hint][wifi][slow]") {
    ErrorToastCapture toasts;
    auto& overlay = get_network_settings_overlay();
    get_runtime_config()->test_mode = true;
    get_runtime_config()->use_real_wifi = false;
    auto backend = std::make_unique<RefusingBackend>();
    REQUIRE(backend->start().success());
    auto wm = std::make_shared<helix::WiFiManager>(std::move(backend), /*silent=*/true);
    wm->init_self_reference(wm);
    auto previous = open(overlay, wm);

    // A refused join is a failure the network's setup can explain.
    auto network = [](const char* ssid, const char* security, bool wpa3_only, bool saved) {
        WiFiNetwork net;
        net.ssid = ssid;
        net.is_secured = true;
        net.security_type = security;
        net.wpa3_only = wpa3_only;
        net.saved = saved;
        net.signal_strength = 60;
        return net;
    };
    auto list = [&](bool saved) {
        Access::scan_completed(overlay, {network("Neighbor-Network", "WPA3", true, saved),
                                         network("Printers-WiFi", "WPA2", false, false)});
        REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
        helix::ui::UpdateQueue::instance().drain();
    };
    // The password modal's status after a wrong password.
    auto failed_status = [&](const char* ssid) {
        lv_obj_t* modal = tap_row(overlay, ssid);
        REQUIRE(modal != nullptr);
        lv_textarea_set_text(lv_obj_find_by_name(modal, "password_input"), "wrong-password");
        click(modal, "modal_connect_btn");
        REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
        helix::ui::UpdateQueue::instance().drain();
        const std::string shown = label_text(modal, "modal_status");
        click(modal, "modal_cancel_btn");
        return shown;
    };
    auto lines = [](const std::string& text) {
        return 1 + std::count(text.begin(), text.end(), '\n');
    };

    list(false);
    const std::string wpa2 = failed_status("Printers-WiFi");
    const std::string wpa3 = failed_status("Neighbor-Network");
    REQUIRE_FALSE(wpa2.empty());
    CHECK(lines(wpa2) == 1);
    // The same failure, with one line more: why this network refuses the screen.
    CHECK(lines(wpa3) == 2);
    CHECK(wpa3.rfind(wpa2, 0) == 0);

    // A saved row joins with no modal, so the toast carries the hint.
    toasts.errors.clear();
    list(true);
    tap_row(overlay, "Neighbor-Network");
    REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(toasts.errors.size() == 1);
    CHECK(lines(toasts.errors[0]) == 2);

    Access::wifi_manager(overlay) = previous;
}

// The shared hidden-network modal must ask the backend for a hidden join:
// a hidden SSID is absent from the scan cache `nmcli device wifi connect` matches.

namespace {

/// An SSID no mock backend knows, so the join is refused with the backend's own
/// NETWORK_NOT_FOUND reason - a failure that is NOT a credential rejection.
constexpr const char* kUnknownHiddenSsid = "StealthNet";

class HiddenConnectFixture : public LVGLUITestFixture {
  protected:
    helix::test::OverlayNavScope nav_{test_screen()};
    WifiBackendMock* backend_ = nullptr;
    std::shared_ptr<helix::WiFiManager> wm_;
    std::vector<HiddenJoin> events_;

    HiddenConnectFixture() {
        auto backend = std::make_unique<WifiBackendMock>();
        REQUIRE(backend->start().success());
        backend_ = backend.get();
        wm_ = std::make_shared<helix::WiFiManager>(std::move(backend), /*silent=*/true);
        wm_->init_self_reference(wm_);
    }
    // Left open, the panel keeps the manager alive and the join in flight reports into
    // the destroyed events_.
    ~HiddenConnectFixture() override {
        helix::lazy_global<helix::ui::HiddenNetworkOverlay>("HiddenNetworkOverlay")
            .destroy_overlay_ui();
        helix::WiFiManagerTestAccess::settle(*wm_);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Opens the modal with `ssid` typed and security set to "None" (it defaults to
    /// WPA), so Connect needs no password.
    lv_obj_t* open(const char* ssid) {
        REQUIRE(helix::ui::show_hidden_network_overlay(
            wm_, [this](HiddenJoin event, const std::string&) { events_.push_back(event); }));
        process_lvgl(400);
        lv_obj_t* modal =
            helix::lazy_global<helix::ui::HiddenNetworkOverlay>("HiddenNetworkOverlay").get_root();
        REQUIRE(modal != nullptr);
        lv_obj_t* ssid_input = lv_obj_find_by_name(modal, "ssid_input");
        lv_obj_t* security = lv_obj_find_by_name(modal, "security_dropdown");
        REQUIRE(ssid_input != nullptr);
        REQUIRE(security != nullptr);
        lv_textarea_set_text(ssid_input, ssid);
        lv_dropdown_set_selected(security, 0);
        return modal;
    }

    static lv_obj_t* named(lv_obj_t* modal, const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(modal, name);
        REQUIRE(obj != nullptr);
        return obj;
    }

    static void connect(lv_obj_t* modal) {
        lv_obj_send_event(named(modal, "btn_hidden_connect"), LV_EVENT_CLICKED, nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(HiddenConnectFixture,
                 "the hidden-network modal asks for a hidden join and shows the backend's reason",
                 "[network_settings][hidden][1542][wifi]") {
    lv_obj_t* modal = open(kUnknownHiddenSsid);

    connect(modal);
    REQUIRE(helix::WiFiManagerTestAccess::settle(*wm_));
    helix::ui::UpdateQueue::instance().drain();

    CHECK(backend_->last_connect_hidden());
    CHECK(events_ == std::vector<HiddenJoin>{HiddenJoin::Started, HiddenJoin::Failed});
    // A refused join keeps the form open and says why, not "check your credentials".
    REQUIRE(helix::nav::is_open(modal));
    lv_obj_t* error_label = named(modal, "error_label");
    CHECK_FALSE(lv_obj_is_hidden(error_label));
    const std::string shown = lv_label_get_text(error_label);
    CHECK(shown != lv_tr("Connection failed. Check credentials."));
    CHECK(shown.find(kUnknownHiddenSsid) != std::string::npos);
}

TEST_CASE_METHOD(HiddenConnectFixture,
                 "the hidden modal refuses an empty SSID without touching the backend",
                 "[network_settings][hidden]") {
    lv_obj_t* modal = open("");
    CHECK(lv_obj_is_hidden(named(modal, "error_label")));

    connect(modal);

    CHECK_FALSE(lv_obj_is_hidden(named(modal, "error_label")));
    CHECK_FALSE(backend_->last_connect_hidden());
    CHECK(events_.empty());
}

TEST_CASE_METHOD(HiddenConnectFixture,
                 "the hidden modal swaps its form and Connect for a spinner while joining",
                 "[network_settings][hidden]") {
    // A network the mock stocks stays in flight for its connect delay.
    lv_obj_t* modal = open("Guest-Access");
    lv_obj_t* form = named(modal, "hidden_form_container");
    lv_obj_t* spinner = named(modal, "connecting_container");
    lv_obj_t* connect_btn = named(modal, "btn_hidden_connect");
    CHECK_FALSE(lv_obj_is_hidden(form));
    CHECK(lv_obj_is_hidden(spinner));
    CHECK_FALSE(lv_obj_is_hidden(connect_btn));

    connect(modal);

    CHECK(lv_obj_is_hidden(form));
    CHECK_FALSE(lv_obj_is_hidden(spinner));
    CHECK(lv_obj_is_hidden(connect_btn));

    helix::lazy_global<helix::ui::HiddenNetworkOverlay>("HiddenNetworkOverlay").close();
    process_lvgl(400);
    CHECK(wm_.use_count() == 1); // teardown relies on this to end the join
}
