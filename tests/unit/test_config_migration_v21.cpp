// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// v20 -> v21: toolhead_style and policy_u1 fan out to every printer, the scanner
// settings collapse to the active printer's copy, and console filters stay put.

#include "config.h"
#include "test_helpers/config_migration_fixture.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

class MigrationV21Fixture : public helix::test::ConfigMigrationFixture {
  protected:
    static std::string p(const char* printer, const std::string& leaf) {
        return std::string("/printers/") + printer + "/" + leaf;
    }
};

/// A v20 config with two printers, both carrying divergent scanner settings,
/// plus the mixed-map non-printer sibling that every printer iteration has to
/// skip.
json v20_two_printers() {
    return json{
        {"config_version", 20},
        {"active_printer_id", "voronv2"},
        {"appearance", {{"toolhead_style", 5}, {"show_widget_labels", true}}},
        {"detection", {{"enabled", false}, {"policy_u1", 1}}},
        {"console", {{"filter_temps", false}, {"filter_user_add", json::array({"prefix:KEEP"})}}},
        {"printers",
         {{"show_printer_switcher", true},
          {"voronv2",
           {{"moonraker_host", "192.168.1.112"},
            {"scanner",
             {{"usb_vendor_product", "1a2b:3c4d"},
              {"usb_device_name", "Active Scanner"},
              {"bt_address", "AA:BB:CC:DD:EE:FF"},
              {"keymap", "qwertz"}}}}},
          {"prusamk4",
           {{"moonraker_host", "192.168.1.113"},
            {"scanner",
             {{"usb_vendor_product", "9999:8888"},
              {"usb_device_name", "Inactive Scanner"},
              {"keymap", "azerty"}}}}}}}};
}

} // namespace

TEST_CASE_METHOD(MigrationV21Fixture,
                 "Config migration v21: re-scopes all four settings from a v20 config",
                 "[config][migration]") {
    write_and_init(v20_two_printers());

    REQUIRE(config.get<int>("/config_version") == kCurrentConfigVersion);

    // 1. toolhead_style copied to EVERY printer, root key retired.
    CHECK(config.get<int>(p("voronv2", "appearance/toolhead_style"), -1) == 5);
    CHECK(config.get<int>(p("prusamk4", "appearance/toolhead_style"), -1) == 5);
    CHECK_FALSE(config.exists("/appearance/toolhead_style"));
    // The sibling that did NOT change scope is still at the root.
    CHECK(config.get<bool>("/appearance/show_widget_labels", false) == true);

    // 2. policy_u1 copied to EVERY printer, root key retired; the master
    //    toggle beside it deliberately stays global.
    CHECK(config.get<int>(p("voronv2", "detection/policy_u1"), -1) == 1);
    CHECK(config.get<int>(p("prusamk4", "detection/policy_u1"), -1) == 1);
    CHECK_FALSE(config.exists("/detection/policy_u1"));
    CHECK(config.get<bool>("/detection/enabled", true) == false);

    // 3. Scanner lifted from the ACTIVE printer; both printer nodes dropped.
    CHECK(config.get<std::string>("/scanner/usb_vendor_product", "") == "1a2b:3c4d");
    CHECK(config.get<std::string>("/scanner/usb_device_name", "") == "Active Scanner");
    CHECK(config.get<std::string>("/scanner/bt_address", "") == "AA:BB:CC:DD:EE:FF");
    CHECK(config.get<std::string>("/scanner/keymap", "") == "qwertz");
    CHECK_FALSE(config.exists(p("voronv2", "scanner")));
    CHECK_FALSE(config.exists(p("prusamk4", "scanner")));

    // 4. Console user filters are untouched — they became the global layer.
    const std::vector<std::string> kept_filters{"prefix:KEEP"};
    CHECK(config.get<std::vector<std::string>>("/console/filter_user_add", {}) == kept_filters);
    CHECK_FALSE(config.exists(p("voronv2", "console/filter_user_add")));
    CHECK(config.get<bool>("/console/filter_temps", true) == false);

    // Unrelated per-printer data survived the rewrite of those nodes.
    CHECK(config.get<std::string>(p("voronv2", "moonraker_host"), "") == "192.168.1.112");
    CHECK(config.get<std::string>(p("prusamk4", "moonraker_host"), "") == "192.168.1.113");
}

// Migrations run before init() resolves the active printer, so a dangling id
// falls back to the first printer object, never to show_printer_switcher.
TEST_CASE_METHOD(MigrationV21Fixture,
                 "Config migration v21: only one printer's scanner values are taken",
                 "[config][migration]") {
    json v20 = v20_two_printers();
    v20["active_printer_id"] = GENERATE(as<std::string>{}, "prusamk4", "deleted-printer");
    CAPTURE(v20["active_printer_id"].dump());
    write_and_init(v20);

    CHECK(config.get<std::string>("/scanner/usb_vendor_product", "") == "9999:8888");
    CHECK(config.get<std::string>("/scanner/usb_device_name", "") == "Inactive Scanner");
    CHECK(config.get<std::string>("/scanner/keymap", "") == "azerty");
    // prusamk4 has no bt_address, and the other printer's must not fill in.
    CHECK_FALSE(config.exists("/scanner/bt_address"));
    CHECK_FALSE(config.exists(p("voronv2", "scanner")));
    CHECK_FALSE(config.exists(p("prusamk4", "scanner")));
    CHECK(config.get<bool>("/printers/show_printer_switcher", false) == true);
}

TEST_CASE_METHOD(MigrationV21Fixture,
                 "Config migration v21: a printers map holding ONLY non-printer keys keeps the "
                 "root values",
                 "[config][migration]") {
    // The shipped settings.json.template shape. With no printer to fan out
    // into, deleting the root key would destroy the setting with nothing put in
    // its place, so it has to stay for a later boot to migrate.
    json v20 = {{"config_version", 20},
                {"active_printer_id", ""},
                {"appearance", {{"toolhead_style", 3}}},
                {"detection", {{"policy_u1", 0}}},
                {"printers", {{"show_printer_switcher", false}}}};
    REQUIRE_NOTHROW(write_and_init(v20));

    CHECK(config.get<int>("/appearance/toolhead_style", -1) == 3);
    CHECK(config.get<int>("/detection/policy_u1", -1) == 0);
    CHECK_FALSE(config.exists("/scanner/keymap"));
}

TEST_CASE_METHOD(MigrationV21Fixture,
                 "Config migration v21: an existing per-printer value is never overwritten",
                 "[config][migration]") {
    // Downgrade-then-upgrade, or a hand-edited config: the printer already has
    // its own toolhead style. The root value must not stomp it, while printers
    // without one still get the copy.
    json v20 = {{"config_version", 20},
                {"active_printer_id", "voronv2"},
                {"appearance", {{"toolhead_style", 5}}},
                {"printers",
                 {{"voronv2", {{"appearance", {{"toolhead_style", 2}}}}},
                  {"prusamk4", {{"moonraker_host", "192.168.1.113"}}}}}};
    write_and_init(v20);

    CHECK(config.get<int>(p("voronv2", "appearance/toolhead_style"), -1) == 2);
    CHECK(config.get<int>(p("prusamk4", "appearance/toolhead_style"), -1) == 5);
    CHECK_FALSE(config.exists("/appearance/toolhead_style"));
}

// A migration that throws leaves the config unstamped and retries every boot.
TEST_CASE_METHOD(MigrationV21Fixture,
                 "Config migration v21: survives missing keys, null leaves and wrong types",
                 "[config][migration]") {
    SECTION("no usable printers map") {
        const bool absent = GENERATE(true, false);
        CAPTURE(absent);
        json v20 = {{"config_version", 20},
                    {"active_printer_id", "voronv2"},
                    {"appearance", {{"toolhead_style", 4}}}};
        if (!absent) {
            v20["printers"] = json::array({"voronv2"});
        }
        REQUIRE_NOTHROW(write_and_init(v20));
        CHECK(config.get<int>("/config_version") == kCurrentConfigVersion);
        if (absent) {
            // Nothing to fan out into, so the root value is kept for a later boot.
            CHECK(config.get<int>("/appearance/toolhead_style", -1) == 4);
        }
    }

    SECTION("null leaves where values are expected") {
        json v20 = {{"config_version", 20},
                    {"active_printer_id", "voronv2"},
                    {"appearance", {{"toolhead_style", nullptr}}},
                    {"detection", {{"policy_u1", nullptr}}},
                    {"printers", {{"voronv2", {{"scanner", {{"keymap", nullptr}}}}}}}};
        REQUIRE_NOTHROW(write_and_init(v20));
        CHECK(config.get<int>("/config_version") == kCurrentConfigVersion);
        // A null is absent: nothing is copied and no null is propagated.
        CHECK_FALSE(config.exists(p("voronv2", "appearance/toolhead_style")));
        CHECK_FALSE(config.exists("/scanner/keymap"));
    }

    SECTION("wrong-typed nodes where objects are expected") {
        json v20 = {{"config_version", 20},
                    {"active_printer_id", "voronv2"},
                    {"appearance", "not-an-object"},
                    {"detection", 42},
                    {"printers", {{"voronv2", {{"scanner", "not-an-object"}}}}}};
        REQUIRE_NOTHROW(write_and_init(v20));
        CHECK(config.get<int>("/config_version") == kCurrentConfigVersion);
        CHECK_FALSE(config.exists(p("voronv2", "scanner")));
    }
}
