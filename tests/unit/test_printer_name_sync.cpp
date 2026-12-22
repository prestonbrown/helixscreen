// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_printer_name_sync.cpp
 * @brief Unit tests for PrinterNameSync — name resolution and DB write-back
 *
 * Covers all branches of PrinterNameSync::resolve():
 *   - Local config already set → no DB reads
 *   - Mainsail has name → seeds from Mainsail
 *   - Mainsail missing, Fluidd has name → seeds from Fluidd
 *   - Both DBs empty, hostname available → seeds from hostname
 *   - Everything empty → no change
 *   - "unknown" hostname treated as empty
 *   - write_back() with null/empty args is safe
 *   - resolve() with null API falls back to hostname
 *
 * The resolve() implementation captures the passed-in api pointer in all lambda
 * callbacks, so every branch is fully testable with MoonrakerAPIMock.
 */

#include "../test_helpers/config_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_name_sync.h"
#include "printer_state.h"
#include "wizard_config_paths.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

// Test Fixture

class PrinterNameSyncFixture {
  public:
    PrinterNameSyncFixture() : client_(MoonrakerClientMock::PrinterType::VORON_24) {
        lv_init_safe();
        state_.init_subjects(false);
        api_ = std::make_unique<MoonrakerAPIMock>(client_, state_);

        // Ensure Config singleton exists and clear printer name before each test
        config_ = Config::get_instance();
        clear_name();
    }

    ~PrinterNameSyncFixture() {
        // Drain any remaining callbacks to avoid cross-test pollution
        UpdateQueue::instance().drain_until_empty();
        clear_name();
    }

    void clear_name() {
        if (config_) {
            config_->set<std::string>(config_->df() + wizard::PRINTER_NAME, "");
        }
    }

    std::string get_name() {
        if (!config_)
            return "";
        return config_->get<std::string>(config_->df() + wizard::PRINTER_NAME, "");
    }

    void drain() {
        UpdateQueue::instance().drain_until_empty();
    }

  protected:
    MoonrakerClientMock client_;
    PrinterState state_;
    std::unique_ptr<MoonrakerAPIMock> api_;
    Config* config_ = nullptr;
};

// Tests

TEST_CASE_METHOD(PrinterNameSyncFixture,
                 "resolve: saved name, then Mainsail, then Fluidd, then hostname", "[name-sync]") {
    struct Row {
        const char* name;
        const char* saved;
        const char* mainsail; ///< nullptr: the key is absent
        const char* fluidd;
        const char* hostname;
        bool has_api;
        const char* expected;
    };
    const Row rows[] = {
        {"a saved name wins", "My Local Printer", "Unused", nullptr, "h.local", true,
         "My Local Printer"},
        {"Mainsail", "", "Mainsail Printer", nullptr, "h.local", true, "Mainsail Printer"},
        {"Fluidd", "", nullptr, "Fluidd Printer", "h.local", true, "Fluidd Printer"},
        {"an empty Mainsail name falls through", "", "", "Workshop Printer", "h.local", true,
         "Workshop Printer"},
        {"hostname", "", nullptr, nullptr, "printer-hostname", true, "printer-hostname"},
        {"nothing", "", nullptr, nullptr, "", true, ""},
        {"'unknown' is no hostname", "", nullptr, nullptr, "unknown", true, ""},
        {"no API: hostname", "", nullptr, nullptr, "my-printer", false, "my-printer"},
        {"no API, 'unknown'", "", nullptr, nullptr, "unknown", false, ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
        MoonrakerAPIMock api(client, state_);
        config_->set<std::string>(config_->df() + wizard::PRINTER_NAME, row.saved);
        if (row.mainsail) {
            client.mock_db_set("mainsail", "general.printername", std::string(row.mainsail));
        }
        if (row.fluidd) {
            client.mock_db_set("fluidd", "general.instanceName", std::string(row.fluidd));
        }

        PrinterNameSync::resolve(row.has_api ? &api : nullptr, row.hostname);
        drain();

        CHECK(get_name() == row.expected);
    }
}

TEST_CASE_METHOD(PrinterNameSyncFixture, "write_back: writes to both Mainsail and Fluidd",
                 "[name-sync]") {
    PrinterNameSync::write_back(api_.get(), "My New Printer");

    // Mock post_item stores values — verify both namespaces were written
    nlohmann::json mainsail_val;
    bool mainsail_found = false;
    api_->database_get_item(
        "mainsail", "general.printername",
        [&](const nlohmann::json& v) {
            mainsail_val = v;
            mainsail_found = true;
        },
        nullptr);
    REQUIRE(mainsail_found);
    REQUIRE(mainsail_val == "My New Printer");

    nlohmann::json fluidd_val;
    bool fluidd_found = false;
    api_->database_get_item(
        "fluidd", "general.instanceName",
        [&](const nlohmann::json& v) {
            fluidd_val = v;
            fluidd_found = true;
        },
        nullptr);
    REQUIRE(fluidd_found);
    REQUIRE(fluidd_val == "My New Printer");
}

TEST_CASE_METHOD(PrinterNameSyncFixture,
                 "resolve: a name that lands after a switch goes to the printer it was asked for",
                 "[name-sync][multi-printer]") {
    const nlohmann::json saved_data = ConfigTestAccess::data(*config_);
    const std::string saved_active = ConfigTestAccess::active_printer_id(*config_);
    config_->add_printer("name-a", nlohmann::json::object());
    config_->add_printer("name-b", nlohmann::json::object());
    REQUIRE(config_->set_active_printer("name-a"));
    get_printer_state().init_subjects(false);

    client_.mock_db_set("mainsail", "general.printername", std::string("Printer A"));
    PrinterNameSync::resolve(api_.get(), "a.local");

    // The switch lands before the queued name does.
    REQUIRE(config_->set_active_printer("name-b"));
    get_printer_state().set_active_printer_name("Printer B");
    drain();

    CHECK(config_->get<std::string>("/printers/name-a/" + std::string(wizard::PRINTER_NAME), "") ==
          "Printer A");
    CHECK(config_->get<std::string>("/printers/name-b/" + std::string(wizard::PRINTER_NAME), "")
              .empty());
    CHECK(std::string(lv_subject_get_string(
              get_printer_state().get_active_printer_name_subject())) == "Printer B");

    ConfigTestAccess::data(*config_) = saved_data;
    ConfigTestAccess::active_printer_id(*config_) = saved_active;
}

TEST_CASE_METHOD(PrinterNameSyncFixture,
                 "resolve: a name that lands after its printer was deleted does not bring it back",
                 "[name-sync][multi-printer]") {
    const nlohmann::json saved_data = ConfigTestAccess::data(*config_);
    const std::string saved_active = ConfigTestAccess::active_printer_id(*config_);
    config_->add_printer("gone-a", nlohmann::json::object());
    config_->add_printer("kept-b", nlohmann::json::object());
    REQUIRE(config_->set_active_printer("gone-a"));

    client_.mock_db_set("mainsail", "general.printername", std::string("Printer A"));
    PrinterNameSync::resolve(api_.get(), "a.local");
    config_->remove_printer("gone-a");
    drain();

    CHECK_FALSE(config_->exists("/printers/gone-a"));

    ConfigTestAccess::data(*config_) = saved_data;
    ConfigTestAccess::active_printer_id(*config_) = saved_active;
}

TEST_CASE_METHOD(PrinterNameSyncFixture, "resolve: a lost connection does not seed the hostname",
                 "[name-sync][multi-printer]") {
    client_.fail_next("server.database.get_item",
                      MoonrakerError::connection_lost("server.database.get_item"));

    PrinterNameSync::resolve(api_.get(), "printer-hostname");
    drain();

    CHECK(get_name().empty());
}
