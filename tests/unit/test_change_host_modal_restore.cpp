// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_change_host_modal_restore.cpp
 * @brief The Change Host / Add Printer page: Test, Save and the live client.
 *
 * Test Connection asks /server/info over HTTP and never touches the live client, so the
 * screen behind the page keeps its printer; only Save moves the client.
 */

#include "ui_change_host_overlay.h"
#include "ui_modal.h"
#include "ui_nav.h"

#include "../fake_moonraker_client.h"
#include "../mocks/mock_mdns_discovery.h"
#include "../test_fixtures.h"
#include "../test_helpers/fake_connection_test.h"
#include "../test_helpers/moonraker_manager_test_access.h"
#include "../test_helpers/overlay_nav_scope.h"
#include "../test_helpers/scoped_moonraker_client.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "lan_sweep.h"
#include "moonraker_auth.h"
#include "moonraker_manager.h"
#include "platform_info.h"
#include "printer_discovery_list.h"
#include "printer_retarget.h"
#include "printer_switch_flow.h"
#include "theme_manager.h"
#include "utils/network_validation.h"

#include <algorithm>
#include <lvgl.h>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::UpdateQueue;

namespace {

constexpr const char* kSavedHost = "192.168.1.50";
constexpr const char* kTestedUrl = "ws://10.9.9.9:7125/websocket";

/// The open Change Host page, or nullptr.
lv_obj_t* page_root() {
    UpdateQueue::instance().drain();
    UITest::advance_ms(400);
    return helix::lazy_global<helix::ui::ChangeHostOverlay>("ChangeHostOverlay").get_root();
}

/// The user's Back: no question asked, the page pops.
void back() {
    helix::nav::go_back();
    UpdateQueue::instance().drain();
    UITest::advance_ms(400);
}

class ChangeHostRestoreFixture : public XMLTestFixture {
  public:
    helix::test::OverlayNavScope nav{lv_screen_active()};

    ChangeHostRestoreFixture() {
        helix::ui::modal_init_subjects();
        REQUIRE(register_component("modal_dialog"));
        REQUIRE(register_component("change_host_overlay"));

        auto fake = std::make_unique<helix::test::FakeMoonrakerClient>();
        client_ = fake.get();
        helix::MoonrakerManagerTestAccess::install_client(manager_, std::move(fake));
        set_moonraker_manager(&manager_);
        installed_ = std::make_unique<ScopedMoonrakerClient>(client_);

        Config* cfg = Config::get_instance();
        host_key_ = cfg->df() + "moonraker_host";
        port_key_ = cfg->df() + "moonraker_port";
        prev_host_ = cfg->get<std::string>(host_key_, "");
        prev_port_ = cfg->get<int>(port_key_, 7125);
        cfg->set<std::string>(host_key_, kSavedHost);
        cfg->set<int>(port_key_, 7125);
    }

    ~ChangeHostRestoreFixture() override {
        while (lv_obj_t* top = Modal::get_top()) {
            Modal::hide(top);
            UpdateQueue::instance().drain();
        }
        helix::lazy_global<helix::ui::ChangeHostOverlay>("ChangeHostOverlay").destroy_overlay_ui();
        UpdateQueue::instance().drain();
        Config* cfg = Config::get_instance();
        cfg->set<std::string>(host_key_, prev_host_);
        cfg->set<int>(port_key_, prev_port_);
        installed_.reset();
        set_moonraker_manager(nullptr);
    }

    /// Opens the modal, types `host` and presses Test Connection; the fake network has
    /// answered once this returns.
    lv_obj_t* open_and_test(const char* host) {
        helix::ui::show_change_host_page();
        UpdateQueue::instance().drain();
        UITest::advance_ms(400);
        lv_obj_t* dialog = page_root();
        REQUIRE(dialog != nullptr);

        lv_subject_t* ip = lv_xml_get_subject(nullptr, "change_host_ip");
        REQUIRE(ip != nullptr);
        lv_subject_set_string(ip, host);

        click(dialog, "btn_test_connection");
        REQUIRE_FALSE(net_.asked.empty());
        REQUIRE(net_.asked.front() == std::string(host) + ":7125");
        return dialog;
    }

    static void click(lv_obj_t* dialog, const char* name) {
        lv_obj_t* btn = lv_obj_find_by_name(dialog, name);
        REQUIRE(btn != nullptr);
        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
        UpdateQueue::instance().drain();
        // An add hands the address over on the next tick; its callback closes over the
        // test's locals, so it runs here rather than in a later test.
        lv_timer_handler();
        UpdateQueue::instance().drain();
        UITest::advance_ms(400);
        UpdateQueue::instance().drain();
        lv_timer_handler();
    }

    helix::test::FakeMoonrakerClient* client_ = nullptr;
    helix::test::ScopedFakeConnectionTest net_;

  private:
    MoonrakerManager manager_;
    std::unique_ptr<ScopedMoonrakerClient> installed_;
    std::string host_key_, port_key_, prev_host_;
    int prev_port_ = 7125;
};

/// An Add callback that never switches.
bool decline_add(const std::string&, int, const std::string&) {
    return false;
}

} // namespace

namespace {

constexpr const char* kGoodKey = "0123456789abcdef0123456789abcdef";

/// Puts the active printer's saved key back, and records no credential for the next test.
class SavedKeyGuard {
  public:
    SavedKeyGuard() {
        Config* cfg = Config::get_instance();
        key_path_ = cfg->df() + "moonraker_api_key";
        if (const nlohmann::json* saved = cfg->try_get_json(key_path_)) {
            saved_ = *saved;
        }
    }
    ~SavedKeyGuard() {
        Config::get_instance()->set(key_path_, saved_);
        helix::moonraker_auth::set_credential({});
    }

  private:
    std::string key_path_;
    nlohmann::json saved_ = false;
};

void type_api_key(const char* key) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, "change_host_api_key");
    REQUIRE(subject != nullptr);
    lv_subject_set_string(subject, key);
}

std::string status_text(lv_obj_t* dialog) {
    lv_obj_t* label = lv_obj_find_by_name(dialog, "status_text");
    REQUIRE(label != nullptr);
    return lv_label_get_text(label);
}

/// The text colour of the one status icon showing.
lv_color_t status_icon_color(lv_obj_t* dialog) {
    lv_obj_t* slot = lv_obj_find_by_name(dialog, "status_icon");
    REQUIRE(slot != nullptr);
    lv_obj_t* shown = nullptr;
    for (uint32_t i = 0; i < lv_obj_get_child_count(slot); ++i) {
        lv_obj_t* icon = lv_obj_get_child(slot, i);
        if (!lv_obj_is_hidden(icon)) {
            REQUIRE(shown == nullptr);
            shown = icon;
        }
    }
    REQUIRE(shown != nullptr);
    return lv_obj_get_style_text_color(shown, LV_PART_MAIN);
}

nlohmann::json saved_api_key() {
    Config* cfg = Config::get_instance();
    const nlohmann::json* key = cfg->try_get_json(cfg->df() + "moonraker_api_key");
    return key ? *key : nlohmann::json();
}

} // namespace

TEST_CASE_METHOD(ChangeHostRestoreFixture,
                 "Change Host: closing without Save never moves the live client",
                 "[change_host][connection]") {
    enum class Close { TestThenBack, BackUntested };
    const Close how = GENERATE(Close::TestThenBack, Close::BackUntested);
    CAPTURE(int(how));
    net_.answer("10.9.9.9:7125");
    lv_obj_t* dialog = nullptr;
    if (how == Close::BackUntested) {
        helix::ui::show_change_host_page();
        UpdateQueue::instance().drain();
        dialog = page_root();
        REQUIRE(dialog != nullptr);
    } else {
        dialog = open_and_test("10.9.9.9");
        REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "change_host_validated")) == 1);
    }

    back();

    CHECK(page_root() == nullptr);
    CHECK(client_->connect_urls.empty());
}

TEST_CASE_METHOD(ChangeHostRestoreFixture,
                 "Add printer: Save hands over the tested host and leaves the active printer alone",
                 "[change_host][connection][multi-printer]") {
    std::string added_host;
    int added_port = 0;
    std::string url_when_added;
    std::string added_key;
    helix::ui::show_add_printer_page(
        [&](const std::string& host, int port, const std::string& key) {
            added_host = host;
            added_port = port;
            added_key = key;
            url_when_added = client_->get_last_url();
            return false; // not switched
        });
    UpdateQueue::instance().drain();
    lv_obj_t* dialog = page_root();
    REQUIRE(dialog != nullptr);

    // A new printer starts from an empty host, under its own title.
    lv_subject_t* ip = lv_xml_get_subject(nullptr, "change_host_ip");
    REQUIRE(ip != nullptr);
    CHECK(std::string(lv_subject_get_string(ip)).empty());
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "change_host_title"))) ==
          lv_tr("Add Printer"));

    net_.answer("10.9.9.9:7125");
    lv_subject_set_string(ip, "10.9.9.9");
    lv_subject_set_string(lv_xml_get_subject(nullptr, "change_host_api_key"),
                          "0123456789abcdef0123456789abcdef");
    click(dialog, "btn_test_connection");
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "change_host_validated")) == 1);
    click(dialog, "btn_change_host_save");
    UpdateQueue::instance().drain();

    CHECK(added_host == "10.9.9.9");
    CHECK(added_port == 7125);
    CHECK(added_key == "0123456789abcdef0123456789abcdef");
    // The test never moved the client, so a declined switch leaves it where config and UI
    // say it is, with nothing to hand back.
    CHECK(url_when_added.empty());
    CHECK(client_->connect_urls.empty());
    Config* cfg = Config::get_instance();
    CHECK(cfg->get<std::string>(cfg->df() + "moonraker_host") == kSavedHost);
}

// A new printer starts empty under its own title; Change Host after it shows the saved one.
TEST_CASE_METHOD(ChangeHostRestoreFixture,
                 "Add printer starts blank, and Change Host after it shows the saved printer",
                 "[change_host][connection][multi-printer][api-key]") {
    SavedKeyGuard guard;
    Config::get_instance()->set(Config::get_instance()->df() + "moonraker_api_key",
                                std::string(kGoodKey));
    auto text = [](const char* subject) {
        return std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, subject)));
    };
    auto title = [] {
        return std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "change_host_title")));
    };

    helix::ui::show_add_printer_page(decline_add);
    UpdateQueue::instance().drain();
    REQUIRE(page_root() != nullptr);
    CHECK(text("change_host_ip").empty());
    CHECK(text("change_host_api_key").empty());
    CHECK(title() == lv_tr("Add Printer"));
    lv_obj_t* section = lv_obj_find_by_name(page_root(), "api_key_section");
    REQUIRE(section != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(section));
    back();

    helix::ui::show_change_host_page();
    UpdateQueue::instance().drain();
    REQUIRE(page_root() != nullptr);
    CHECK(text("change_host_ip") == kSavedHost);
    CHECK(title() == lv_tr("Host"));
}

namespace {

struct AddResult {
    int calls = 0;
    std::string host;
};

lv_obj_t* open_add_modal(AddResult& result) {
    helix::ui::show_add_printer_page([&result](const std::string& host, int, const std::string&) {
        ++result.calls;
        result.host = host;
        return false;
    });
    UpdateQueue::instance().drain();
    lv_obj_t* dialog = page_root();
    REQUIRE(dialog != nullptr);
    lv_subject_set_string(lv_xml_get_subject(nullptr, "change_host_ip"), "10.9.9.9");
    return dialog;
}

} // namespace

TEST_CASE_METHOD(ChangeHostRestoreFixture,
                 "Add printer: an untested Save is enabled, asks, and Save anyway adds",
                 "[change_host][multi-printer]") {
    AddResult result;
    lv_obj_t* dialog = open_add_modal(result);
    lv_obj_t* save = lv_obj_find_by_name(dialog, "btn_change_host_save");
    REQUIRE(save != nullptr);
    CHECK_FALSE(lv_obj_has_state(save, LV_STATE_DISABLED));

    click(dialog, "btn_change_host_save");
    lv_obj_t* confirm = Modal::get_top();
    REQUIRE(confirm != nullptr);
    REQUIRE(confirm != dialog);
    CHECK(result.calls == 0);

    click(confirm, "btn_primary");
    UpdateQueue::instance().drain();

    CHECK(result.calls == 1);
    CHECK(result.host == "10.9.9.9");
}

TEST_CASE_METHOD(ChangeHostRestoreFixture,
                 "Add printer: a blank host is refused until a host is typed",
                 "[change_host][multi-printer]") {
    const char* host = GENERATE("", "   ");
    AddResult result;
    lv_obj_t* dialog = open_add_modal(result);
    lv_subject_t* ip = lv_xml_get_subject(nullptr, "change_host_ip");
    lv_subject_set_string(ip, host);

    click(dialog, "btn_change_host_save");
    UpdateQueue::instance().drain();

    CHECK(page_root() == dialog);
    CHECK(result.calls == 0);
    lv_obj_t* status = lv_obj_find_by_name(dialog, "status_text");
    REQUIRE(status != nullptr);
    CHECK_FALSE(std::string(lv_label_get_text(status)).empty());

    lv_subject_set_string(ip, "10.1.2.3");
    UpdateQueue::instance().drain();
    CHECK(std::string(lv_label_get_text(status)).empty());
}

TEST_CASE_METHOD(ChangeHostRestoreFixture,
                 "Change Host: a failed test names what to check, as the wizard does",
                 "[change_host][connect_failure]") {
    const auto kind =
        GENERATE(helix::ConnectFailureKind::Timeout, helix::ConnectFailureKind::Refused,
                 helix::ConnectFailureKind::Unknown);
    net_.failure = kind;
    lv_obj_t* dialog = open_and_test("10.9.9.9");

    // The untouched default also tries port 80 before giving up.
    CHECK(net_.asked == std::vector<std::string>{"10.9.9.9:7125", "10.9.9.9:80"});

    lv_obj_t* status = lv_obj_find_by_name(dialog, "status_text");
    REQUIRE(status != nullptr);
    CHECK(std::string(lv_label_get_text(status)) ==
          helix::connect_failure_status(kind, {7125, 80}));
}

TEST_CASE_METHOD(ChangeHostRestoreFixture,
                 "Change Host: Moonraker found on port 80 is what Save stores",
                 "[change_host][port_fallback]") {
    net_.answer("10.9.9.9:80", "ready");
    lv_obj_t* dialog = open_and_test("10.9.9.9");

    CHECK(net_.asked == std::vector<std::string>{"10.9.9.9:7125", "10.9.9.9:80"});
    CHECK(client_->connect_urls.empty());
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "change_host_port"))) ==
          "80");
    lv_obj_t* status = lv_obj_find_by_name(dialog, "status_text");
    REQUIRE(status != nullptr);
    const std::string shown = lv_label_get_text(status);
    CHECK(shown.find("10.9.9.9:80") != std::string::npos);
    CHECK(shown.find("ready") != std::string::npos);
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "change_host_validated")) == 1);

    click(dialog, "btn_change_host_save");
    Config* cfg = Config::get_instance();
    CHECK(cfg->get<int>(cfg->df() + "moonraker_port", 0) == 80);
    CHECK(cfg->get<std::string>(cfg->df() + "moonraker_host", "") == "10.9.9.9");
}

namespace {

/// Records the stop the modal owes its discovery when it closes.
class StopRecordingDiscovery : public MockMdnsDiscovery {
  public:
    explicit StopRecordingDiscovery(bool& stopped) : stopped_(stopped) {}
    void stop_discovery() override {
        stopped_ = true;
        MockMdnsDiscovery::stop_discovery();
    }

  private:
    bool& stopped_;
};

} // namespace

TEST_CASE_METHOD(ChangeHostRestoreFixture,
                 "Add printer: a discovered printer fills host and port, and only that is tried",
                 "[change_host][port_fallback][lan_sweep]") {
    struct Row {
        const char* host;
        int port;
    };
    const Row row = GENERATE(Row{"192.168.1.52", 80}, Row{"192.168.1.112", 7125});
    CAPTURE(row.port);
    bool stopped = false;
    auto mock = std::make_unique<StopRecordingDiscovery>(stopped);
    MockMdnsDiscovery* found = mock.get();
    found->add_fake_printer("", "", row.host, row.port);
    helix::set_printer_discovery_source(
        [&mock]() -> std::unique_ptr<helix::IMdnsDiscovery> { return std::move(mock); });

    helix::ui::show_add_printer_page(decline_add);
    UpdateQueue::instance().drain();
    helix::set_printer_discovery_source(nullptr);
    lv_obj_t* dialog = page_root();
    REQUIRE(dialog != nullptr);
    REQUIRE(found->is_discovering());

    lv_obj_t* section = lv_obj_find_by_name(dialog, "discovery_section");
    REQUIRE(section != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(section));
    lv_obj_t* dropdown = lv_obj_find_by_name(dialog, "printer_dropdown");
    REQUIRE(dropdown != nullptr);
    REQUIRE(lv_dropdown_get_option_count(dropdown) == 2);

    lv_dropdown_set_selected(dropdown, 1);
    lv_obj_send_event(dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "change_host_ip"))) ==
          row.host);
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "change_host_port"))) ==
          std::to_string(row.port));

    click(dialog, "btn_test_connection");
    CHECK(net_.asked ==
          std::vector<std::string>{std::string(row.host) + ":" + std::to_string(row.port)});

    // Closing the modal stops discovery.
    REQUIRE_FALSE(stopped);
    back();
    CHECK(stopped);
}

TEST_CASE_METHOD(ChangeHostRestoreFixture,
                 "Add printer: a keypad pick from the open list is the printer its row showed",
                 "[change_host][lan_sweep][discovery_dropdown]") {
    auto mock = std::make_unique<MockMdnsDiscovery>();
    MockMdnsDiscovery* mdns = mock.get();
    mdns->add_fake_printer("voron", "voron.local", "192.168.1.112", 7125);
    mdns->add_fake_printer("ender", "ender.local", "192.168.1.30", 7125);
    helix::set_printer_discovery_source(
        [&mock]() -> std::unique_ptr<helix::IMdnsDiscovery> { return std::move(mock); });
    helix::ui::show_add_printer_page(decline_add);
    UpdateQueue::instance().drain();
    helix::set_printer_discovery_source(nullptr);
    lv_obj_t* dialog = page_root();
    REQUIRE(dialog != nullptr);
    lv_obj_t* dropdown = lv_obj_find_by_name(dialog, "printer_dropdown");
    REQUIRE(dropdown != nullptr);
    REQUIRE(lv_dropdown_get_option_count(dropdown) == 3);

    // A new printer arrives ahead of the others while the list is open under the finger.
    lv_dropdown_open(dropdown);
    REQUIRE(lv_dropdown_is_open(dropdown));
    mdns->clear_fake_printers();
    mdns->add_fake_printer("prusa", "prusa.local", "192.168.1.7", 7125);
    mdns->add_fake_printer("voron", "voron.local", "192.168.1.112", 7125);
    mdns->add_fake_printer("ender", "ender.local", "192.168.1.30", 7125);
    mdns->simulate_discovery();
    CHECK(lv_dropdown_get_option_count(dropdown) == 3);

    // Keypad: down twice to ender (row 2 of the rows shown), then release to pick.
    uint32_t key = LV_KEY_DOWN;
    lv_obj_send_event(dropdown, LV_EVENT_KEY, &key);
    lv_obj_send_event(dropdown, LV_EVENT_KEY, &key);
    lv_obj_send_event(dropdown, LV_EVENT_RELEASED, nullptr);
    REQUIRE_FALSE(lv_dropdown_is_open(dropdown));

    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "change_host_ip"))) ==
          "192.168.1.30");
    // The new printer is listed after the pick, with ender still the one chosen.
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_dropdown_get_option_count(dropdown) == 4);
    CHECK(lv_dropdown_get_selected(dropdown) == 3);
}

// The API key field (prestonbrown/helixscreen#1929)

TEST_CASE_METHOD(ChangeHostRestoreFixture, "Change Host: the field shows the printer's saved key",
                 "[change_host][api-key]") {
    SavedKeyGuard guard;
    Config::get_instance()->set(Config::get_instance()->df() + "moonraker_api_key",
                                std::string(kGoodKey));
    helix::ui::show_change_host_page();
    UpdateQueue::instance().drain();
    lv_obj_t* key_input = lv_obj_find_by_name(page_root(), "password_input");
    REQUIRE(key_input != nullptr);

    CHECK(std::string(lv_textarea_get_text(key_input)) == kGoodKey);
    // Masked until the user reveals it.
    CHECK(lv_textarea_get_password_mode(key_input));
}

TEST_CASE_METHOD(ChangeHostRestoreFixture,
                 "Change Host: a key that is not 32 hex digits is refused before any test",
                 "[change_host][api-key]") {
    SavedKeyGuard guard;
    helix::ui::show_change_host_page();
    UpdateQueue::instance().drain();
    lv_obj_t* dialog = page_root();
    lv_subject_set_string(lv_xml_get_subject(nullptr, "change_host_ip"), "10.9.9.9");
    type_api_key("not-a-key");

    click(dialog, "btn_test_connection");

    CHECK(net_.asked.empty());
    CHECK(status_text(dialog) == helix::api_key_problem("not-a-key"));
    CHECK_FALSE(status_text(dialog).empty());
}

TEST_CASE_METHOD(ChangeHostRestoreFixture,
                 "Change Host: Test Connection carries the key and Save stores it with the printer",
                 "[change_host][api-key]") {
    SavedKeyGuard guard;
    net_.require_key("10.9.9.9:7125", kGoodKey);
    helix::ui::show_change_host_page();
    UpdateQueue::instance().drain();
    lv_obj_t* dialog = page_root();
    lv_subject_set_string(lv_xml_get_subject(nullptr, "change_host_ip"), "10.9.9.9");
    // Pasted with a stray space: the key is the 32 digits.
    type_api_key((std::string(" ") + kGoodKey + " ").c_str());

    click(dialog, "btn_test_connection");
    REQUIRE(net_.keys_sent == std::vector<std::string>{kGoodKey});
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "change_host_validated")) == 1);

    click(dialog, "btn_change_host_save");
    UpdateQueue::instance().drain();

    CHECK(saved_api_key() == kGoodKey);
    // The reconnect recorded it for that printer, and only that printer.
    CHECK(client_->get_last_url() == kTestedUrl);
    CHECK(helix::moonraker_auth::key_for("10.9.9.9", 7125) == kGoodKey);
    CHECK(helix::moonraker_auth::key_for(kSavedHost, 7125).empty());
}

TEST_CASE_METHOD(ChangeHostRestoreFixture,
                 "Change Host: a printer that refuses the test keeps Save shut and says why",
                 "[change_host][api-key]") {
    SavedKeyGuard guard;
    net_.require_key("10.9.9.9:7125", kGoodKey);
    helix::ui::show_change_host_page();
    UpdateQueue::instance().drain();
    lv_obj_t* dialog = page_root();
    lv_subject_set_string(lv_xml_get_subject(nullptr, "change_host_ip"), "10.9.9.9");

    SECTION("no key: it needs one") {
        click(dialog, "btn_test_connection");
        CHECK(status_text(dialog).find("requires an API key") != std::string::npos);
        CHECK(lv_color_eq(status_icon_color(dialog), theme_manager_get_color("warning")));
    }
    SECTION("a wrong key: it was rejected") {
        type_api_key("ffffffffffffffffffffffffffffffff");
        click(dialog, "btn_test_connection");
        CHECK(status_text(dialog).find("rejected the API key") != std::string::npos);
        CHECK(lv_color_eq(status_icon_color(dialog), theme_manager_get_color("danger")));
    }
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "change_host_validated")) == 0);
    lv_obj_t* save = lv_obj_find_by_name(dialog, "btn_change_host_save");
    REQUIRE(save != nullptr);
    CHECK(lv_obj_has_state(save, LV_STATE_DISABLED));
}
