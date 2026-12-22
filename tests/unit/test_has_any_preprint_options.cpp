// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// What PrinterState publishes for the pre-print options card and the timelapse row.
// print_file_detail.xml hides the whole card on has_any_preprint_options.

#include "ui_overlay_timelapse_settings.h"
#include "ui_print_light_timelapse.h"

#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_macros_read.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "moonraker_timelapse_api.h"
#include "pre_print_option.h"
#include "print_job_state.h"
#include "print_lifecycle_state.h"
#include "printer_capabilities_state.h"
#include "printer_composite_visibility_state.h"
#include "printer_discovery.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "printer_timelapse_state.h"
#include "settings_manager.h"
#include "timelapse_choice_keeper.h"
#include "timelapse_recorder.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

/// Build a PrinterDiscovery with the requested objects present in `objects/list`.
/// Mirrors how Moonraker reports object names; the discovery class then derives
/// the various has_* booleans.
PrinterDiscovery hardware_with(bool bed_mesh, bool qgl, bool z_tilt, bool nozzle_clean,
                               bool timelapse) {
    PrinterDiscovery hw;
    nlohmann::json objects = nlohmann::json::array();
    if (bed_mesh)
        objects.push_back("bed_mesh");
    if (qgl)
        objects.push_back("quad_gantry_level");
    if (z_tilt)
        objects.push_back("z_tilt");
    if (nozzle_clean)
        objects.push_back("gcode_macro CLEAN_NOZZLE");
    if (timelapse)
        objects.push_back("timelapse");
    hw.parse_objects(objects);
    return hw;
}

int read_aggregate(PrinterState& state) {
    UpdateQueue::instance().drain();
    return lv_subject_get_int(
        state.composite_visibility_state().get_has_any_preprint_options_subject());
}

PrinterState& fresh_state() {
    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    return state;
}

} // namespace

TEST_CASE("has_any_preprint_options: the card shows only when a row would render",
          "[printer_state][composite_visibility][aggregate]") {
    lv_init_safe();
    const nlohmann::json k2_config = {
        {"gcode_macro BED_MESH_CALIBRATE_START_PRINT", {{"gcode", "G28"}}}};
    const struct {
        const char* name;
        bool plugin, leveling, timelapse;
        int macro_ops;
        const char* type;
        int shown;
    } rows[] = {
        {"nothing", false, false, false, 0, nullptr, 0},
        // PRINT_START runs these unconditionally: nothing could skip either.
        {"leveling hardware alone", true, true, false, 0, nullptr, 0},
        {"a skippable macro op", true, true, false, 2, nullptr, 1},
        {"the same without the plugin its skip needs", false, true, false, 1, nullptr, 0},
        {"timelapse needs no plugin", false, false, true, 0, nullptr, 1},
        // Its database options each need their macro.
        {"framework options of the printer type", false, false, false, 0, "Creality K2 Plus", 1},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PrinterState& state = fresh_state();
        const auto hw =
            hardware_with(row.leveling, row.leveling, row.leveling, row.leveling, row.timelapse);
        state.set_helix_plugin_installed(row.plugin);
        state.set_hardware(hw);
        state.set_macro_option_count(row.macro_ops);
        std::optional<helix::test::ScopedMacrosRead> macros;
        if (row.type) {
            // The printer type is known before the macros are.
            state.set_printer_type_sync(row.type);
            CHECK(read_aggregate(state) == 0);
            macros.emplace(k2_config);
            state.set_hardware(hw);
        }
        CHECK(read_aggregate(state) == row.shown);
        if (row.macro_ops > 0) {
            state.set_macro_option_count(0);
            CHECK(read_aggregate(state) == 0);
        }
    }
}

// #1094: the synthesized timelapse pre-print option must seed its default from
// the global moonraker-timelapse `enabled` setting, not a hardcoded false.
// Otherwise starting a print with the toggle untouched (default OFF) silently
// writes enabled=False globally — turning off a user's global timelapse config.

const PrePrintOption* find_timelapse_option(PrinterState& state) {
    UpdateQueue::instance().drain();
    return state.profile_state().pre_print_option_set().find("timelapse");
}

// A firmware that owns timelapse declares an option for that capability in the
// database. Synthesising the plugin row on top of it gives the user two
// timelapse toggles, and where the plugin API is served by a compatibility stub
// the synthesised one silently does nothing.

// A firmware that owns timelapse declares an option for that capability in the database, so no
// plugin row is synthesized on top of it: that one would be a second toggle, and silently dead
// where a compatibility stub serves the plugin API.
TEST_CASE("one timelapse row and one recorder per printer",
          "[printer_state][preprint][timelapse][capability]") {
    lv_init_safe();
    using Kind = timelapse::RecorderKind;
    const struct {
        const char* type;
        bool plugin;
        Kind recorder;
        const char* row;
        int capture;                // capture settings and mid-print, plugin only
        std::optional<int> enabled; // a firmware's own setting is another case
    } rows[] = {
        {"Snapmaker U1", true, Kind::Firmware, "u1_timelapse", 0, std::nullopt},
        {"Snapmaker U1", false, Kind::Firmware, "u1_timelapse", 0, std::nullopt},
        {"Voron 2.4", true, Kind::Plugin, "timelapse", 1, 1},
    };
    for (const auto& row : rows) {
        CAPTURE(row.type, row.plugin);
        PrinterState& state = fresh_state();
        state.set_printer_type_sync(row.type);
        state.set_timelapse_available(row.plugin);
        state.set_timelapse_plugin_enabled(row.plugin);
        UpdateQueue::instance().drain_until_empty();

        const PrePrintOptionSet& set = state.profile_state().pre_print_option_set();
        CHECK(set.find(row.row) != nullptr);
        CHECK(std::count_if(set.options.begin(), set.options.end(), [](const PrePrintOption& o) {
                  return o.capability_key() == "timelapse";
              }) == 1);
        auto& tl = state.timelapse_state();
        CHECK(lv_subject_get_int(tl.recorder_subject()) == static_cast<int>(row.recorder));
        CHECK(lv_subject_get_int(tl.capture_settings_subject()) == row.capture);
        CHECK(lv_subject_get_int(tl.mid_print_subject()) == row.capture);
        if (row.enabled) {
            CHECK(lv_subject_get_int(tl.enabled_subject()) == *row.enabled);
        }
    }

    // A plugin that goes away leaves neither an owner nor its setting behind.
    PrinterState& state = get_printer_state();
    state.set_timelapse_available(false);
    UpdateQueue::instance().drain_until_empty();
    CHECK(lv_subject_get_int(state.timelapse_state().recorder_subject()) ==
          static_cast<int>(Kind::None));
    CHECK(lv_subject_get_int(state.timelapse_state().enabled_subject()) == 0);
}

// A printer switch deinits PrinterState and rebuilds the UI on the same
// object, which reads the printer type before the next printer's is set.
TEST_CASE("after a printer switch the type and pre-print options are the next printer's",
          "[printer_state][preprint][printer_switch]") {
    lv_init_safe();
    PrinterState& state = fresh_state();

    state.set_printer_type_sync("Snapmaker U1");
    UpdateQueue::instance().drain();
    REQUIRE(state.profile_state().printer_type() == "Snapmaker U1");
    REQUIRE(state.profile_state().pre_print_option_set().find("u1_timelapse") != nullptr);

    state.deinit_subjects();
    state.init_subjects(false);

    CHECK(state.profile_state().printer_type().empty());
    CHECK(state.profile_state().pre_print_option_set().options.empty());

    state.set_printer_type_sync("Voron 2.4");
    UpdateQueue::instance().drain();
    CHECK(state.profile_state().printer_type() == "Voron 2.4");
    CHECK(state.profile_state().pre_print_option_set().find("u1_timelapse") == nullptr);
}

// The plugin's global setting has one home: discovery seeds it and every
// successful write refreshes it, so the Print Status button and the pre-print
// default read the same value.

namespace {

class AcceptingTimelapseAPI : public MoonrakerTimelapseAPI {
  public:
    using MoonrakerTimelapseAPI::MoonrakerTimelapseAPI;
    void set_timelapse_settings(const TimelapseSettings&, SuccessCallback on_success,
                                ErrorCallback) override {
        on_success();
    }
    void set_timelapse_enabled(bool enabled, SuccessCallback on_success, ErrorCallback) override {
        last_enabled = enabled;
        ++enabled_writes;
        on_success();
    }
    bool last_enabled = false;
    int enabled_writes = 0;
};

class AcceptingAPI : public MoonrakerAPI {
  public:
    AcceptingAPI(MoonrakerClient& client, PrinterState& state) : MoonrakerAPI(client, state) {
        timelapse_api_ = std::make_unique<AcceptingTimelapseAPI>(client, "");
    }
    void execute_gcode(const std::string& gcode, SuccessCallback on_success, ErrorCallback,
                       uint32_t, bool, SuccessCallback, bool, bool) override {
        gcodes.push_back(gcode);
        if (on_success) {
            on_success();
        }
    }
    std::vector<std::string> gcodes;
};

} // namespace

TEST_CASE("the timelapse button and pre-print default follow the global setting",
          "[printer_state][preprint][timelapse]") {
    lv_init_safe();
    PrinterState& state = fresh_state();
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    AcceptingAPI api(client, state);
    auto& timelapse = static_cast<AcceptingTimelapseAPI&>(api.timelapse());
    const std::string on = "\xF3\xB0\x95\xA7";
    const std::string off = "\xF3\xB0\x95\xA8";

    state.set_printer_type_sync("Voron 2.4");
    state.set_timelapse_available(true);

    PrintLightTimelapseControls controls;
    controls.init_subjects();
    controls.set_api(&api);
    controls.set_printer_state(state);
    lv_subject_t* icon = lv_xml_get_subject(nullptr, "timelapse_button_icon");
    REQUIRE(icon != nullptr);

    // A write queues its state update, which queues the button's observer.
    const auto settle = [] { UpdateQueue::instance().drain_until_empty(); };

    // Discovery found it on: the button says so before any tap.
    state.set_timelapse_plugin_enabled(true);
    settle();
    REQUIRE(find_timelapse_option(state) != nullptr);
    CHECK(std::string(lv_subject_get_string(icon)) == on);

    // So the first tap turns it off, and the pre-print default follows.
    controls.handle_timelapse_button();
    settle();
    CHECK_FALSE(timelapse.last_enabled);
    CHECK_FALSE(find_timelapse_option(state)->default_enabled);
    CHECK(std::string(lv_subject_get_string(icon)) == off);

    // Saving from the settings overlay refreshes the same value.
    state.set_timelapse_plugin_enabled(true);
    settle();
    REQUIRE(find_timelapse_option(state)->default_enabled);
    TimelapseSettingsOverlay overlay(&api);
    overlay.save_settings(); // current_settings_ starts disabled
    settle();
    CHECK_FALSE(find_timelapse_option(state)->default_enabled);

    controls.deinit_subjects();
}

TEST_CASE("helix_plugin_installed keeps unknown (-1) apart from not installed (0)",
          "[printer_state][plugin][tristate]") {
    lv_init_safe();
    PrinterState& state = fresh_state();
    lv_subject_t* installed = state.plugin_status_state().get_helix_plugin_installed_subject();

    // Not yet probed: the UI can tell "still checking" from "missing".
    CHECK(lv_subject_get_int(installed) == -1);
    CHECK_FALSE(state.plugin_status_state().service_has_helix_plugin());

    state.set_helix_plugin_installed(false);
    UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(installed) == 0);
    CHECK_FALSE(state.plugin_status_state().service_has_helix_plugin());

    state.set_helix_plugin_installed(true);
    UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(installed) == 1);
    CHECK(state.plugin_status_state().service_has_helix_plugin());
}

// A printer whose firmware records timelapses stores the setting itself and
// can answer the plugin's API with a stub that always says off. It also clears
// the setting when each print ends, so the user's choice, once made, outranks it.

namespace {

/// Forgets the saved timelapse choice when the test ends, pass or fail.
struct ChoiceReset {
    ChoiceReset() {
        SettingsManager::instance().clear_timelapse_choice();
    }
    ~ChoiceReset() {
        SettingsManager::instance().clear_timelapse_choice();
        UpdateQueue::instance().drain_until_empty();
    }
};

/// Lets queued updates and one keeper delay run out.
void settle() {
    UpdateQueue::instance().drain_until_empty();
    UITest::advance_ms(1500);
    UpdateQueue::instance().drain_until_empty();
}

/// A printer whose firmware records timelapses, with no choice made yet.
PrinterState& firmware_recorder_state() {
    PrinterState& state = fresh_state();
    SettingsManager::instance().clear_timelapse_choice();
    state.set_timelapse_choice(std::nullopt);
    state.set_printer_type_sync("Snapmaker U1");
    state.set_timelapse_available(true);
    state.set_timelapse_plugin_enabled(false);
    UpdateQueue::instance().drain_until_empty();
    return state;
}

void set_job(PrinterState& state, PrintJobState job) {
    lv_subject_set_int(state.print_state().get_print_state_enum_subject(), static_cast<int>(job));
}

} // namespace

TEST_CASE("a firmware recorder shows the firmware's setting until the user chooses",
          "[printer_state][preprint][timelapse][capability]") {
    lv_init_safe();
    ChoiceReset reset_choice;
    PrinterState& state = firmware_recorder_state();
    lv_subject_t* enabled = state.timelapse_state().enabled_subject();
    CHECK(lv_subject_get_int(state.timelapse_state().recorder_subject()) ==
          static_cast<int>(timelapse::RecorderKind::Firmware));
    CHECK(lv_subject_get_int(state.timelapse_state().capture_settings_subject()) == 0);
    CHECK(lv_subject_get_int(state.timelapse_state().mid_print_subject()) == 0);

    PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", true}});
    UpdateQueue::instance().drain_until_empty();
    CHECK(lv_subject_get_int(enabled) == 1);
    CHECK(state.profile_state().pre_print_option_set().find("u1_timelapse")->default_enabled);

    // The stub's answer does not override it.
    state.set_timelapse_plugin_enabled(false);
    UpdateQueue::instance().drain_until_empty();
    CHECK(lv_subject_get_int(enabled) == 1);

    // Once chosen, the choice holds through the firmware's reset at a print's end.
    state.set_timelapse_choice(true);
    PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", false}});
    UpdateQueue::instance().drain_until_empty();
    CHECK(lv_subject_get_int(enabled) == 1);
    CHECK(state.profile_state().pre_print_option_set().find("u1_timelapse")->default_enabled);

    state.set_timelapse_choice(false);
    UpdateQueue::instance().drain_until_empty();
    CHECK(lv_subject_get_int(enabled) == 0);
    CHECK_FALSE(state.profile_state().pre_print_option_set().find("u1_timelapse")->default_enabled);
}

TEST_CASE("a timelapse switch writes to whatever records timelapses",
          "[printer_state][preprint][timelapse][capability]") {
    lv_init_safe();
    ChoiceReset reset_choice;
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    int failures = 0;
    const auto count_failure = [&failures](const MoonrakerError&) { ++failures; };

    SECTION("a firmware recorder keeps the choice and sends it while idle") {
        PrinterState& state = firmware_recorder_state();
        AcceptingAPI api(client, state);
        auto& plugin = static_cast<AcceptingTimelapseAPI&>(api.timelapse());
        set_job(state, PrintJobState::STANDBY);

        timelapse::set_recording(api, state, true, nullptr, count_failure);
        UpdateQueue::instance().drain_until_empty();
        REQUIRE(api.gcodes.size() == 1);
        CHECK(api.gcodes[0] == "SET_PRINT_PREFERENCES TIME_LAPSE_CAMERA=1");
        CHECK(SettingsManager::instance().get_timelapse_choice() == std::optional<bool>(true));
        CHECK(lv_subject_get_int(state.timelapse_state().enabled_subject()) == 1);
        CHECK(plugin.enabled_writes == 0);
        CHECK(failures == 0);
    }

    SECTION("a firmware recorder mid-print keeps the choice for the next print") {
        PrinterState& state = firmware_recorder_state();
        AcceptingAPI api(client, state);
        set_job(state, PrintJobState::PRINTING);

        timelapse::set_recording(api, state, true, nullptr, count_failure);
        UpdateQueue::instance().drain_until_empty();
        CHECK(api.gcodes.empty());
        CHECK(SettingsManager::instance().get_timelapse_choice() == std::optional<bool>(true));
        CHECK(lv_subject_get_int(state.timelapse_state().enabled_subject()) == 1);
        CHECK(failures == 0);
        set_job(state, PrintJobState::STANDBY);
    }

    SECTION("a firmware recorder during HelixScreen's own print start keeps it for the print") {
        PrinterState& state = firmware_recorder_state();
        AcceptingAPI api(client, state);
        set_job(state, PrintJobState::STANDBY);
        lv_subject_t* lifecycle = state.print_state().get_print_lifecycle_subject();
        const int before = lv_subject_get_int(lifecycle);
        lv_subject_set_int(lifecycle, static_cast<int>(PrintState::Preparing));

        timelapse::set_recording(api, state, true, nullptr, count_failure);
        CHECK(api.gcodes.empty());
        CHECK(SettingsManager::instance().get_timelapse_choice() == std::optional<bool>(true));
        lv_subject_set_int(lifecycle, before);
    }

    SECTION("the plugin's global setting") {
        PrinterState& state = fresh_state();
        AcceptingAPI api(client, state);
        auto& plugin = static_cast<AcceptingTimelapseAPI&>(api.timelapse());
        state.set_printer_type_sync("Voron 2.4");
        state.set_timelapse_available(true);
        state.set_timelapse_plugin_enabled(true);
        UpdateQueue::instance().drain_until_empty();

        timelapse::set_recording(api, state, false, nullptr, count_failure);
        UpdateQueue::instance().drain_until_empty();
        CHECK(plugin.enabled_writes == 1);
        CHECK_FALSE(plugin.last_enabled);
        CHECK(api.gcodes.empty());
        CHECK(lv_subject_get_int(state.timelapse_state().enabled_subject()) == 0);
        CHECK(failures == 0);
    }

    SECTION("nothing, which is an error") {
        PrinterState& state = fresh_state();
        AcceptingAPI api(client, state);
        state.set_printer_type_sync("Voron 2.4");
        state.set_timelapse_available(false);
        UpdateQueue::instance().drain_until_empty();

        timelapse::set_recording(api, state, true, nullptr, count_failure);
        CHECK(failures == 1);
        CHECK(api.gcodes.empty());
    }
}

TEST_CASE("a print start keeps a firmware recorder's choice only when the toggle moved",
          "[printer_state][preprint][timelapse][capability]") {
    lv_init_safe();
    ChoiceReset reset_choice;
    PrinterState& state = firmware_recorder_state();
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    AcceptingAPI api(client, state);
    PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", false}});
    UpdateQueue::instance().drain_until_empty();

    // Left at the firmware's own setting: nothing to keep.
    timelapse::note_start_choice(api, state, false);
    CHECK_FALSE(SettingsManager::instance().get_timelapse_choice().has_value());

    timelapse::note_start_choice(api, state, true);
    CHECK(SettingsManager::instance().get_timelapse_choice() == std::optional<bool>(true));
    // The start's own pre-start line carries it; nothing else is sent.
    CHECK(api.gcodes.empty());
}

TEST_CASE("the keeper hands the choice to a firmware that reports for the first time",
          "[printer_state][preprint][timelapse][capability]") {
    // A reset the app missed while it was away (a print that ended, a
    // firmware restart) shows up as the first report after a connect.
    lv_init_safe();
    ChoiceReset reset_choice;
    PrinterState& state = firmware_recorder_state();
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    AcceptingAPI api(client, state);
    set_job(state, PrintJobState::STANDBY);
    REQUIRE(lv_subject_get_int(state.timelapse_state().firmware_setting_subject()) == -1);
    SettingsManager::instance().set_timelapse_choice(true);
    TimelapseChoiceKeeper keeper(&api);
    settle();
    CHECK(api.gcodes.empty());

    PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", false}});
    settle();
    REQUIRE(api.gcodes.size() == 1);
    CHECK(api.gcodes[0] == "SET_PRINT_PREFERENCES TIME_LAPSE_CAMERA=1");
    CHECK(SettingsManager::instance().get_timelapse_choice() == std::optional<bool>(true));
}

TEST_CASE("the keeper hands a forgetful firmware the user's choice once a print ends",
          "[printer_state][preprint][timelapse][capability]") {
    lv_init_safe();
    ChoiceReset reset_choice;
    PrinterState& state = firmware_recorder_state();
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    AcceptingAPI api(client, state);
    set_job(state, PrintJobState::PRINTING);
    PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", true}});
    TimelapseChoiceKeeper keeper(&api);
    settle();

    SECTION("nothing chosen: the firmware's setting stands") {
        set_job(state, PrintJobState::COMPLETE);
        PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", false}});
        settle();
        CHECK(api.gcodes.empty());
    }

    SECTION("the reset arrives during the job: sent once the job ends") {
        SettingsManager::instance().set_timelapse_choice(true);
        PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", false}});
        settle();
        CHECK(api.gcodes.empty());

        set_job(state, PrintJobState::COMPLETE);
        settle();
        REQUIRE(api.gcodes.size() == 1);
        CHECK(api.gcodes[0] == "SET_PRINT_PREFERENCES TIME_LAPSE_CAMERA=1");
    }

    SECTION("the reset arrives after the job ends: sent when it arrives") {
        SettingsManager::instance().set_timelapse_choice(true);
        set_job(state, PrintJobState::COMPLETE);
        settle();
        CHECK(api.gcodes.empty());

        PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", false}});
        settle();
        REQUIRE(api.gcodes.size() == 1);
        CHECK(api.gcodes[0] == "SET_PRINT_PREFERENCES TIME_LAPSE_CAMERA=1");
    }

    SECTION("a change made elsewhere while idle becomes the choice") {
        SettingsManager::instance().set_timelapse_choice(true);
        set_job(state, PrintJobState::COMPLETE);
        settle();
        UITest::advance_ms(20000);
        // The printer's own screen, another client or another HelixScreen.
        PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", false}});
        settle();
        CHECK(api.gcodes.empty());
        CHECK(SettingsManager::instance().get_timelapse_choice() == std::optional<bool>(false));

        // A second screen holding the other choice answers; nobody sends back.
        PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", true}});
        settle();
        PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", false}});
        settle();
        CHECK(api.gcodes.empty());
        CHECK(SettingsManager::instance().get_timelapse_choice() == std::optional<bool>(false));
    }

    SECTION("only one report after a job's end counts as the firmware's reset") {
        SettingsManager::instance().set_timelapse_choice(true);
        set_job(state, PrintJobState::COMPLETE);
        PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", false}});
        settle();
        REQUIRE(api.gcodes.size() == 1);
        PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", true}});
        settle();
        PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", false}});
        settle();
        CHECK(api.gcodes.size() == 1);
        CHECK(SettingsManager::instance().get_timelapse_choice() == std::optional<bool>(false));
    }

    SECTION("a firmware that already holds the choice is left alone") {
        SettingsManager::instance().set_timelapse_choice(true);
        set_job(state, PrintJobState::STANDBY);
        settle();
        CHECK(api.gcodes.empty());
    }
    set_job(state, PrintJobState::STANDBY);
    UpdateQueue::instance().drain_until_empty();
}
