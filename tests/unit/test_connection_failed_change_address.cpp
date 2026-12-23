// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_connection_failed_change_address.cpp
 * @brief The "can't reach the printer" modal must offer a way to fix it.
 *
 * A stale or wrong address must not be a dead end: the prompt carries
 * Reconnect, and Change Address opens ChangeHostModal. The cases press the
 * real buttons.
 */

#include "ui_change_host_modal.h"
#include "ui_modal.h"
#include "ui_printer_switch_menu.h"

#include "../fake_moonraker_client.h"
#include "../mocks/mock_mdns_discovery.h"
#include "../test_fixtures.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/scoped_config_write_counter.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "discovery_wiring.h"
#include "host_identity.h"
#include "wizard_config_paths.h"

#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::ui::UpdateQueue;

namespace {

/// Publishes a disconnected client as the global for the test's lifetime.
class ScopedGlobalClient {
  public:
    ScopedGlobalClient() {
        client_.connection_state = helix::ConnectionState::DISCONNECTED;
        set_moonraker_client(&client_);
    }
    ~ScopedGlobalClient() {
        set_moonraker_client(nullptr);
    }

    int reconnect_calls() const {
        return client_.force_reconnect_calls;
    }
    void set_state(helix::ConnectionState state) {
        client_.connection_state = state;
    }

  private:
    helix::test::FakeMoonrakerClient client_;
};

/// Sets the active printer's saved host and hostname for one test.
struct SavedPrinter {
    Config* cfg = Config::get_instance();
    std::string host_key = cfg->df() + "moonraker_host";
    std::string port_key = cfg->df() + "moonraker_port";
    std::string hostname_key = cfg->df() + helix::wizard::kHostname;
    std::string prev_host = cfg->get<std::string>(host_key, "");
    int prev_port = cfg->get<int>(port_key, 7125);
    std::string prev_hostname = cfg->get<std::string>(hostname_key, "");

    SavedPrinter(const std::string& host, const std::string& hostname) {
        cfg->set<std::string>(host_key, host);
        cfg->set<int>(port_key, 7125);
        cfg->set<std::string>(hostname_key, hostname);
        helix::invalidate_host_identity_cache();
    }
    ~SavedPrinter() {
        cfg->set<std::string>(host_key, prev_host);
        cfg->set<int>(port_key, prev_port);
        cfg->set<std::string>(hostname_key, prev_hostname);
        helix::invalidate_host_identity_cache();
    }
};

class ConnFailedFixture : public XMLTestFixture {
  public:
    ConnFailedFixture() {
        // The app registers the modal callbacks at startup.
        helix::ui::modal_init_subjects();
        REQUIRE(register_component("modal_dialog"));
        REQUIRE(register_component("change_host_modal"));
    }
    ~ConnFailedFixture() override {
        while (lv_obj_t* top = Modal::get_top()) {
            Modal::hide(top);
            UpdateQueue::instance().drain();
        }
        UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(ConnFailedFixture, "Connection-failed prompt offers Reconnect and Change Address",
                 "[modal][connection][change_host][reconnect]") {
    ScopedGlobalClient client;
    auto prompt = [] {
        helix::ui::show_connection_failed_modal("Connection Failed",
                                                "Unable to reach printer at 192.168.1.171:7125.");
        // The real caller is the libhv thread, so nothing exists until the queue drains.
        UpdateQueue::instance().drain();
        lv_obj_t* dialog = Modal::get_top();
        REQUIRE(dialog != nullptr);
        return dialog;
    };
    auto press = [](lv_obj_t* dialog, const char* name) {
        lv_obj_t* button = lv_obj_find_by_name(dialog, name);
        REQUIRE(button != nullptr);
        lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
        UpdateQueue::instance().drain();
    };

    lv_obj_t* dialog = prompt();
    CHECK(UITest::button_text(dialog, "btn_primary").find("Reconnect") != std::string::npos);
    press(dialog, "btn_primary");
    CHECK(client.reconnect_calls() == 1);
    CHECK(Modal::get_top() == nullptr);

    dialog = prompt();
    lv_obj_t* msg = lv_obj_find_by_name(dialog, "dialog_message");
    if (msg) {
        CHECK(std::string(lv_label_get_text(msg)).find("192.168.1.171:7125") != std::string::npos);
    }
    CHECK(UITest::button_text(dialog, "btn_secondary").find("Change Address") != std::string::npos);
    press(dialog, "btn_secondary");
    lv_obj_t* now_top = Modal::get_top();
    REQUIRE(now_top != nullptr);
    CHECK(now_top != dialog);
    CHECK(lv_obj_find_by_name(now_top, "host_input") != nullptr);
}

TEST_CASE_METHOD(ConnFailedFixture,
                 "Connection-failed prompt drops Change Address when the printer IS this machine",
                 "[modal][connection][change_host]") {
    // HelixScreen runs on the printer and Moonraker never started: the address
    // is already right, so the one action is Reconnect.
    SavedPrinter saved("127.0.0.1", "");
    ScopedGlobalClient client;

    helix::ui::show_connection_failed_modal("Connection Failed",
                                            "Moonraker is not responding at 127.0.0.1:7125.");
    UpdateQueue::instance().drain();

    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    const std::string primary_text = UITest::button_text(dialog, "btn_primary");
    CHECK(primary_text.find("Change Address") == std::string::npos);
    CHECK(primary_text.find("Reconnect") != std::string::npos);

    lv_obj_t* primary = lv_obj_find_by_name(dialog, "btn_primary");
    REQUIRE(primary != nullptr);
    lv_obj_send_event(primary, LV_EVENT_CLICKED, nullptr);
    UpdateQueue::instance().drain();
    CHECK(client.reconnect_calls() == 1);
    CHECK(Modal::get_top() == nullptr);
}

TEST_CASE_METHOD(ConnFailedFixture, "An unconfigured host still offers Change Address",
                 "[modal][connection][change_host]") {
    // An empty host is not a local one: changing the address is the fix.
    SavedPrinter saved("", "");

    helix::ui::show_connection_failed_modal("Connection Failed", "Unable to reach printer.");
    UpdateQueue::instance().drain();
    REQUIRE(Modal::get_top() != nullptr);
    CHECK(UITest::button_text(Modal::get_top(), "btn_secondary").find("Change Address") !=
          std::string::npos);
}

TEST_CASE_METHOD(ConnFailedFixture,
                 "Connection-failed prompt waits for the printer picker and dies with a switch",
                 "[modal][connection][change_host][multi-printer]") {
    ScopedGlobalClient client;
    REQUIRE(register_component("printer_switch_menu"));
    REQUIRE(register_component("components/printer_switch_row"));
    helix::Config* cfg = helix::Config::get_instance();
    const nlohmann::json saved_data = helix::ConfigTestAccess::data(*cfg);
    const std::string saved_active = helix::ConfigTestAccess::active_printer_id(*cfg);
    nlohmann::json data = saved_data;
    data["printers"]["alpha"]["printer_name"] = "Alpha";
    data["printers"]["beta"]["printer_name"] = "Beta";
    helix::ConfigTestAccess::data(*cfg) = data;
    helix::ConfigTestAccess::active_printer_id(*cfg) = "alpha";

    helix::ui::PrinterSwitchMenu picker;
    picker.show(test_screen(), test_screen());
    REQUIRE(helix::ui::ContextMenu::active() != nullptr);
    helix::ui::show_connection_failed_modal("Connection Failed", "Unable to reach printer.");
    UpdateQueue::instance().drain();
    process_lvgl(1000);
    CHECK(Modal::get_top() == nullptr);

    auto settle = [this] {
        UpdateQueue::instance().drain();
        process_lvgl(1000);
        UpdateQueue::instance().drain();
    };
    bool shown = false;
    SECTION("the picker closes with nothing changed") {
        picker.hide();
        shown = true;
    }
    SECTION("the active printer changed meanwhile") {
        helix::ConfigTestAccess::active_printer_id(*cfg) = "beta";
        picker.hide();
    }
    SECTION("a row was picked") {
        // The menu closes before the switch it dispatches has run, so the held
        // prompt must not wait for the active printer to change.
        lv_obj_t* row = lv_obj_find_by_name(test_screen(), "beta");
        REQUIRE(row != nullptr);
        lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    }
    settle();
    CHECK((Modal::get_top() != nullptr) == shown);

    helix::ConfigTestAccess::data(*cfg) = saved_data;
    helix::ConfigTestAccess::active_printer_id(*cfg) = saved_active;
}

// Re-discovering a printer whose address changed (#1217)

TEST_CASE("find_moved_printer picks the one printer carrying the saved identity",
          "[connection][mdns][rediscover]") {
    using helix::DiscoveredPrinter;
    using helix::ui::find_moved_printer;
    using Found = std::vector<DiscoveredPrinter>;
    const Found found = {{"voron", "voron.local", "192.168.1.50", 7125},
                         {"k1", "k1.local", "192.168.1.60", 7125}};
    const Found fqdn = {{"Voron", "Voron.local.", "192.168.1.50", 7125}};
    const Found twins = {{"voron", "voron.local", "192.168.1.50", 7125},
                         {"voron", "voron.local", "192.168.1.51", 7125}};
    struct Row {
        const char* name;
        const Found* found;
        const char* saved_host;
        std::vector<std::string> identity;
        const char* moved_to; // nullptr: nothing offered
    };
    const Row rows[] = {
        {"a single match at another address", &found, "192.168.1.20", {"voron"}, "192.168.1.50"},
        {"hostnames compare without case, .local or a trailing dot",
         &fqdn,
         "192.168.1.20",
         {"VORON.local"},
         "192.168.1.50"},
        {"no printer carries the identity", &found, "192.168.1.20", {"ender"}, nullptr},
        {"two printers carry it", &twins, "192.168.1.20", {"voron"}, nullptr},
        {"it still answers at the saved address", &found, "192.168.1.50", {"voron"}, nullptr},
        {"a saved name re-resolves on its own", &found, "voron.local", {"voron"}, nullptr},
        {"no identity is known", &found, "192.168.1.20", {"", ""}, nullptr},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto moved = find_moved_printer(*row.found, row.saved_host, 7125, row.identity);
        CHECK(moved.has_value() == (row.moved_to != nullptr));
        if (moved && row.moved_to) {
            CHECK(moved->ip_address == row.moved_to);
        }
    }
}

namespace {

/// Hands out MockMdnsDiscovery instances answering with `printers`, counting each browse.
struct FakeMdnsSource {
    std::vector<helix::DiscoveredPrinter> printers;
    int browses = 0;

    FakeMdnsSource() {
        helix::ui::set_printer_rediscovery_source([this] {
            ++browses;
            auto mdns = std::make_unique<MockMdnsDiscovery>();
            for (const auto& p : printers) {
                mdns->add_fake_printer(p.name, p.hostname, p.ip_address, p.port);
            }
            return mdns;
        });
    }
    ~FakeMdnsSource() {
        helix::ui::set_printer_rediscovery_source(nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(ConnFailedFixture, "Connection-failed prompt offers the printer's new address",
                 "[modal][connection][change_host][mdns][rediscover]") {
    ScopedGlobalClient client;
    SavedPrinter saved("192.0.2.1", "voron");
    FakeMdnsSource mdns;
    mdns.printers = {{"voron", "voron.local", "192.0.2.50", 7125}};

    helix::ui::show_connection_failed_modal("Connection Failed",
                                            "Unable to reach printer at 192.0.2.1:7125.");
    UpdateQueue::instance().drain();
    // The prompt waits for the browse, so it can carry what it found.
    CHECK(Modal::get_top() == nullptr);
    process_lvgl(helix::ui::kRediscoveryWindowMs + 100);
    UpdateQueue::instance().drain();

    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    CHECK(mdns.browses == 1);
    lv_obj_t* msg = lv_obj_find_by_name(dialog, "dialog_message");
    REQUIRE(msg != nullptr);
    CHECK(std::string(lv_label_get_text(msg)).find("192.0.2.50:7125") != std::string::npos);
    CHECK(UITest::button_text(dialog, "btn_primary").find("Use New Address") != std::string::npos);
    CHECK(UITest::button_text(dialog, "btn_secondary").find("Change Address") != std::string::npos);

    lv_obj_send_event(lv_obj_find_by_name(dialog, "btn_primary"), LV_EVENT_CLICKED, nullptr);
    UpdateQueue::instance().drain();
    CHECK(saved.cfg->get<std::string>(saved.host_key, "") == "192.0.2.50");
    CHECK(Modal::get_top() == nullptr);
}

TEST_CASE_METHOD(ConnFailedFixture,
                 "Connection-failed prompt offers nothing new without exactly one match",
                 "[modal][connection][change_host][mdns][rediscover]") {
    ScopedGlobalClient client;
    SavedPrinter saved("192.0.2.1", "voron");
    FakeMdnsSource mdns;
    mdns.printers = {{"voron", "voron.local", "192.0.2.50", 7125},
                     {"voron", "voron.local", "192.0.2.51", 7125}};

    helix::ui::show_connection_failed_modal("Connection Failed",
                                            "Unable to reach printer at 192.0.2.1:7125.");
    UpdateQueue::instance().drain();
    process_lvgl(helix::ui::kRediscoveryWindowMs + 100);
    UpdateQueue::instance().drain();

    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    CHECK(mdns.browses == 1);
    CHECK(UITest::button_text(dialog, "btn_primary").find("Reconnect") != std::string::npos);
    // A never-connected remote host keeps Change Address.
    lv_obj_t* secondary = lv_obj_find_by_name(dialog, "btn_secondary");
    REQUIRE(secondary != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(secondary));
    CHECK(UITest::button_text(dialog, "btn_secondary").find("Change Address") != std::string::npos);
    CHECK(saved.cfg->get<std::string>(saved.host_key, "") == "192.0.2.1");
}

TEST_CASE_METHOD(ConnFailedFixture, "A failure escalation browses once",
                 "[modal][connection][change_host][mdns][rediscover]") {
    ScopedGlobalClient client;
    SavedPrinter saved("192.0.2.1", "voron");
    FakeMdnsSource mdns;

    helix::ui::show_connection_failed_modal("Connection Failed", "Unable to reach printer.");
    helix::ui::show_connection_failed_modal("Connection Failed", "Unable to reach printer.");
    UpdateQueue::instance().drain();
    process_lvgl(helix::ui::kRediscoveryWindowMs + 100);
    UpdateQueue::instance().drain();
    CHECK(mdns.browses == 1);
    process_lvgl(3 * helix::ui::kRediscoveryWindowMs);
    CHECK(mdns.browses == 1);

    // One prompt: dismissing it leaves nothing behind.
    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    Modal::hide(dialog);
    UpdateQueue::instance().drain();
    process_lvgl(500);
    CHECK(Modal::get_top() == nullptr);
}

TEST_CASE_METHOD(ConnFailedFixture, "A browse outlived by the failure shows no prompt",
                 "[modal][connection][change_host][mdns][rediscover]") {
    ScopedGlobalClient client;
    SavedPrinter saved("192.0.2.1", "voron");
    FakeMdnsSource mdns;
    mdns.printers = {{"voron", "voron.local", "192.0.2.50", 7125}};
    Config* cfg = Config::get_instance();
    const std::string saved_active = helix::ConfigTestAccess::active_printer_id(*cfg);

    helix::ui::show_connection_failed_modal("Connection Failed", "Unable to reach printer.");
    UpdateQueue::instance().drain();
    SECTION("the printer reconnected meanwhile") {
        client.set_state(helix::ConnectionState::CONNECTED);
    }
    SECTION("the user switched printers meanwhile") {
        helix::ConfigTestAccess::active_printer_id(*cfg) = saved_active + "-other";
    }
    process_lvgl(helix::ui::kRediscoveryWindowMs + 100);
    UpdateQueue::instance().drain();
    helix::ConfigTestAccess::active_printer_id(*cfg) = saved_active;

    CHECK(mdns.browses == 1);
    CHECK(Modal::get_top() == nullptr);
}

TEST_CASE_METHOD(ConnFailedFixture, "Use New Address writes nothing after a printer switch",
                 "[modal][connection][change_host][mdns][rediscover]") {
    ScopedGlobalClient client;
    SavedPrinter saved("192.0.2.1", "voron");
    FakeMdnsSource mdns;
    mdns.printers = {{"voron", "voron.local", "192.0.2.50", 7125}};
    Config* cfg = Config::get_instance();
    const std::string saved_active = helix::ConfigTestAccess::active_printer_id(*cfg);

    helix::ui::show_connection_failed_modal("Connection Failed", "Unable to reach printer.");
    UpdateQueue::instance().drain();
    process_lvgl(helix::ui::kRediscoveryWindowMs + 100);
    UpdateQueue::instance().drain();
    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    REQUIRE(UITest::button_text(dialog, "btn_primary").find("Use New Address") !=
            std::string::npos);

    helix::ConfigTestAccess::active_printer_id(*cfg) = saved_active + "-other";
    lv_obj_send_event(lv_obj_find_by_name(dialog, "btn_primary"), LV_EVENT_CLICKED, nullptr);
    UpdateQueue::instance().drain();
    helix::ConfigTestAccess::active_printer_id(*cfg) = saved_active;

    CHECK(cfg->get<std::string>(saved.host_key, "") == "192.0.2.1");
}

TEST_CASE_METHOD(ConnFailedFixture, "The printer's hostname is saved only when it changes",
                 "[connection][mdns][rediscover]") {
    SavedPrinter saved("192.0.2.1", "");
    ScopedConfigWriteCounter writes;

    helix::remember_printer_hostname("voron");
    CHECK(saved.cfg->get<std::string>(saved.hostname_key, "") == "voron");
    CHECK(writes.writes() == 1);
    helix::remember_printer_hostname("voron");
    CHECK(writes.writes() == 1);
    helix::remember_printer_hostname("unknown");
    helix::remember_printer_hostname("");
    CHECK(writes.writes() == 1);
    helix::remember_printer_hostname("trident");
    CHECK(writes.writes() == 2);
}

TEST_CASE_METHOD(ConnFailedFixture, "A printer on this machine is never browsed for",
                 "[modal][connection][change_host][mdns][rediscover]") {
    ScopedGlobalClient client;
    SavedPrinter saved("127.0.0.1", "voron");
    FakeMdnsSource mdns;
    mdns.printers = {{"voron", "voron.local", "192.0.2.50", 7125}};

    helix::ui::show_connection_failed_modal("Connection Failed",
                                            "Moonraker is not responding at 127.0.0.1:7125.");
    UpdateQueue::instance().drain();
    REQUIRE(Modal::get_top() != nullptr);
    CHECK(mdns.browses == 0);
}
