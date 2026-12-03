// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_wifi_saved_join_ui.cpp
 * @brief Tapping a network the backend already holds a key for joins it
 *        without asking for the password, in both Wi-Fi lists.
 *
 * The settings overlay and the first-run wizard each build a network list
 * and share one tap rule (helix::ui::wifi::wifi_join_action). A saved secured
 * network joins with the stored key; a long press still opens the password
 * entry so a changed password can be typed; a stored key the network rejects
 * falls back to the password entry.
 */

#include "ui_modal.h"
#include "ui_overlay_network_settings.h"
#include "ui_wizard_wifi.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/network_settings_overlay_test_access.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/wifi_manager_test_access.h"
#include "../test_helpers/wizard_wifi_test_access.h"
#include "../ui_test_utils.h"
#include "http_executor.h"
#include "runtime_config.h"
#include "wifi_backend_mock.h"
#include "wifi_manager.h"
#include "wifi_ui_utils.h"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::wifi::JoinAction;
using helix::ui::wifi::wifi_join_action;

TEST_CASE("Wi-Fi lists ask for a password only when nothing is saved", "[wifi][wifi_saved]") {
    CHECK(wifi_join_action(/*is_secured=*/false, /*saved=*/false) == JoinAction::ConnectOpen);
    CHECK(wifi_join_action(false, true) == JoinAction::ConnectOpen);
    CHECK(wifi_join_action(true, true) == JoinAction::ConnectSaved);
    CHECK(wifi_join_action(true, false) == JoinAction::AskPassword);

    // A saved join falls back to the password for anything a fresh password
    // may fix, and never for a network out of range or a refused permission.
    using helix::ui::wifi::wifi_saved_join_needs_password;
    CHECK(wifi_saved_join_needs_password(WiFiResult::AUTHENTICATION_FAILED));
    CHECK(wifi_saved_join_needs_password(WiFiResult::NOT_SAVED));
    CHECK(wifi_saved_join_needs_password(WiFiResult::TIMEOUT));
    CHECK(wifi_saved_join_needs_password(WiFiResult::CONNECTION_FAILED));
    CHECK_FALSE(wifi_saved_join_needs_password(WiFiResult::NETWORK_NOT_FOUND));
    CHECK_FALSE(wifi_saved_join_needs_password(WiFiResult::PERMISSION_DENIED));
    CHECK_FALSE(wifi_saved_join_needs_password(WiFiResult::UNRESPONSIVE));
}

namespace {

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

/// Records which join the UI asked for, and answers it synchronously.
class JoinSpyBackend : public WifiBackendMock {
  public:
    WiFiError connect_network(const std::string& ssid, const std::string& password, bool) override {
        std::lock_guard<std::mutex> lock(m_);
        password_joins_.push_back(ssid + "/" + password);
        return WiFiError(WiFiResult::CONNECTION_FAILED, "spy");
    }
    WiFiError connect_saved_network(const std::string& ssid) override {
        std::lock_guard<std::mutex> lock(m_);
        saved_joins_.push_back(ssid);
        return WiFiError(saved_answer_, "spy");
    }

    void answer_saved_joins_with(WiFiResult result) {
        std::lock_guard<std::mutex> lock(m_);
        saved_answer_ = result;
    }
    std::vector<std::string> saved_joins() {
        std::lock_guard<std::mutex> lock(m_);
        return saved_joins_;
    }
    std::vector<std::string> password_joins() {
        std::lock_guard<std::mutex> lock(m_);
        return password_joins_;
    }

  private:
    std::mutex m_;
    // NETWORK_NOT_FOUND: a failure that must not open the password entry, so
    // a test that sees no modal knows the join was not rejected for its key.
    WiFiResult saved_answer_{WiFiResult::NETWORK_NOT_FOUND};
    std::vector<std::string> saved_joins_;
    std::vector<std::string> password_joins_;
};

WiFiNetwork secured(const std::string& ssid, bool saved) {
    WiFiNetwork net(ssid, 70, /*secured=*/true, "WPA2");
    net.saved = saved;
    return net;
}

/// The row whose SSID label reads @p ssid, below @p root.
lv_obj_t* find_row(lv_obj_t* root, const std::string& ssid) {
    for (uint32_t i = 0; i < 256; i++) {
        char name[32];
        snprintf(name, sizeof(name), "network_item_%u", i);
        lv_obj_t* candidate = lv_obj_find_by_name(root, name);
        lv_obj_t* label = candidate ? lv_obj_find_by_name(candidate, "ssid_label") : nullptr;
        if (label && std::string(lv_label_get_text(label)) == ssid) {
            return candidate;
        }
    }
    return nullptr;
}

class SavedJoinFixture : public LVGLUITestFixture {
  protected:
    ScopedRuntimeConfig scoped_config;
    JoinSpyBackend* spy = nullptr;
    std::shared_ptr<helix::WiFiManager> wm;

    SavedJoinFixture() {
        get_runtime_config()->test_mode = true;
        get_runtime_config()->use_real_wifi = false;
        auto backend = std::make_unique<JoinSpyBackend>();
        REQUIRE(backend->start().success());
        spy = backend.get();
        wm = std::make_shared<helix::WiFiManager>(std::move(backend), /*silent=*/true);
        wm->init_self_reference(wm);
    }

    static void close_any_modal() {
        while (lv_obj_t* modal = ModalStack::instance().top_dialog()) {
            helix::ui::modal_hide(modal);
        }
    }
};

} // namespace

TEST_CASE_METHOD(SavedJoinFixture, "Network settings joins a saved network without the password",
                 "[network_settings][wifi][wifi_saved]") {
    using Access = NetworkSettingsOverlayTestAccess;
    auto& overlay = get_network_settings_overlay();
    auto previous = Access::wifi_manager(overlay);
    Access::wifi_manager(overlay) = wm;
    overlay.init_subjects();
    overlay.register_callbacks();
    REQUIRE(overlay.create(test_screen()) != nullptr);
    Access::populate(overlay, {secured("Home", true), secured("Cafe", false)});

    lv_obj_t* home = find_row(overlay.get_root(), "Home");
    lv_obj_t* cafe = find_row(overlay.get_root(), "Cafe");
    REQUIRE(home != nullptr);
    REQUIRE(cafe != nullptr);

    SECTION("a tap joins with the stored key and opens nothing") {
        lv_obj_send_event(home, LV_EVENT_CLICKED, nullptr);
        REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
        CHECK(spy->saved_joins() == std::vector<std::string>{"Home"});
        CHECK(spy->password_joins().empty());
        CHECK(ModalStack::instance().top_dialog() == nullptr);
    }

    SECTION("a saved join that fails for its key asks for a new password, and only there") {
        ErrorToastCapture toasts;
        WiFiResult result = WiFiResult::AUTHENTICATION_FAILED;
        SECTION("a rejected key") {}
        SECTION("a timeout, which a stale security setting ends in") {
            result = WiFiResult::TIMEOUT;
        }
        spy->answer_saved_joins_with(result);
        lv_obj_send_event(home, LV_EVENT_CLICKED, nullptr);
        REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
        lv_obj_t* modal = ModalStack::instance().top_dialog();
        REQUIRE(modal != nullptr);
        lv_obj_t* status = lv_obj_find_by_name(modal, "modal_status");
        REQUIRE(status != nullptr);
        CHECK_FALSE(lv_obj_has_flag(status, LV_OBJ_FLAG_HIDDEN));
        CHECK(std::string(lv_label_get_text(status)) ==
              helix::ui::wifi::wifi_saved_join_retry_message(result));
        CHECK(toasts.errors.empty());
    }

    SECTION("stalled WiFi control is the manager's warning alone") {
        ErrorToastCapture toasts;
        spy->answer_saved_joins_with(WiFiResult::UNRESPONSIVE);
        lv_obj_send_event(home, LV_EVENT_CLICKED, nullptr);
        REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
        CHECK(ModalStack::instance().top_dialog() == nullptr);
        CHECK(toasts.errors.empty());
    }

    SECTION("a saved network out of range is a toast, not the password entry") {
        ErrorToastCapture toasts;
        lv_obj_send_event(home, LV_EVENT_CLICKED, nullptr);
        REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
        CHECK(ModalStack::instance().top_dialog() == nullptr);
        CHECK(toasts.errors.size() == 1);
    }

    SECTION("a long press opens the password entry instead of joining") {
        lv_obj_send_event(home, LV_EVENT_LONG_PRESSED, nullptr);
        CHECK(ModalStack::instance().top_dialog() != nullptr);
        REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
        CHECK(spy->saved_joins().empty());
    }

    SECTION("an unsaved secured network still asks first") {
        lv_obj_send_event(cafe, LV_EVENT_CLICKED, nullptr);
        CHECK(ModalStack::instance().top_dialog() != nullptr);
        REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
        CHECK(spy->saved_joins().empty());
    }

    close_any_modal();
    Access::wifi_manager(overlay) = previous;
}

TEST_CASE_METHOD(SavedJoinFixture, "The setup wizard joins a saved network without the password",
                 "[wizard][wifi][wifi_saved]") {
    using Access = WizardWifiStepTestAccess;
    helix::http::HttpExecutor::fast().start();
    WizardWifiStep step;
    step.init_subjects();
    step.register_callbacks();
    REQUIRE(step.create(test_screen()) != nullptr);
    Access::wifi_manager(step) = wm;
    Access::refresh_list(step, {secured("Home", true), secured("Cafe", false)});
    // The rows are built once the connection read lands.
    REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));

    lv_obj_t* home = find_row(test_screen(), "Home");
    REQUIRE(home != nullptr);

    SECTION("a tap joins with the stored key and opens nothing") {
        lv_obj_send_event(home, LV_EVENT_CLICKED, nullptr);
        REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
        CHECK(spy->saved_joins() == std::vector<std::string>{"Home"});
        CHECK(spy->password_joins().empty());
        CHECK(ModalStack::instance().top_dialog() == nullptr);
    }

    SECTION("a long press opens the password entry instead of joining") {
        lv_obj_send_event(home, LV_EVENT_LONG_PRESSED, nullptr);
        CHECK(ModalStack::instance().top_dialog() != nullptr);
        REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
        CHECK(spy->saved_joins().empty());
    }

    close_any_modal();
}
