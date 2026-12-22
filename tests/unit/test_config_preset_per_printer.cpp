// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The preset marker is per printer (#1162). Config::init() lifts a root-level one into
// the active printer at any config_version: the installer writes the root key with
// setdefault() on --update too.

#include "../helix_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "config.h"
#include "test_helpers/config_migration_fixture.h"

#include <fstream>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

class TwoPrinterPresetFixture : public HelixTestFixture {
  protected:
    Config config;

    TwoPrinterPresetFixture() {
        ConfigTestAccess::data(config) = {{"config_version", kCurrentConfigVersion},
                                          {"active_printer_id", "printer-a"},
                                          {"printers",
                                           {{"printer-a", {{"moonraker_host", "192.168.1.10"}}},
                                            {"printer-b", {{"moonraker_host", "192.168.1.11"}}}}}};
        ConfigTestAccess::active_printer_id(config) = "printer-a";
    }
};

TEST_CASE_METHOD(TwoPrinterPresetFixture, "Config: two printers keep independent presets",
                 "[config][preset][multi-printer]") {
    config.set_preset("ad5m");
    REQUIRE(config.has_preset());
    REQUIRE(config.get_preset() == "ad5m");

    // Adding/configuring a second printer must not inherit — or clobber — the
    // first one's marker. Root-level storage did both.
    REQUIRE(config.set_active_printer("printer-b"));
    CHECK_FALSE(config.has_preset());
    CHECK(config.get_preset().empty());

    config.set_preset("qidi_q2");
    CHECK(config.get_preset() == "qidi_q2");

    REQUIRE(config.set_active_printer("printer-a"));
    CHECK(config.get_preset() == "ad5m");

    // Both markers land under their own printer, and nothing is left at the root.
    CHECK(config.get<std::string>("/printers/printer-a/preset", "") == "ad5m");
    CHECK(config.get<std::string>("/printers/printer-b/preset", "") == "qidi_q2");
    CHECK_FALSE(ConfigTestAccess::data(config).contains("preset"));
}

TEST_CASE_METHOD(TwoPrinterPresetFixture, "Config::clear_preset also drops a legacy root marker",
                 "[config][preset][multi-printer]") {
    // Application::reset_wizard_state() calls clear_preset() so a wrong
    // install-time seed is recoverable. If a root marker survived, the next
    // boot's lift_root_preset() would put the preset straight back.
    ConfigTestAccess::data(config)["preset"] = "ad5x";
    config.set_preset("ad5m");

    config.clear_preset();

    CHECK_FALSE(config.has_preset());
    CHECK_FALSE(ConfigTestAccess::data(config).contains("preset"));
}

class RootPresetLiftFixture : public HelixTestFixture, public helix::test::ConfigMigrationFixture {
  protected:
    json read_back() const {
        return json::parse(std::ifstream(config_path));
    }

    // Two printers, "printer-b" active, plus whatever extra root keys are given.
    static json two_printers(const json& extra_root, const json& printer_b_extra = json::object()) {
        json printer_b = {{"moonraker_host", "192.168.1.11"}, {"wizard_completed", true}};
        printer_b.update(printer_b_extra);
        json c = {{"config_version", kCurrentConfigVersion},
                  {"active_printer_id", "printer-b"},
                  {"printers",
                   {{"printer-a", {{"moonraker_host", "192.168.1.10"}, {"preset", "ad5m"}}},
                    {"printer-b", printer_b}}}};
        c.update(extra_root);
        return c;
    }
};

TEST_CASE_METHOD(RootPresetLiftFixture,
                 "Config: legacy root preset lifts into the active printer only",
                 "[config][preset][multi-printer][migration]") {
    // config_version is already current: this is the installer --update shape,
    // which no `version < N` gate would ever reach.
    write_and_init(two_printers({{"preset", "qidi_q2"}}));

    // Active printer (b) gains the lifted marker...
    CHECK(config.get_active_printer_id() == "printer-b");
    CHECK(config.has_preset());
    CHECK(config.get_preset() == "qidi_q2");

    // ...printer-a keeps its own, unchanged.
    REQUIRE(config.set_active_printer("printer-a"));
    CHECK(config.get_preset() == "ad5m");

    // The root key is gone, in memory and on disk. Leaving it would let a
    // subsequent clear_preset() be silently undone by the next boot's lift.
    CHECK_FALSE(ConfigTestAccess::data(config).contains("preset"));
    json on_disk = read_back();
    CHECK_FALSE(on_disk.contains("preset"));
    CHECK(on_disk["printers"]["printer-b"]["preset"] == "qidi_q2");
    CHECK(on_disk["printers"]["printer-a"]["preset"] == "ad5m");
}

TEST_CASE_METHOD(RootPresetLiftFixture,
                 "Config: lift never overwrites a preset the printer already has",
                 "[config][preset][multi-printer][migration]") {
    // A stale root marker (installer setdefault after the user configured this
    // printer) must lose to the per-printer value, not clobber it.
    write_and_init(two_printers({{"preset", "ad5x"}}, {{"preset", "qidi_q2"}}));

    CHECK(config.get_preset() == "qidi_q2");
    CHECK_FALSE(ConfigTestAccess::data(config).contains("preset"));
}

} // namespace
