// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "../test_fixtures.h"
#include "../test_helpers/plugin_host_test_support.h"
#include "connection_state.h"
#include "plugin_host.h"

#include <filesystem>
#include <fstream>

#include "../catch_amalgamated.hpp"

using Catch::Approx;
using namespace helix::plugin;
using namespace helix::plugin::test;

namespace {

/// Where this process's HostRig puts the plugin's store.
std::string store_path() {
    return host_root().file("plugin-data/maintenance-meter.json");
}

/// Printer subjects are global and the store is a file, so each case starts
/// from an idle, connected printer and no store, and leaves no store behind.
class MeterFx : public XMLTestFixture {
  public:
    MeterFx() {
        std::filesystem::remove(store_path());
        printer_state("standby");
        connection(helix::ConnectionState::CONNECTED);
    }
    ~MeterFx() override {
        drain();
        std::filesystem::remove(store_path());
    }

    static void printer_state(const char* state) {
        lv_subject_set_string(lv_xml_get_subject(nullptr, "print_state"), state);
        drain();
    }
    static void connection(helix::ConnectionState state) {
        lv_subject_set_int(lv_xml_get_subject(nullptr, "printer_connection_state"),
                           static_cast<int>(state));
        drain();
    }
    static std::string str(const char* name) {
        return lv_subject_get_string(lv_xml_get_subject(nullptr, name));
    }

    static void seed_store(const json& state) {
        std::filesystem::create_directories(std::filesystem::path(store_path()).parent_path());
        std::ofstream(store_path()) << json{{"state", state}}.dump();
    }
    static json stored_state() {
        std::ifstream in(store_path());
        if (!in)
            return json();
        return json::parse(in, nullptr, false)["state"];
    }

    /// `n` accrual ticks of virtual time (the plugin ticks once a minute).
    void minutes(int n) {
        for (int i = 0; i < n; ++i) {
            lv_tick_inc(60 * 1000);
            lv_timer_handler_safe();
        }
    }
};

json meter_block(const json& settings = json::object()) {
    json block = enabled("maintenance-meter", {"storage"});
    block["settings"]["maintenance-meter"] = settings;
    return block;
}

json meters(double filter_used, json extra = json::object()) {
    json m = {{"filter", {{"used", filter_used}}}};
    for (auto& [k, v] : extra.items())
        m[k] = v;
    return m;
}

} // namespace

TEST_CASE_METHOD(MeterFx, "a hand-edited store loads with defaults and never faults",
                 "[plugin][example]") {
    seed_store({{"total_h", "lots"},
                {"meters",
                 {{"filter", {{"used", "x"}, {"reset_at", "never"}, {"notified", "yes"}}},
                  {"nozzle", {{"used", -5}, {"reset_at", true}}},
                  {"rails", {{"used", 12.0}, {"reset_at", 1e300}}}}}});
    HostRig rig(meter_block());
    rig.host->load_from("examples/plugins");

    REQUIRE(rig.info("maintenance-meter"));
    CHECK(rig.info("maintenance-meter")->status == PluginStatus::Loaded);
    CHECK(str("maintenance-meter__total_line") == "Total print time on this screen: 0h");
    CHECK(str("maintenance-meter__m1_line") == "0h / 200h");
    CHECK(str("maintenance-meter__m1_note") == "100% left");
    CHECK(str("maintenance-meter__m2_line") == "0h / 500h");
    CHECK(str("maintenance-meter__m2_note") == "100% left");
    CHECK(str("maintenance-meter__m3_line") == "12h / 300h"); // the valid field survives
    CHECK(str("maintenance-meter__m3_note") == "96% left");
}

TEST_CASE_METHOD(MeterFx, "hours accrue each minute of printing and persist", "[plugin][example]") {
    seed_store({{"total_h", 10.4}, {"meters", meters(5.0)}});
    printer_state("printing");
    HostRig rig(meter_block());
    rig.host->load_from("examples/plugins");
    CHECK(str("maintenance-meter__total_line") == "Total print time on this screen: 10h");

    minutes(12); // 12 minutes = 0.2 h: 10.6 rounds to 11
    CHECK(str("maintenance-meter__total_line") == "Total print time on this screen: 11h");

    process_lvgl(1000); // the store write rides a short debounce
    const json saved = stored_state();
    REQUIRE(saved.is_object());
    CHECK(saved["total_h"].get<double>() == Approx(10.4 + 12.0 / 60).margin(1e-6));
    CHECK(saved["meters"]["filter"]["used"].get<double>() == Approx(5.0 + 12.0 / 60).margin(1e-6));
}

TEST_CASE_METHOD(MeterFx, "nothing accrues while the printer is not printing",
                 "[plugin][example]") {
    seed_store({{"total_h", 10.4}, {"meters", meters(5.0)}});
    HostRig rig(meter_block());
    rig.host->load_from("examples/plugins");
    for (const char* state : {"standby", "paused", "complete", "cancelled", "error"}) {
        CAPTURE(state);
        printer_state(state);
        minutes(12);
    }
    CHECK(str("maintenance-meter__total_line") == "Total print time on this screen: 10h");

    printer_state("printing");
    minutes(12);
    CHECK(str("maintenance-meter__total_line") == "Total print time on this screen: 11h");
    printer_state("paused");
    minutes(30);
    CHECK(str("maintenance-meter__total_line") == "Total print time on this screen: 11h");
}

#endif // HELIX_HAS_PLUGINS
