// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_network_settings_hidden_connect.cpp
 * @brief The shared hidden-network modal must ask the backend for a hidden join:
 *        a hidden SSID is absent from the scan cache `nmcli device wifi connect` matches.
 */

#include "ui_hidden_network_modal.h"
#include "ui_overlay_network_settings.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/network_settings_overlay_test_access.h"
#include "../test_helpers/wifi_manager_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "wifi_backend_mock.h"
#include "wifi_manager.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::HiddenJoin;
using Access = NetworkSettingsOverlayTestAccess;

namespace {

/// An SSID no mock backend knows, so the join is refused with the backend's own
/// NETWORK_NOT_FOUND reason - a failure that is NOT a credential rejection.
constexpr const char* kUnknownSsid = "StealthNet";

class HiddenConnectFixture : public LVGLUITestFixture {
  protected:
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
    // ModalStack::clear() skips the shared modal's on_hide(): left open, it keeps the
    // manager alive and the join in flight reports into the destroyed events_.
    ~HiddenConnectFixture() override {
        Modal::hide(Modal::get_top());
        helix::WiFiManagerTestAccess::settle(*wm_);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Opens the modal with `ssid` typed and security set to "None" (it defaults to
    /// WPA), so Connect needs no password.
    lv_obj_t* open(const char* ssid) {
        REQUIRE(helix::ui::show_hidden_network_modal(
            wm_, [this](HiddenJoin event, const std::string&) { events_.push_back(event); }));
        lv_obj_t* modal = Modal::get_top();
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
        lv_obj_send_event(named(modal, "connect_btn"), LV_EVENT_CLICKED, nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(HiddenConnectFixture,
                 "the hidden-network modal asks for a hidden join and shows the backend's reason",
                 "[network_settings][hidden][1542][wifi]") {
    lv_obj_t* modal = open(kUnknownSsid);

    connect(modal);
    REQUIRE(helix::WiFiManagerTestAccess::settle(*wm_));
    helix::ui::UpdateQueue::instance().drain();

    CHECK(backend_->last_connect_hidden());
    CHECK(events_ == std::vector<HiddenJoin>{HiddenJoin::Started, HiddenJoin::Failed});
    // A refused join keeps the form open and says why, not "check your credentials".
    REQUIRE(Modal::get_top() == modal);
    lv_obj_t* error_label = named(modal, "error_label");
    CHECK_FALSE(lv_obj_is_hidden(error_label));
    const std::string shown = lv_label_get_text(error_label);
    CHECK(shown != lv_tr("Connection failed. Check credentials."));
    CHECK(shown.find(kUnknownSsid) != std::string::npos);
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
    lv_obj_t* connect_btn = named(modal, "connect_btn");
    CHECK_FALSE(lv_obj_is_hidden(form));
    CHECK(lv_obj_is_hidden(spinner));
    CHECK_FALSE(lv_obj_is_hidden(connect_btn));

    connect(modal);

    CHECK(lv_obj_is_hidden(form));
    CHECK_FALSE(lv_obj_is_hidden(spinner));
    CHECK(lv_obj_is_hidden(connect_btn));
    CHECK_FALSE(lv_obj_is_hidden(named(modal, "cancel_btn")));

    Modal::hide(Modal::get_top());
    CHECK(wm_.use_count() == 1); // teardown relies on this to end the join
}

TEST_CASE_METHOD(HiddenConnectFixture, "Add Hidden Network in network settings opens the modal",
                 "[network_settings][hidden]") {
    auto overlay = std::make_unique<NetworkSettingsOverlay>();
    overlay->init_subjects();
    overlay->register_callbacks();
    Access::wifi_manager(*overlay) = wm_;
    REQUIRE(overlay->create(test_screen()) != nullptr);
    lv_subject_set_int(&Access::wifi_hardware_available(*overlay), 1);

    Access::add_other_clicked(*overlay);

    lv_obj_t* modal = Modal::get_top();
    REQUIRE(modal != nullptr);
    CHECK(lv_obj_find_by_name(modal, "hidden_form_container") != nullptr);
}

TEST_CASE_METHOD(HiddenConnectFixture,
                 "Add Hidden Network reopens the modal after the modal stack is cleared behind it",
                 "[network_settings][hidden][1975]") {
    open("Guest-Access");
    // A screen rebuild clears the stack without the modal's own hide.
    ModalStack::instance().clear();
    REQUIRE(Modal::get_top() == nullptr);

    open("Guest-Access");
    CHECK(Modal::get_top() != nullptr);
}

// The modal is one shared instance, and for as long as it is shown it holds the
// manager and the callback it was given. So the fixture closes it before its
// members go, and a join still in flight ends with the manager: kept alive by
// the modal instead, the join ends during whichever case runs two or three
// seconds later and reports to a fixture that is gone.
TEST_CASE("a hidden-network join still in flight ends with its fixture",
          "[network_settings][hidden]") {
    struct Fixture : HiddenConnectFixture {
        using HiddenConnectFixture::connect;
        using HiddenConnectFixture::open;
        std::weak_ptr<helix::WiFiManager> manager() const {
            return wm_;
        }
        bool joining() const {
            return helix::WiFiManagerTestAccess::connecting(*wm_);
        }
    };
    std::weak_ptr<helix::WiFiManager> manager;
    {
        Fixture fixture;
        // A network the mock stocks keeps its join in flight for the mock's connect delay.
        Fixture::connect(fixture.open("Guest-Access"));
        manager = fixture.manager();
        REQUIRE(!manager.expired());
        REQUIRE(fixture.joining());
    }
    CHECK(manager.expired());
}
