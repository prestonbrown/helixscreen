// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_has_any_preprint_options.cpp
 * @brief Truth-table coverage for the has_any_preprint_options aggregate
 *
 * `PrinterCompositeVisibilityState::update_visibility()` computes:
 *
 *   has_any_preprint_options =
 *       (plugin_installed && macro_option_count > 0)
 *       || timelapse
 *       || framework_option_count > 0
 *
 * `print_file_detail.xml` binds this single subject to hide the entire PRINT
 * OPTIONS card when no row would render. Hardware alone never shows it: a
 * printer with bed_mesh/QGL whose PRINT_START offers no skip parameter has no
 * row to draw. It exercises the aggregate end-to-end through `PrinterState`,
 * which is the only path that actually drives the inputs.
 */

#include "ui_overlay_timelapse_settings.h"
#include "ui_print_light_timelapse.h"

#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "moonraker_timelapse_api.h"
#include "pre_print_option.h"
#include "printer_capabilities_state.h"
#include "printer_composite_visibility_state.h"
#include "printer_discovery.h"
#include "printer_plugin_status_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "timelapse_switch.h"

#include <algorithm>
#include <memory>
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

TEST_CASE("has_any_preprint_options: empty inputs → 0",
          "[printer_state][composite_visibility][aggregate]") {
    lv_init_safe();
    PrinterState& state = fresh_state();

    // No plugin, no hardware, no framework type, no timelapse.
    state.set_helix_plugin_installed(false);
    state.set_hardware(hardware_with(false, false, false, false, false));

    REQUIRE(read_aggregate(state) == 0);
}

TEST_CASE("has_any_preprint_options: leveling hardware alone shows no card",
          "[printer_state][composite_visibility][aggregate]") {
    // A Voron with the plugin, bed_mesh and QGL, whose PRINT_START runs both
    // unconditionally: nothing could skip either, so there is no row to show.
    lv_init_safe();
    PrinterState& state = fresh_state();

    state.set_helix_plugin_installed(true);
    state.set_hardware(hardware_with(true, true, true, true, false));
    REQUIRE(lv_subject_get_int(state.capabilities_state().subject(Capability::HasBedMesh)) == 1);

    REQUIRE(read_aggregate(state) == 0);
}

TEST_CASE("has_any_preprint_options: macro rows show the card only with the plugin",
          "[printer_state][composite_visibility][aggregate]") {
    lv_init_safe();
    PrinterState& state = fresh_state();
    state.set_hardware(hardware_with(true, true, false, false, false));

    SECTION("plugin=true + a skippable macro op → 1") {
        state.set_helix_plugin_installed(true);
        state.set_macro_option_count(1);
        REQUIRE(read_aggregate(state) == 1);
    }

    SECTION("plugin=false + a skippable macro op → 0 (its skip needs the plugin)") {
        state.set_helix_plugin_installed(false);
        state.set_macro_option_count(1);
        REQUIRE(read_aggregate(state) == 0);
    }

    SECTION("the count dropping to zero hides the card again") {
        state.set_helix_plugin_installed(true);
        state.set_macro_option_count(2);
        REQUIRE(read_aggregate(state) == 1);
        state.set_macro_option_count(0);
        REQUIRE(read_aggregate(state) == 0);
    }
}

TEST_CASE("has_any_preprint_options: timelapse bypasses the plugin gate",
          "[printer_state][composite_visibility][aggregate]") {
    lv_init_safe();
    PrinterState& state = fresh_state();

    // Plugin off, timelapse on. Old code with five can_show_* subjects would
    // have ORed in printer_has_timelapse; this verifies the simplified
    // expression preserves that bypass.
    state.set_helix_plugin_installed(false);
    state.set_hardware(hardware_with(false, false, false, false, true));

    REQUIRE(read_aggregate(state) == 1);
}

TEST_CASE("has_any_preprint_options: framework option count drives card alone",
          "[printer_state][composite_visibility][aggregate]") {
    lv_init_safe();
    PrinterState& state = fresh_state();

    // Plugin off, no hardware caps, no timelapse. K2 Plus contributes
    // framework options (bed_mesh + ai_detect) via printer-type DB lookup —
    // the aggregate must see those even though plugin is off.
    state.set_helix_plugin_installed(false);
    state.set_hardware(hardware_with(false, false, false, false, false));
    REQUIRE(read_aggregate(state) == 0);

    state.set_printer_type_sync("Creality K2 Plus");
    REQUIRE(read_aggregate(state) == 1);
}

// #1094: the synthesized timelapse pre-print option must seed its default from
// the global moonraker-timelapse `enabled` setting, not a hardcoded false.
// Otherwise starting a print with the toggle untouched (default OFF) silently
// writes enabled=False globally — turning off a user's global timelapse config.

const PrePrintOption* find_timelapse_option(PrinterState& state) {
    UpdateQueue::instance().drain();
    return state.profile_state().pre_print_option_set().find("timelapse");
}

TEST_CASE("timelapse pre-print default reflects global enabled=true (#1094)",
          "[printer_state][preprint][timelapse]") {
    lv_init_safe();
    PrinterState& state = fresh_state();

    state.set_timelapse_available(true);
    state.set_timelapse_default_enabled(true);

    const PrePrintOption* tl = find_timelapse_option(state);
    REQUIRE(tl != nullptr);
    REQUIRE(tl->default_enabled == true);
}

TEST_CASE("timelapse pre-print default reflects global enabled=false (#1094)",
          "[printer_state][preprint][timelapse]") {
    lv_init_safe();
    PrinterState& state = fresh_state();

    state.set_timelapse_available(true);
    state.set_timelapse_default_enabled(false);

    const PrePrintOption* tl = find_timelapse_option(state);
    REQUIRE(tl != nullptr);
    REQUIRE(tl->default_enabled == false);
}

TEST_CASE("timelapse pre-print label is English text, not a semantic i18n key",
          "[printer_state][preprint][timelapse][i18n]") {
    // English registers no translation pack (translation_loader.cpp skips
    // kIdentityLocale), so lv_tr(key) returns the key itself in the English
    // UI. A label_key like "pre_print_option.timelapse.label" therefore
    // renders as the raw dotted identifier on the toggle row — the v0.99.114
    // regression. Keys must be their own English text.
    lv_init_safe();
    PrinterState& state = fresh_state();

    state.set_timelapse_available(true);

    const PrePrintOption* tl = find_timelapse_option(state);
    REQUIRE(tl != nullptr);
    REQUIRE(tl->label_key == "Timelapse");
}

// A firmware that owns timelapse declares an option for that capability in the
// database. Synthesising the plugin row on top of it gives the user two
// timelapse toggles, and where the plugin API is served by a compatibility stub
// the synthesised one silently does nothing.

TEST_CASE("a database option owning the timelapse capability suppresses the synthesized row",
          "[printer_state][preprint][timelapse][capability]") {
    lv_init_safe();
    PrinterState& state = fresh_state();

    state.set_printer_type_sync("Snapmaker U1");
    state.set_timelapse_available(true);
    state.set_timelapse_default_enabled(true);
    UpdateQueue::instance().drain();

    const PrePrintOptionSet& set = state.profile_state().pre_print_option_set();
    REQUIRE(set.declares_capability("timelapse"));
    REQUIRE(set.find("u1_timelapse") != nullptr);
    REQUIRE(set.find("timelapse") == nullptr);
    CHECK(lv_subject_get_int(state.composite_visibility_state().get_timelapse_owner_subject()) ==
          static_cast<int>(TimelapseOwner::Firmware));

    const int timelapse_rows = static_cast<int>(
        std::count_if(set.options.begin(), set.options.end(),
                      [](const PrePrintOption& o) { return o.capability_key() == "timelapse"; }));
    REQUIRE(timelapse_rows == 1);
}

TEST_CASE("a printer with no database timelapse option still gets the synthesized row",
          "[printer_state][preprint][timelapse][capability]") {
    // The control for the case above: suppression must key on the database
    // declaring the capability, not on the plugin being available.
    lv_init_safe();
    PrinterState& state = fresh_state();

    state.set_printer_type_sync("Voron 2.4");
    state.set_timelapse_available(true);
    state.set_timelapse_default_enabled(true);
    UpdateQueue::instance().drain();

    // The synthesized row carries id "timelapse", so it declares that
    // capability itself - what distinguishes the two cases is WHICH row
    // provides it, and that there is still exactly one.
    const PrePrintOptionSet& set = state.profile_state().pre_print_option_set();
    REQUIRE(set.find("timelapse") != nullptr);
    REQUIRE(set.find("u1_timelapse") == nullptr);
    lv_subject_t* owner = state.composite_visibility_state().get_timelapse_owner_subject();
    lv_subject_t* enabled = state.composite_visibility_state().get_timelapse_enabled_subject();
    CHECK(lv_subject_get_int(owner) == static_cast<int>(TimelapseOwner::Plugin));
    CHECK(lv_subject_get_int(enabled) == 1);

    const int timelapse_rows = static_cast<int>(
        std::count_if(set.options.begin(), set.options.end(),
                      [](const PrePrintOption& o) { return o.capability_key() == "timelapse"; }));
    REQUIRE(timelapse_rows == 1);

    // A plugin that goes away leaves neither an owner nor its setting behind.
    state.set_timelapse_available(false);
    UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(owner) == static_cast<int>(TimelapseOwner::None));
    CHECK(lv_subject_get_int(enabled) == 0);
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

TEST_CASE("firmware-owned timelapse needs no plugin component",
          "[printer_state][preprint][timelapse][capability]") {
    // The install row reads the same owner, so it must not offer the plugin here.
    lv_init_safe();
    PrinterState& state = fresh_state();

    state.set_printer_type_sync("Snapmaker U1");
    state.set_timelapse_available(false);
    UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(state.composite_visibility_state().get_timelapse_owner_subject()) ==
          static_cast<int>(TimelapseOwner::Firmware));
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
    state.set_timelapse_default_enabled(true);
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
    state.set_timelapse_default_enabled(true);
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

// A printer whose firmware records timelapses stores the setting itself, and
// can also answer the plugin's API with a stub that always says off. Every
// switch shows what the firmware holds.
TEST_CASE("the timelapse switch shows the firmware's setting where the firmware records",
          "[printer_state][preprint][timelapse][capability]") {
    lv_init_safe();
    PrinterState& state = fresh_state();
    lv_subject_t* enabled = state.composite_visibility_state().get_timelapse_enabled_subject();

    state.set_printer_type_sync("Snapmaker U1");
    state.set_timelapse_available(true);
    state.set_timelapse_default_enabled(false);
    UpdateQueue::instance().drain_until_empty();

    PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", true}});
    UpdateQueue::instance().drain_until_empty();
    CHECK(lv_subject_get_int(enabled) == 1);

    // The stub's answer does not override it.
    state.set_timelapse_default_enabled(false);
    UpdateQueue::instance().drain_until_empty();
    CHECK(lv_subject_get_int(enabled) == 1);

    PrinterStateTestAccess::merge_firmware_option_defaults(state, {{"u1_timelapse", false}});
    UpdateQueue::instance().drain_until_empty();
    CHECK(lv_subject_get_int(enabled) == 0);
}

TEST_CASE("a timelapse switch writes to whatever records timelapses",
          "[printer_state][preprint][timelapse][capability]") {
    lv_init_safe();
    PrinterState& state = fresh_state();
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    AcceptingAPI api(client, state);
    auto& plugin = static_cast<AcceptingTimelapseAPI&>(api.timelapse());
    lv_subject_t* enabled = state.composite_visibility_state().get_timelapse_enabled_subject();
    int failures = 0;
    const auto count_failure = [&failures](const MoonrakerError&) { ++failures; };

    SECTION("the firmware's own setting, never the plugin stub") {
        state.set_printer_type_sync("Snapmaker U1");
        state.set_timelapse_available(true);
        UpdateQueue::instance().drain_until_empty();

        timelapse::set_recording(api, state, true, nullptr, count_failure);
        REQUIRE(api.gcodes.size() == 1);
        CHECK(api.gcodes[0] == "SET_PRINT_PREFERENCES TIME_LAPSE_CAMERA=1");
        CHECK(plugin.enabled_writes == 0);

        timelapse::set_recording(api, state, false, nullptr, count_failure);
        REQUIRE(api.gcodes.size() == 2);
        CHECK(api.gcodes[1] == "SET_PRINT_PREFERENCES TIME_LAPSE_CAMERA=0");
        CHECK(failures == 0);
    }

    SECTION("the plugin's global setting") {
        state.set_printer_type_sync("Voron 2.4");
        state.set_timelapse_available(true);
        state.set_timelapse_default_enabled(true);
        UpdateQueue::instance().drain_until_empty();
        REQUIRE(lv_subject_get_int(enabled) == 1);

        timelapse::set_recording(api, state, false, nullptr, count_failure);
        UpdateQueue::instance().drain_until_empty();
        CHECK(plugin.enabled_writes == 1);
        CHECK_FALSE(plugin.last_enabled);
        CHECK(api.gcodes.empty());
        CHECK(lv_subject_get_int(enabled) == 0);
        CHECK(failures == 0);
    }

    SECTION("nothing, which is an error") {
        state.set_printer_type_sync("Voron 2.4");
        state.set_timelapse_available(false);
        UpdateQueue::instance().drain_until_empty();

        timelapse::set_recording(api, state, true, nullptr, count_failure);
        CHECK(failures == 1);
        CHECK(api.gcodes.empty());
        CHECK(plugin.enabled_writes == 0);
    }
}
