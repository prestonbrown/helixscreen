// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "color_utils.h"
#include "config.h"
#include "core/update_queue.h"
#include "led/led_auto_state.h"
#include "led/led_controller.h"
#include "printer_discovery.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

/// Clear all LED-related Config paths to prevent cross-test contamination.
/// Tests run in random order and the Config singleton persists between tests.
static void clear_led_config_paths() {
    auto* cfg = Config::get_instance();
    cfg->set(cfg->df() + "leds/selected_strips", nlohmann::json::array());
    cfg->set(cfg->df() + "leds/selected", nlohmann::json());
    cfg->set(cfg->df() + "leds/strip", nlohmann::json());
    cfg->set(cfg->df() + "leds/last_color", nlohmann::json());
    cfg->set(cfg->df() + "leds/last_brightness", nlohmann::json());
    cfg->set(cfg->df() + "leds/color_presets", nlohmann::json());
    cfg->set(cfg->df() + "leds/macro_devices", nlohmann::json());
    cfg->set(cfg->df() + "leds/auto_paired_bases", nlohmann::json());
    cfg->set(cfg->df() + "leds/led_on_at_start", nlohmann::json());
    cfg->set(cfg->df() + "leds/auto_state/strips", nlohmann::json());
    cfg->set(cfg->df() + "leds/auto_state/enabled", nlohmann::json());
    cfg->set(cfg->df() + "leds/auto_state/mappings", nlohmann::json());
    cfg->set(cfg->df() + "leds/light_button_pending", nlohmann::json());
    cfg->save();
}

/// A deinitialized controller over a clean config, before and after each case.
/// The drain runs the connection observer init() defers, while its subjects live.
struct LedConfigFixture : public HelixTestFixture {
    helix::led::LedController& ctrl = helix::led::LedController::instance();

    LedConfigFixture() {
        ctrl.deinit();
        clear_led_config_paths();
    }
    ~LedConfigFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        ctrl.deinit();
        clear_led_config_paths();
    }
};

/// The selection load_config() read from the legacy keys, as the migration sees
/// it: run a discovery and read back the auto-state list it staged.
static std::vector<std::string> migrated_legacy_selection() {
    auto* cfg = Config::get_instance();
    helix::PrinterDiscovery discovery;
    helix::led::LedController::instance().discover_from_hardware(discovery);
    std::vector<std::string> out = cfg->get_string_array(cfg->df() + "leds/auto_state/strips");
    cfg->set(cfg->df() + "leds/auto_state/strips", nlohmann::json());
    cfg->set(cfg->df() + "leds/light_button_pending", nlohmann::json());
    return out;
}

TEST_CASE_METHOD(LedConfigFixture, "LedController config: deinit resets config state to defaults",
                 "[led][config]") {
    ctrl.init(nullptr, nullptr);

    // Modify state
    ctrl.set_last_color(0xFF0000);
    ctrl.set_last_brightness(50);
    ctrl.set_color_presets({0xABCDEF});

    helix::led::LedMacroInfo m;
    m.display_name = "Test";
    m.toggle_macro = "TEST_MACRO";
    ctrl.set_configured_macros({m});

    REQUIRE(ctrl.last_color() == 0xFF0000);
    REQUIRE(ctrl.last_brightness() == 50);
    REQUIRE(ctrl.color_presets().size() == 1);
    REQUIRE(ctrl.configured_macros().size() == 1);

    ctrl.deinit();
    clear_led_config_paths();

    // After deinit, re-init should restore defaults
    ctrl.init(nullptr, nullptr);
    REQUIRE(ctrl.last_color() == 0xFFFFFF);
    REQUIRE(ctrl.last_brightness() == 100);
    REQUIRE(ctrl.color_presets().size() == 7); // Default presets restored
    REQUIRE(ctrl.configured_macros().empty());
}

TEST_CASE_METHOD(LedConfigFixture,
                 "LedController config: paths use df() + leds/ prefix; the legacy selection is "
                 "never rewritten",
                 "[led][config]") {
    // This test verifies that after save + reload, data persists under the new paths
    auto* cfg = Config::get_instance();
    // A pre-1.1 selection on disk: read for the migration, never rewritten.
    cfg->set(cfg->df() + "leds/selected_strips", nlohmann::json::array({"Lamp"}));
    cfg->set(cfg->df() + "leds/macro_devices",
             nlohmann::json::array(
                 {{{"name", "Lamp"}, {"type", "toggle"}, {"toggle_macro", "LAMP_TOGGLE"}}}));

    ctrl.init(nullptr, nullptr);

    ctrl.set_last_color(0xAABBCC);
    ctrl.set_last_brightness(42);
    ctrl.save_config();

    // The unprefixed macro name reads as "macro:Lamp" in memory; disk keeps "Lamp".
    CHECK(cfg->get_json(cfg->df() + "leds/selected_strips") == nlohmann::json::array({"Lamp"}));
    CHECK(migrated_legacy_selection() == std::vector<std::string>{"macro:Lamp"});

    REQUIRE(cfg->get<std::string>(cfg->df() + "leds/last_color", "") == "#AABBCC");
    REQUIRE(cfg->get<int>(cfg->df() + "leds/last_brightness", 0) == 42);

    // Reload and verify
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);

    REQUIRE(ctrl.last_color() == 0xAABBCC);
    REQUIRE(ctrl.last_brightness() == 42);
}

TEST_CASE_METHOD(LedConfigFixture,
                 "LedController config: the selection migrates from whichever path holds it",
                 "[led][config]") {
    using json = nlohmann::json;
    using Strips = std::vector<std::string>;
    struct Row {
        const char* name;
        std::string strip;    ///< oldest format: one string at leds/strip
        json selected;        ///< legacy array at leds/selected
        json selected_strips; ///< canonical array
        Strips expected;
    };
    const Row rows[] = {
        {"legacy leds/selected array",
         "",
         json::array({"neopixel legacy_led"}),
         json(),
         {"neopixel legacy_led"}},
        {"oldest leds/strip string",
         "neopixel oldest_led",
         json(),
         json(),
         {"neopixel oldest_led"}},
        {"wizard writes strip and selected_strips alike",
         "output_pin LED",
         json(),
         json::array({"output_pin LED"}),
         {"output_pin LED"}},
        {"selected_strips wins over a different legacy strip",
         "neopixel old_led",
         json(),
         json::array({"output_pin NEW_LED"}),
         {"output_pin NEW_LED"}},
        {"selected_strips wins over both legacy formats",
         "neopixel OLDEST",
         json::array({"neopixel OLD"}),
         json::array({"neopixel NEW"}),
         {"neopixel NEW"}},
        {"wizard None: empty string and empty array", "", json(), json::array(), {}},
    };
    auto* cfg = Config::get_instance();
    for (const auto& row : rows) {
        INFO(row.name);
        cfg->set<std::string>(cfg->df() + "leds/strip", row.strip);
        cfg->set(cfg->df() + "leds/selected", row.selected);
        cfg->set(cfg->df() + "leds/selected_strips", row.selected_strips);
        cfg->save();
        ctrl.deinit();
        ctrl.init(nullptr, nullptr);

        CHECK(migrated_legacy_selection() == row.expected);
    }
}

TEST_CASE_METHOD(LedConfigFixture, "LedController config: led_on_at_start save/load round-trip",
                 "[led][config]") {
    ctrl.init(nullptr, nullptr);

    // Default is false
    REQUIRE(ctrl.get_led_on_at_start() == false);

    // Set and save
    ctrl.set_led_on_at_start(true);
    ctrl.save_config();

    // Reload
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);
    REQUIRE(ctrl.get_led_on_at_start() == true);
}

TEST_CASE_METHOD(LedConfigFixture,
                 "LedController config: colors load as hex or integers and save as hex",
                 "[led][config]") {
    using json = nlohmann::json;
    struct Row {
        const char* name;
        json last_color;
        json presets;
        uint32_t color;
        std::vector<uint32_t> want;
        const char* saved_color;
        json saved_presets;
    };
    const Row rows[] = {
        {"hex strings",
         "#AABB00",
         {"#FF0000", "#00FF00", "#0000FF"},
         0xAABB00,
         {0xFF0000, 0x00FF00, 0x0000FF},
         "#AABB00",
         {"#FF0000", "#00FF00", "#0000FF"}},
        {"legacy integers",
         0xFF8800,
         {0xFF0000, 0x00FF00},
         0xFF8800,
         {0xFF0000, 0x00FF00},
         "#FF8800",
         {"#FF0000", "#00FF00"}},
        {"mixed presets",
         "#FF0000",
         {"#FF0000", 0x00FF00, "#0000FF"},
         0xFF0000,
         {0xFF0000, 0x00FF00, 0x0000FF},
         "#FF0000",
         {"#FF0000", "#00FF00", "#0000FF"}},
    };
    auto* cfg = Config::get_instance();
    for (const auto& row : rows) {
        INFO(row.name);
        ctrl.deinit();
        cfg->set(cfg->df() + "leds/last_color", row.last_color);
        cfg->set(cfg->df() + "leds/color_presets", row.presets);
        cfg->save();
        ctrl.init(nullptr, nullptr);
        CHECK(ctrl.last_color() == row.color);
        CHECK(ctrl.color_presets() == row.want);

        ctrl.save_config();
        CHECK(cfg->get_json(cfg->df() + "leds/last_color") == row.saved_color);
        CHECK(cfg->get_json(cfg->df() + "leds/color_presets") == row.saved_presets);
    }
}

TEST_CASE_METHOD(LedConfigFixture, "LedController config: draft macro is never persisted",
                 "[led][config][macro]") {
    ctrl.init(nullptr, nullptr);

    helix::led::LedMacroInfo named;
    named.display_name = "Cabinet Light";
    named.type = helix::led::MacroLedType::ON_OFF;
    named.on_macro = "LED_ON";
    named.off_macro = "LED_OFF";

    // The blank row the + Add button appends. It has to live in memory so the
    // editor can render it, but it must not reach settings.json -- an unnamed
    // entry reloads as a permanently broken device the user cannot address.
    helix::led::LedMacroInfo draft;
    draft.type = helix::led::MacroLedType::ON_OFF;

    ctrl.set_configured_macros({named, draft});
    REQUIRE(ctrl.configured_macros().size() == 2);

    ctrl.save_config();

    const auto* cfg = Config::get_instance();
    const nlohmann::json* saved =
        Config::get_instance()->try_get_json(Config::get_instance()->df() + "leds/macro_devices");
    REQUIRE(saved != nullptr);
    REQUIRE(saved->is_array());
    REQUIRE(saved->size() == 1);
    REQUIRE((*saved)[0].value("name", "") == "Cabinet Light");

    // And the reload agrees: the draft is gone, the real device came back.
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);
    REQUIRE(ctrl.configured_macros().size() == 1);
    REQUIRE(ctrl.configured_macros()[0].display_name == "Cabinet Light");
}

// Auto-pairing <BASE>_ON / <BASE>_OFF
//
// A clean ON/OFF pair is unambiguous, so it is seeded as a device: a printer
// whose lights are pure macros shows them with no hand-built setup. The seeded
// bases are recorded so deleting the device is not undone by the next discovery.

static helix::PrinterDiscovery discovery_with(const std::vector<std::string>& macros) {
    helix::PrinterDiscovery d;
    nlohmann::json objects = nlohmann::json::array();
    for (const auto& m : macros) {
        objects.push_back("gcode_macro " + m);
    }
    d.parse_objects(objects);
    return d;
}

TEST_CASE_METHOD(LedConfigFixture, "LedController: auto-pairs LED_ON/LED_OFF into a device",
                 "[led][config][macro]") {
    ctrl.init(nullptr, nullptr);
    REQUIRE(ctrl.configured_macros().empty());

    auto d = discovery_with({"LED_ON", "LED_OFF"});
    ctrl.discover_from_hardware(d);
    ctrl.discover_from_hardware(d); // a rediscovery seeds no second device

    REQUIRE(ctrl.configured_macros().size() == 1);
    const auto& m = ctrl.configured_macros()[0];
    CHECK(m.type == helix::led::MacroLedType::ON_OFF);
    CHECK(m.on_macro == "LED_ON");
    CHECK(m.off_macro == "LED_OFF");
    CHECK(!m.display_name.empty());

    // It has to be usable, not just present.
    REQUIRE(ctrl.macro().is_available());
    const auto strips = ctrl.all_selectable_strips();
    REQUIRE(strips.size() == 1);
    CHECK(strips[0].backend == helix::led::LedBackendType::MACRO);
}

TEST_CASE_METHOD(LedConfigFixture, "LedController: an unpaired ON macro is not seeded",
                 "[led][config][macro]") {
    ctrl.init(nullptr, nullptr);

    // No matching _OFF, so the pairing is a guess -- leave it as a candidate.
    auto d = discovery_with({"LED_ON", "LIGHT_TOGGLE", "LAMP_PARTY"});
    ctrl.discover_from_hardware(d);

    CHECK(ctrl.configured_macros().empty());
    CHECK(ctrl.discovered_macros().size() == 3);
}

TEST_CASE_METHOD(LedConfigFixture, "LedController: deleting an auto-paired device sticks",
                 "[led][config][macro]") {
    ctrl.init(nullptr, nullptr);

    auto d = discovery_with({"LED_ON", "LED_OFF"});
    ctrl.discover_from_hardware(d);
    REQUIRE(ctrl.configured_macros().size() == 1);

    // User deletes it.
    ctrl.set_configured_macros({});
    ctrl.save_config();
    REQUIRE(ctrl.configured_macros().empty());

    // Rediscovery must not resurrect it -- that is the whole point of recording
    // which bases have already been offered.
    ctrl.discover_from_hardware(d);
    CHECK(ctrl.configured_macros().empty());

    // And it survives a restart.
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);
    ctrl.discover_from_hardware(d);
    CHECK(ctrl.configured_macros().empty());
}

TEST_CASE_METHOD(LedConfigFixture, "LedController: auto-pairing never claims a user's macro",
                 "[led][config][macro]") {
    ctrl.init(nullptr, nullptr);

    // The user already wired LED_ON/LED_OFF into a device of their own.
    helix::led::LedMacroInfo mine;
    mine.display_name = "My Lights";
    mine.type = helix::led::MacroLedType::ON_OFF;
    mine.on_macro = "LED_ON";
    mine.off_macro = "LED_OFF";
    ctrl.set_configured_macros({mine});

    auto d = discovery_with({"LED_ON", "LED_OFF"});
    ctrl.discover_from_hardware(d);

    REQUIRE(ctrl.configured_macros().size() == 1);
    CHECK(ctrl.configured_macros()[0].display_name == "My Lights");
}

TEST_CASE_METHOD(LedConfigFixture, "LedController: a legacy selection migrates once at discovery",
                 "[led][config][migration]") {
    auto* cfg = Config::get_instance();
    cfg->set(cfg->df() + "leds/selected_strips",
             nlohmann::json::array({"neopixel a", "neopixel b"}));
    ctrl.init(nullptr, nullptr);

    helix::PrinterDiscovery discovery;
    discovery.parse_objects(nlohmann::json::array({"neopixel a", "neopixel b", "extruder"}));
    ctrl.discover_from_hardware(discovery);

    const auto* strips = cfg->try_get_json(cfg->df() + "leds/auto_state/strips");
    REQUIRE(strips != nullptr);
    CHECK(*strips == nlohmann::json::array({"neopixel a", "neopixel b"}));
    const auto* pending = cfg->try_get_json(cfg->df() + "leds/light_button_pending");
    REQUIRE(pending != nullptr);
    CHECK(*pending == "all");

    // Run once: a changed legacy list does not re-migrate.
    cfg->set(cfg->df() + "leds/selected_strips", nlohmann::json::array({"neopixel b"}));
    cfg->set(cfg->df() + "leds/light_button_pending", nlohmann::json());
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);
    ctrl.discover_from_hardware(discovery);
    CHECK(*cfg->try_get_json(cfg->df() + "leds/auto_state/strips") ==
          nlohmann::json::array({"neopixel a", "neopixel b"}));
    CHECK(cfg->try_get_json(cfg->df() + "leds/light_button_pending")->is_null());
}

TEST_CASE_METHOD(LedConfigFixture,
                 "LedController: a fresh config selects nothing and stays controllable",
                 "[led][config][migration]") {
    ctrl.init(nullptr, nullptr);
    helix::PrinterDiscovery discovery;
    discovery.parse_objects(nlohmann::json::array({"neopixel a", "extruder"}));
    ctrl.discover_from_hardware(discovery);

    auto* cfg = Config::get_instance();
    const auto* strips = cfg->try_get_json(cfg->df() + "leds/auto_state/strips");
    CHECK((strips == nullptr || strips->is_null()));
    CHECK(lv_subject_get_int(ctrl.get_led_controllable_subject()) == 1);
}

TEST_CASE_METHOD(LedConfigFixture,
                 "LedController: the pre-1.1 default presets load as the new default",
                 "[led][config][migration]") {
    auto* cfg = Config::get_instance();
    cfg->set(cfg->df() + "leds/color_presets",
             nlohmann::json::array({"#FFFFFF", "#FFD700", "#FF6B35", "#4FC3F7", "#FF4444",
                                    "#66BB6A", "#9C27B0", "#00BCD4"}));
    ctrl.init(nullptr, nullptr);
    CHECK(ctrl.color_presets().size() == 7);
    CHECK(ctrl.color_presets().front() == 0xFF4444);
}

TEST_CASE_METHOD(LedConfigFixture,
                 "LedController: an auto-state save before discovery does not pre-empt the "
                 "migration",
                 "[led][config][migration]") {
    auto* cfg = Config::get_instance();
    cfg->set(cfg->df() + "leds/selected_strips",
             nlohmann::json::array({"neopixel a", "neopixel b"}));
    ctrl.init(nullptr, nullptr);

    auto& auto_state = helix::led::LedAutoState::instance();
    auto_state.set_strips({});
    auto_state.save_config();

    helix::PrinterDiscovery discovery;
    discovery.parse_objects(nlohmann::json::array({"neopixel a", "neopixel b", "extruder"}));
    ctrl.discover_from_hardware(discovery);

    const auto* strips = cfg->try_get_json(cfg->df() + "leds/auto_state/strips");
    REQUIRE(strips != nullptr);
    CHECK(*strips == nlohmann::json::array({"neopixel a", "neopixel b"}));

    auto_state.set_strips({});
}

TEST_CASE_METHOD(LedConfigFixture, "apply_startup_preference with no targets defers",
                 "[led][config][startup]") {
    ctrl.init(nullptr, nullptr);
    ctrl.set_led_on_at_start(true);
    ctrl.set_startup_brightness(40);
    ctrl.set_last_brightness(100);
    ctrl.apply_startup_preference({});
    // TEST_TAUTOLOGY_OK: the call between set and check must leave the value alone
    CHECK(ctrl.last_brightness() == 100);
    // Still armed: the next call with a target applies (last_brightness follows the preference).
    ctrl.apply_startup_preference({"neopixel a"});
    CHECK(ctrl.last_brightness() == 40);
}

TEST_CASE_METHOD(LedConfigFixture,
                 "LedController: disabled lights publish no controllable light or device",
                 "[led][config]") {
    ctrl.init(nullptr, nullptr);
    helix::PrinterDiscovery discovery;
    discovery.parse_objects(nlohmann::json::array({"led chamber_light", "extruder"}));
    ctrl.discover_from_hardware(discovery);
    REQUIRE(lv_subject_get_int(ctrl.get_led_controllable_subject()) == 1);
    lv_subject_t* has_devices = ctrl.get_led_has_devices_subject();
    REQUIRE(lv_subject_get_int(has_devices) == 1);

    ctrl.set_lights_disabled(true);
    CHECK(lv_subject_get_int(ctrl.get_led_controllable_subject()) == 0);
    CHECK(lv_subject_get_int(has_devices) == 0);
    ctrl.discover_from_hardware(discovery);
    CHECK(lv_subject_get_int(ctrl.get_led_controllable_subject()) == 0);

    ctrl.set_lights_disabled(false);
    CHECK(lv_subject_get_int(ctrl.get_led_controllable_subject()) == 1);
    CHECK(lv_subject_get_int(has_devices) == 1);
}
