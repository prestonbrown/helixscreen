// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../helix_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/toast_log.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "detection_manager.h"
#include "detection_source_table.h"
#include "moonraker_client_mock.h"
#include "non_filament_pause.h"
#include "settings_manager.h"
#include "u1_stock_detection_source.h"

#include "../catch_amalgamated.hpp"

using namespace helix::detection;
using helix::Config;
using helix::ConfigTestAccess;
using helix::SettingsManager;
using json = nlohmann::json;
namespace {
struct StubSource : DetectionSource {
    std::string id() const override {
        return "stub";
    }
    bool available() const override {
        return avail;
    }
    void set_callback(Callback cb) override {
        saved = std::move(cb);
    }
    void fire(const DetectionEvent& e) {
        if (saved)
            saved(e);
    }
    bool avail = true;
    bool tuneable = false; ///< returned by can_tune()
    int tune_calls = 0;
    bool can_tune() const override {
        return tuneable;
    }
    void tune() override {
        ++tune_calls;
    }
    std::optional<DetectionPreference> pref; ///< returned by printer_preference()
    std::optional<DetectionPreference> printer_preference() const override {
        return pref;
    }
    bool explains = false; ///< returned by explains_current_pause()
    bool explains_current_pause() const override {
        return explains;
    }
    bool bed = false; ///< returned by has_bed_check()
    bool has_bed_check() const override {
        return bed;
    }
    std::vector<std::vector<std::string>> listed; ///< every on_objects_listed() call
    void on_objects_listed(const std::vector<std::string>& objects) override {
        listed.push_back(objects);
    }
    BedCheckSetCallback pending_set; ///< the last switch, held until a test answers it
    void set_bed_check(bool, BedCheckSetCallback done) override {
        pending_set = std::move(done);
    }
    Callback saved;
};
} // namespace

TEST_CASE_METHOD(HelixTestFixture,
                 "DetectionManager presents under Defer and only a dirty bed "
                 "under Off",
                 "[detection][manager][bed_check]") {
    auto& m = DetectionManager::instance();
    m.reset_for_test();
    auto stub = std::make_unique<StubSource>();
    auto* raw = stub.get();
    m.register_source(std::move(stub));
    std::vector<std::pair<DetectionKind, DetectionPolicy>> presented;
    m.set_presenter(
        [&](const DetectionEvent& e, DetectionPolicy p) { presented.emplace_back(e.kind, p); });
    struct Row {
        DetectionPolicy policy;
        DetectionKind kind;
        bool shown;
    };
    const Row rows[] = {
        {DetectionPolicy::DeferToSource, DetectionKind::Spaghetti, true},
        {DetectionPolicy::Off, DetectionKind::Spaghetti, false},
        {DetectionPolicy::Off, DetectionKind::DirtyBed, true},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.policy), static_cast<int>(row.kind));
        presented.clear();
        m.set_policy("stub", row.policy);
        DetectionEvent e;
        e.source_id = "stub";
        e.kind = row.kind;
        raw->fire(e);
        REQUIRE(presented.size() == (row.shown ? 1u : 0u));
        if (row.shown) {
            CHECK(presented[0] == std::make_pair(row.kind, row.policy));
        }
    }
    m.reset_for_test();
}

TEST_CASE_METHOD(HelixTestFixture, "DetectionManager tune_source dispatches, gated on can_tune",
                 "[detection][manager]") {
    auto& m = DetectionManager::instance();
    m.reset_for_test();

    SECTION("a source that cannot tune is not asked") {
        auto stub = std::make_unique<StubSource>();
        auto* raw = stub.get();
        m.register_source(std::move(stub));
        m.tune_source("stub");
        CHECK(raw->tune_calls == 0);
    }

    SECTION("an unknown id dispatches nothing") {
        auto stub = std::make_unique<StubSource>();
        auto* raw = stub.get();
        stub->tuneable = true;
        m.register_source(std::move(stub));
        m.tune_source("nobody");
        CHECK(raw->tune_calls == 0);
    }

    SECTION("the U1 source sends its own tuning macro") {
        MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
        set_moonraker_client(&client);
        m.register_source(std::make_unique<U1StockSource>(nullptr));
        m.tune_source(U1StockSource::kSourceId);
        set_moonraker_client(nullptr);
        REQUIRE(client.last_send_method() == "printer.gcode.script");
        CHECK(client.last_send_script() == "DEFECT_DETECTION_CONFIG NOODLE_SENSITIVITY=low");
    }
}

TEST_CASE_METHOD(HelixTestFixture, "DetectionManager U1 capability follows the objects list",
                 "[detection][manager]") {
    auto& m = DetectionManager::instance();
    m.reset_for_test();
    // The capability flag needs no PrinterState.
    auto u1 = std::make_unique<U1StockSource>(nullptr);
    auto* raw = u1.get();
    m.register_source(std::move(u1));
    CHECK_FALSE(raw->available());
    CHECK(lv_subject_get_int(m.subject_detection_available()) == 0);

    struct Row {
        json objects;
        bool capable;
    };
    const Row rows[] = {
        {json::array({"gcode_move", "toolhead"}), false},
        {json::array({"gcode_move", "defect_detection", "toolhead"}), true},
        {json::array({"gcode_move"}), false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.objects.dump());
        CHECK(m.apply_objects_list_for_test(row.objects) == row.capable);
        CHECK(raw->available() == row.capable);
        CHECK(lv_subject_get_int(m.subject_detection_available()) == (row.capable ? 1 : 0));
        // The U1's firmware pauses by itself, so the pause setting never applies.
        CHECK(lv_subject_get_int(m.subject_detection_pause_applicable()) == 0);
    }
}

TEST_CASE_METHOD(HelixTestFixture, "DetectionManager hands every source the objects list",
                 "[detection][manager]") {
    auto& m = DetectionManager::instance();
    m.reset_for_test();
    auto stub = std::make_unique<StubSource>();
    auto* raw = stub.get();
    m.register_source(std::move(stub));

    // Non-string entries are not object names and are dropped.
    m.apply_objects_list_for_test(json::array({"gcode_move", 7, "toolhead"}));
    REQUIRE(raw->listed.size() == 1);
    CHECK(raw->listed[0] == std::vector<std::string>{"gcode_move", "toolhead"});

    // A malformed answer still reaches the source, as an empty list.
    m.apply_objects_list_for_test(json::object());
    REQUIRE(raw->listed.size() == 2);
    CHECK(raw->listed[1].empty());
}

namespace {
/// SettingsManager subjects persist across tests in this binary while the
/// Config sandbox resets, so rebuild them from Config the way
/// test_k2_stock_detection_source.cpp does and restore known values at the end
/// of each case.
struct DetectionSettingsGuard {
    DetectionSettingsGuard() {
        ConfigTestAccess::data(*Config::get_instance()).erase("detection");
        SettingsManager::instance().deinit_subjects();
        SettingsManager::instance().init_subjects();
    }
    ~DetectionSettingsGuard() {
        SettingsManager::instance().set_detection_enabled(true);
        SettingsManager::instance().set_detection_pause_on_detect(true);
    }
};
} // namespace

TEST_CASE_METHOD(HelixTestFixture, "DetectionManager seeds detection settings once",
                 "[detection][manager]") {
    auto& m = DetectionManager::instance();
    auto& sm = SettingsManager::instance();
    struct Row {
        const char* name;
        bool available;
        bool printer_prefers_off;
        bool already_seeded;
        bool enabled_and_pause;
        bool seeded;
    };
    const Row rows[] = {
        {"a capable source's preference is copied", true, true, false, false, true},
        {"no stored preference keeps the defaults", true, false, false, true, true},
        {"once seeded, never again", true, true, true, true, true},
        {"no capable source", false, true, false, true, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        DetectionSettingsGuard guard;
        m.reset_for_test();
        REQUIRE_FALSE(sm.is_detection_seeded());
        if (row.already_seeded) {
            sm.mark_detection_seeded();
        }
        auto stub = std::make_unique<StubSource>();
        stub->avail = row.available;
        if (row.printer_prefers_off) {
            stub->pref = DetectionPreference{false, false};
        }
        m.register_source(std::move(stub));
        CHECK(sm.get_detection_enabled() == row.enabled_and_pause);
        CHECK(sm.get_detection_pause_on_detect() == row.enabled_and_pause);
        CHECK(sm.is_detection_seeded() == row.seeded);
    }
}

TEST_CASE_METHOD(HelixTestFixture, "DetectionManager response_for combines policy and settings",
                 "[detection][manager]") {
    DetectionSettingsGuard guard;
    auto& m = DetectionManager::instance();
    auto& sm = SettingsManager::instance();
    sm.set_detection_enabled(true);
    sm.set_detection_pause_on_detect(true);

    CHECK(m.response_for(DetectionPolicy::DeferToSource) == DetectionResponse::PauseAndRespond);
    CHECK(m.response_for(DetectionPolicy::NotifyOnly) == DetectionResponse::WarnOnly);
    CHECK(m.response_for(DetectionPolicy::Off) == DetectionResponse::Suppressed);

    // Pause-on-detect off means warn only, whichever source reported and
    // whether or not the printer paused itself.
    sm.set_detection_pause_on_detect(false);
    CHECK(m.response_for(DetectionPolicy::DeferToSource) == DetectionResponse::WarnOnly);

    sm.set_detection_enabled(false);
    CHECK(m.response_for(DetectionPolicy::DeferToSource) == DetectionResponse::Suppressed);
    CHECK(m.response_for(DetectionPolicy::NotifyOnly) == DetectionResponse::Suppressed);
}

namespace {
void drain() {
    helix::ui::UpdateQueue::instance().drain_until_empty();
}
} // namespace

TEST_CASE_METHOD(HelixTestFixture, "DetectionManager bed check follows the printer",
                 "[detection][manager][bed_check]") {
    auto& m = DetectionManager::instance();
    m.reset_for_test();
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::SNAPMAKER_U1);
    set_moonraker_client(&client);
    m.register_source(std::make_unique<U1StockSource>(nullptr));
    lv_subject_t* available = m.subject_bed_check_available();
    lv_subject_t* enabled = m.subject_bed_check_enabled();

    SECTION("no defect_detection object: no row, and the switch sends nothing") {
        m.apply_objects_list_for_test(json::array({"gcode_move"}));
        CHECK(lv_subject_get_int(available) == 0);
        client.clear_gcode_script_history();
        CHECK_FALSE(m.set_bed_check_enabled(false));
        CHECK(client.gcode_script_history().empty());
    }

    SECTION("the row reads the printer's value, not a default") {
        m.apply_objects_list_for_test(json::array({"defect_detection"}));
        REQUIRE(lv_subject_get_int(available) == 1);
        // Turned off at the printer, behind HelixScreen's back.
        client.gcode_script("DEFECT_DETECTION_CONFIG CLEAN_BED_ENABLE=0");
        REQUIRE(lv_subject_get_int(enabled) == 1);
        m.refresh_bed_check();
        drain();
        CHECK(lv_subject_get_int(enabled) == 0);

        client.gcode_script("DEFECT_DETECTION_CONFIG CLEAN_BED_ENABLE=1");
        m.refresh_bed_check();
        drain();
        CHECK(lv_subject_get_int(enabled) == 1);
        CHECK(lv_subject_get_int(m.subject_bed_check_switchable()) == 1);
    }

    SECTION("the module switched off as a whole reads off, and the row cannot switch it") {
        m.apply_objects_list_for_test(json::array({"defect_detection"}));
        client.gcode_script("DEFECT_DETECTION_CONFIG MAIN_ENABLE=0");
        m.refresh_bed_check();
        drain();
        // clean_bed.enable is still true, but nothing runs it.
        CHECK(lv_subject_get_int(enabled) == 0);
        CHECK(lv_subject_get_int(m.subject_bed_check_switchable()) == 0);
    }

    SECTION("the switch sends CLEAN_BED_ENABLE and the subject follows") {
        m.apply_objects_list_for_test(json::array({"defect_detection"}));
        CHECK(m.set_bed_check_enabled(false));
        drain();
        CHECK(client.last_send_script() == "DEFECT_DETECTION_CONFIG CLEAN_BED_ENABLE=0");
        CHECK(lv_subject_get_int(enabled) == 0);

        CHECK(m.set_bed_check_enabled(true));
        drain();
        CHECK(client.last_send_script() == "DEFECT_DETECTION_CONFIG CLEAN_BED_ENABLE=1");
        CHECK(lv_subject_get_int(enabled) == 1);
    }

    set_moonraker_client(nullptr);
    m.reset_for_test();
}

TEST_CASE_METHOD(HelixTestFixture, "The detection switch tells a U1 its own noodle detection",
                 "[detection][manager][detection_switch]") {
    DetectionSettingsGuard guard;
    auto& m = DetectionManager::instance();
    m.reset_for_test();
    auto& sm = SettingsManager::instance();
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::SNAPMAKER_U1);
    set_moonraker_client(&client);
    m.register_source(std::make_unique<U1StockSource>(nullptr));

    SECTION("a toggle always sends NOODLE_ENABLE and keeps the setting") {
        m.apply_objects_list_for_test(json::array({"defect_detection"}));
        drain();
        client.clear_gcode_script_history();

        m.set_detection_enabled(false);
        CHECK_FALSE(sm.get_detection_enabled());
        CHECK(client.gcode_script_history() ==
              std::vector<std::string>{"DEFECT_DETECTION_CONFIG NOODLE_ENABLE=0"});

        m.set_detection_enabled(true);
        CHECK(sm.get_detection_enabled());
        CHECK(client.last_send_script() == "DEFECT_DETECTION_CONFIG NOODLE_ENABLE=1");

        // The printer already matches: a toggle is still the user's word.
        client.clear_gcode_script_history();
        m.set_detection_enabled(true);
        CHECK(client.gcode_script_history() ==
              std::vector<std::string>{"DEFECT_DETECTION_CONFIG NOODLE_ENABLE=1"});
    }

    SECTION("the first read adopts the printer's own switch instead of overriding it") {
        // A U1 whose detection was turned off on the printer before HelixScreen
        // followed it: the first connect takes the printer's word.
        client.gcode_script("DEFECT_DETECTION_CONFIG NOODLE_ENABLE=0");
        REQUIRE(sm.get_detection_enabled());
        REQUIRE_FALSE(sm.is_detection_switch_adopted());
        client.clear_gcode_script_history();
        m.apply_objects_list_for_test(json::array({"defect_detection"}));
        drain();
        CHECK(client.gcode_script_history().empty());
        CHECK_FALSE(sm.get_detection_enabled());
        CHECK(sm.is_detection_switch_adopted());

        // From then on the setting is the one that counts.
        sm.set_detection_enabled(true);
        m.apply_objects_list_for_test(json::array({"defect_detection"}));
        drain();
        CHECK(client.gcode_script_history() ==
              std::vector<std::string>{"DEFECT_DETECTION_CONFIG NOODLE_ENABLE=1"});
    }

    SECTION("a toggle before any connect counts as the user's choice") {
        m.set_detection_enabled(false);
        CHECK(sm.is_detection_switch_adopted());
    }

    // The sections below run after the one-time adoption.
    sm.mark_detection_switch_adopted();

    SECTION("a connect sends the setting only when the printer differs") {
        struct Row {
            bool setting;
            bool printer; // the mock reports noodle.enable true, as stock firmware does
            std::vector<std::string> sent;
        };
        const Row rows[] = {
            {true, true, {}},
            {false, false, {}},
            {false, true, {"DEFECT_DETECTION_CONFIG NOODLE_ENABLE=0"}},
            {true, false, {"DEFECT_DETECTION_CONFIG NOODLE_ENABLE=1"}},
        };
        const json objects = json::array({"defect_detection"});
        for (const Row& row : rows) {
            CAPTURE(row.setting, row.printer);
            sm.set_detection_enabled(row.setting);
            client.gcode_script(row.printer ? "DEFECT_DETECTION_CONFIG NOODLE_ENABLE=1"
                                            : "DEFECT_DETECTION_CONFIG NOODLE_ENABLE=0");
            client.clear_gcode_script_history();
            m.apply_objects_list_for_test(objects);
            drain();
            CHECK(client.gcode_script_history() == row.sent);

            // The printer took it, so the next connect has nothing to send.
            client.clear_gcode_script_history();
            m.apply_objects_list_for_test(objects);
            drain();
            CHECK(client.gcode_script_history().empty());
        }
    }

    SECTION("a printer without the module is never told") {
        sm.set_detection_enabled(false);
        client.clear_gcode_script_history();
        m.apply_objects_list_for_test(json::array({"gcode_move"}));
        drain();
        CHECK(client.gcode_script_history().empty());
        m.set_detection_enabled(false);
        CHECK_FALSE(sm.get_detection_enabled());
        CHECK(client.gcode_script_history().empty());
    }

    set_moonraker_client(nullptr);
    m.reset_for_test();
}

TEST_CASE_METHOD(HelixTestFixture, "A detection's pause is not open to the runout surfaces",
                 "[detection][manager][bed_check]") {
    auto& m = DetectionManager::instance();
    m.reset_for_test();
    CHECK_FALSE(helix::non_filament_pause::explained());

    auto stub = std::make_unique<StubSource>();
    auto* raw = stub.get();
    m.register_source(std::move(stub));
    CHECK_FALSE(helix::non_filament_pause::explained());

    raw->explains = true;
    CHECK(m.pause_explained_by_detection());
    CHECK(helix::non_filament_pause::explained());

    // An incapable source's word does not count.
    raw->avail = false;
    CHECK_FALSE(helix::non_filament_pause::explained());

    m.reset_for_test();
    CHECK_FALSE(helix::non_filament_pause::explained());
}

TEST_CASE_METHOD(HelixTestFixture, "DetectionManager bed check switch waits for the printer",
                 "[detection][manager][bed_check]") {
    auto& m = DetectionManager::instance();
    m.reset_for_test();
    auto stub = std::make_unique<StubSource>();
    auto* raw = stub.get();
    raw->bed = true;
    m.register_source(std::move(stub));
    lv_subject_t* enabled = m.subject_bed_check_enabled();
    REQUIRE(lv_subject_get_int(enabled) == 1);

    helix::test::ToastLog toasts;
    int accepted = 0;
    REQUIRE(m.set_bed_check_enabled(false, [&] { ++accepted; }));
    REQUIRE(raw->pending_set);
    // The row follows at once; the confirmation waits for the printer.
    CHECK(lv_subject_get_int(enabled) == 0);
    CHECK(accepted == 0);

    SECTION("accepted: the confirmation runs, the value stands") {
        raw->pending_set(true, {});
        drain();
        CHECK(accepted == 1);
        CHECK(lv_subject_get_int(enabled) == 0);
        CHECK(toasts.shown.empty());
    }
    SECTION("refused: the value goes back and the printer's reason is shown") {
        raw->pending_set(false, "Unknown command:\"DEFECT_DETECTION_CONFIG\"");
        drain();
        CHECK(accepted == 0);
        CHECK(lv_subject_get_int(enabled) == 1);
        toasts.expect_one(ToastSeverity::ERROR,
                          "The printer did not change its bed check: "
                          "Unknown command:\"DEFECT_DETECTION_CONFIG\"",
                          6000);
    }

    // The settings screen's switch asks through the manager too
    raw->pending_set = nullptr;
    helix::detection::apply_bed_check_switch(lv_subject_get_int(enabled) == 0);
    CHECK(raw->pending_set);
    m.reset_for_test();
}

// The two switches on the settings screen reach the manager

namespace {
/// A source whose firmware detects by itself, so it follows the switch.
struct FirmwareSwitchSource : StubSource {
    std::vector<bool> applied; ///< every apply_detection_enabled() call, in order
    void apply_detection_enabled(bool enabled) override {
        applied.push_back(enabled);
    }
};
} // namespace

TEST_CASE_METHOD(HelixTestFixture,
                 "The Spaghetti Detection switch stores the setting and tells the printer",
                 "[detection][manager][2044]") {
    DetectionSettingsGuard guard;
    auto& m = DetectionManager::instance();
    m.reset_for_test();
    auto stub = std::make_unique<FirmwareSwitchSource>();
    auto* raw = stub.get();
    m.register_source(std::move(stub));
    auto& sm = SettingsManager::instance();
    REQUIRE(sm.get_detection_enabled());

    apply_detection_switch(false);

    CHECK_FALSE(sm.get_detection_enabled());
    const std::vector<bool> sent = {false};
    CHECK(raw->applied == sent);
    m.reset_for_test();
}

TEST_CASE_METHOD(HelixTestFixture, "Built-in source table registers each source with its policy",
                 "[detection][manager]") {
    auto& m = DetectionManager::instance();
    m.reset_for_test();
    auto& sm = SettingsManager::instance();
    const int saved = sm.get_detection_policy_u1();
    sm.set_detection_policy_u1(static_cast<int>(DetectionPolicy::Off));

    register_builtin_sources(m, nullptr);

    // Both sources registered (each answers to its own id), U1 under its
    // stored policy, the K2 with no policy setting under the default.
    CHECK(m.source_can_tune("u1_stock"));
    CHECK(m.policy("u1_stock") == DetectionPolicy::Off);
    CHECK(m.policy("k2_stock") == DetectionPolicy::DeferToSource);
    CHECK(builtin_sources().size() == 2);

    // The U1 decides its own capability from the objects list.
    CHECK_FALSE(m.any_available());
    m.apply_objects_list_for_test(json::array({"defect_detection"}));
    CHECK(m.any_available());

    sm.set_detection_policy_u1(saved);
    m.reset_for_test();
}
