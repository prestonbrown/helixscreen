// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Power-loss recovery offers, asserted through the controller's one-shot latch.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/plr_offer_controller_test_access.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/scoped_env.h"
#include "app_globals.h"
#include "connection_state.h"
#include "core/update_queue.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "plr_offer_controller.h"
#include "plr_plugin_rpc.h"
#include "plr_profile.h"
#include "print_lifecycle_state.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "test_helpers/printer_state_test_access.h"

#include <initializer_list>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrintJobState;
using helix::PrintStartPhase;
using helix::ui::PlrOfferController;
using json = nlohmann::json;

namespace {

bool was_offered(const PlrOfferController& controller) {
    return PlrOfferControllerTestAccess::prompted(controller);
}

class PlrOfferPreparingFixture : public LVGLTestFixture {
  public:
    PlrOfferPreparingFixture() {
        // The controller observes wizard_active, an app-globals subject. A UI
        // fixture's teardown deinitializes those, and this fixture is not one,
        // so it initializes them itself (idempotent when they are up).
        app_globals_init_subjects();
        auto& ps = get_printer_state();
        // The global PrinterState is shared across the shard: reset and
        // re-init, or a prior case's subjects decide this one's answers.
        PrinterStateTestAccess::reset(ps);
        ps.init_subjects(false);
        if (ps.print_state().has_preparing_job()) {
            ps.print_state().retire_preparing(helix::PreparingExit::Superseded);
        }
        // A validated Snapmaker snapshot: the passive backend, so availability
        // needs no probe and the offer decision reduces to the idle signal.
        ps.update_from_status(
            json{{"print_stats", {{"state", "standby"}}},
                 {"virtual_sdcard",
                  {{"pl_env_valid", true}, {"file_path", "gcodes/interrupted.gcode"}}}});
        ps.print_state().set_print_start_state(PrintStartPhase::IDLE, "", 0);
        settle();
        REQUIRE(ps.print_state().is_plr_snapshot_valid());
        REQUIRE_FALSE(ps.print_state().pl_recovery_file().empty());
    }

    ~PlrOfferPreparingFixture() override {
        auto& ps = get_printer_state();
        if (ps.print_state().has_preparing_job()) {
            ps.print_state().retire_preparing(helix::PreparingExit::Superseded);
        }
        ps.print_state().set_print_start_state(PrintStartPhase::IDLE, "", 0);
        helix::test::set_wire_state(ps, PrintJobState::STANDBY);
        settle();
    }

    /// set_print_start_state defers, and its callback republishes the lifecycle.
    static void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

} // namespace

// was_interrupted is also true during every normal print, so the idle gate is what scopes the
// Qidi offer to a boot after power loss.

namespace {

class QidiPlrOfferFixture : public LVGLTestFixture {
  public:
    QidiPlrOfferFixture() {
        auto& ps = get_printer_state();
        PrinterStateTestAccess::reset(ps);
        ps.init_subjects(false);
        // Discovery found the stock macros (set_hardware's half), then the
        // boot status carried the still-true was_interrupted a power loss
        // leaves behind (update_from_status's half).
        lv_subject_set_int(ps.print_state().get_plr_resume_macro_subject(), 1);
        ps.update_from_status(
            json{{"print_stats", {{"state", "standby"}}},
                 {"save_variables", {{"variables", {{"was_interrupted", true}}}}}});
        ps.print_state().set_print_start_state(PrintStartPhase::IDLE, "", 0);
        // Discovery's plugin check answered: no plugin.
        ps.plugin_status_state().set_features({});
        settle();
        REQUIRE(ps.print_state().is_plr_interrupted_flag());
    }

    ~QidiPlrOfferFixture() override {
        auto& ps = get_printer_state();
        ps.print_state().set_print_start_state(PrintStartPhase::IDLE, "", 0);
        helix::test::set_wire_state(ps, PrintJobState::STANDBY);
        settle();
    }

    static void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

} // namespace

TEST_CASE_METHOD(QidiPlrOfferFixture, "Qidi PLR waits for discovery's plugin check",
                 "[plr][qidi]") {
    // The flag arrives with the first status, seconds before the plugin check
    // answers; a prompt shown then keeps the legacy resume even when the plugin
    // turns out to serve this printer.
    auto& ps = get_printer_state();
    PrinterStateTestAccess::reset(ps);
    ps.init_subjects(false);
    lv_subject_set_int(ps.print_state().get_plr_resume_macro_subject(), 1);
    ps.update_from_status(json{{"print_stats", {{"state", "standby"}}},
                               {"save_variables", {{"variables", {{"was_interrupted", true}}}}}});
    settle();

    PlrOfferController controller;
    settle();
    REQUIRE_FALSE(was_offered(controller));

    ps.plugin_status_state().set_features({});
    settle();
    CHECK(was_offered(controller));
}

TEST_CASE_METHOD(QidiPlrOfferFixture, "Qidi PLR: a disconnect reset lets a reconnect re-offer",
                 "[plr][qidi]") {
    auto& ps = get_printer_state();

    // CONNECTED before construction: the controller seeds its connection
    // baseline from the live subject, so only then does the drop below count
    // as a CONNECTED -> not-CONNECTED edge.
    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::CONNECTED));

    PlrOfferController controller;
    settle();
    REQUIRE(was_offered(controller));

    // Printer drops: the controller must force the PLR subjects back to 0, or
    // the subjects' same-value guard swallows the reconnect's identical
    // status and no observer ever fires again.
    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::DISCONNECTED));
    settle();
    CHECK_FALSE(ps.print_state().is_plr_resume_macro_present());
    CHECK_FALSE(ps.print_state().is_plr_interrupted_flag());

    // Reconnect: discovery re-runs (the macro subject) and the boot status
    // re-arrives (was_interrupted), each a genuine 0 -> 1 edge back into the
    // observers, so the one-shot latch re-arms and the offer fires again.
    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::CONNECTED));
    lv_subject_set_int(ps.print_state().get_plr_resume_macro_subject(), 1);
    ps.update_from_status(json{{"save_variables", {{"variables", {{"was_interrupted", true}}}}}});
    ps.plugin_status_state().set_features({});
    settle();

    CHECK(was_offered(controller));
}

namespace {
void discover_macros(helix::PrinterState& ps, std::initializer_list<const char*> macros) {
    helix::PrinterDiscovery hw;
    json objects = json::array();
    for (const char* macro : macros) {
        objects.push_back(std::string("gcode_macro ") + macro);
    }
    hw.parse_objects(objects);
    ps.set_hardware(std::move(hw));
}

json interrupted_frame(std::optional<std::string> last_file) {
    json vars = {{"was_interrupted", true}};
    if (last_file) {
        vars["last_file"] = *last_file;
    }
    return json{{"save_variables", {{"variables", vars}}}};
}
} // namespace

TEST_CASE_METHOD(QidiPlrOfferFixture,
                 "Saved-file veto: only a cleared name without detection withholds",
                 "[plr][qidi][saved-file]") {
    auto& ps = get_printer_state();
    const char* macro = "RESUME_INTERRUPTED";
    std::optional<std::string> saved;
    bool offered = true;
    SECTION("detection macro, empty name") {
        macro = "DETECT_INTERRUPTION";
        saved = "";
    }
    SECTION("no name on record") {}
    SECTION("empty name") {
        saved = "";
        offered = false;
    }
    discover_macros(ps, {macro});
    ps.update_from_status(interrupted_frame(saved));
    settle();

    PlrOfferController controller;
    settle();
    CHECK(was_offered(controller) == offered);
}

// HelixPrint plugin (GENERIC): the plugin's status reply is the availability
// signal, gated on the `plr` feature.

namespace {

class PluginPlrOfferFixture : public LVGLTestFixture {
  public:
    PluginPlrOfferFixture() {
        auto& ps = get_printer_state();
        PrinterStateTestAccess::reset(ps);
        ps.init_subjects(false);
        ps.update_from_status(json{{"print_stats", {{"state", "standby"}}}});
        ps.print_state().set_print_start_state(PrintStartPhase::IDLE, "", 0);
        set_plr_feature(true, true);
        settle();
    }

    ~PluginPlrOfferFixture() override {
        auto& ps = get_printer_state();
        ps.plugin_status_state().set_features({});
        ps.plugin_status_state().set_installed(false);
        lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                           static_cast<int>(ConnectionState::DISCONNECTED));
        settle();
    }

    static void set_plr_feature(bool available, bool enabled,
                                int version = helix::kPlrFeatureMinVersion) {
        auto& plugin = get_printer_state().plugin_status_state();
        helix::PluginFeatureEntry entry;
        entry.version = version;
        entry.available = available;
        entry.enabled = enabled;
        plugin.set_features({{helix::kPlrFeatureName, entry}});
        plugin.set_installed(true);
    }

    static helix::PlrPluginStatus offering(helix::PlrPluginBackend backend) {
        helix::PlrPluginStatus s;
        s.backend = backend;
        s.tier = 2;
        s.offer_available = true;
        helix::PlrSnapshotInfo snap;
        snap.filename = "part.gcode";
        s.snapshot = snap;
        return s;
    }

    static void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

} // namespace

namespace {

/// A mock printer as the app's API for one case. The destructor takes the global pointer back
/// even when a REQUIRE leaves the case early.
struct MockApi {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPIMock api{client, get_printer_state()};
    MockApi() {
        set_moonraker_api(&api);
    }
    ~MockApi() {
        set_moonraker_api(nullptr);
        get_printer_state().set_printer_type_sync("");
    }
};

helix::PluginFeatureMap not_listed_plr() {
    helix::PluginFeatureEntry entry;
    entry.version = helix::kPlrFeatureMinVersion;
    entry.available = false;
    entry.reason = "not_listed";
    return {{helix::kPlrFeatureName, entry}};
}

} // namespace

TEST_CASE_METHOD(PluginPlrOfferFixture, "Plugin PLR: a disconnect drops the plugin's answer",
                 "[plr][generic]") {
    auto& ps = get_printer_state();
    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::CONNECTED));
    PlrOfferController controller;
    settle();
    PlrOfferControllerTestAccess::plugin_status_arrived(controller,
                                                        offering(helix::PlrPluginBackend::Generic));
    settle();
    REQUIRE(PlrOfferControllerTestAccess::has_plugin_status(controller));

    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::DISCONNECTED));
    settle();
    CHECK_FALSE(PlrOfferControllerTestAccess::has_plugin_status(controller));
}

TEST_CASE_METHOD(PluginPlrOfferFixture, "Plugin PLR feature state reaches its subjects",
                 "[plr][generic][profile]") {
    auto& plugin = get_printer_state().plugin_status_state();
    CHECK(lv_subject_get_int(plugin.get_plr_feature_state_subject()) ==
          static_cast<int>(helix::PluginFeatureState::Ready));
    CHECK(lv_subject_get_int(plugin.get_plr_saving_enabled_subject()) == 1);

    set_plr_feature(true, false);
    CHECK(lv_subject_get_int(plugin.get_plr_feature_state_subject()) ==
          static_cast<int>(helix::PluginFeatureState::Disabled));
    CHECK(lv_subject_get_int(plugin.get_plr_saving_enabled_subject()) == 0);

    plugin.set_installed(false);
    CHECK(lv_subject_get_int(plugin.get_plr_feature_state_subject()) ==
          static_cast<int>(helix::PluginFeatureState::Absent));
}

namespace {

/// The connection and Klipper state the plugin status request waits for.
void set_link(helix::PrinterState& ps, ConnectionState conn, helix::KlippyState klippy) {
    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(conn));
    lv_subject_set_int(ps.network_state().get_klippy_state_subject(), static_cast<int>(klippy));
}

} // namespace

TEST_CASE_METHOD(PluginPlrOfferFixture,
                 "Plugin PLR asks the plugin once connected and Klipper is ready",
                 "[plr][generic]") {
    // The profile write re-reads the plugin's features; the mock answers with
    // the plr feature, as a real plugin does.
    helix::ScopedEnv plugin_env{"HELIX_MOCK_HELIX_PLUGIN", "1"};
    helix::ScopedEnv plr_env{"HELIX_MOCK_PLR", "generic"};
    auto& ps = get_printer_state();
    MockApi mock;
    auto conn = ConnectionState::CONNECTED;
    auto klippy = helix::KlippyState::STARTUP;
    SECTION("Klipper becomes ready second") {}
    SECTION("the connection comes second") {
        conn = ConnectionState::DISCONNECTED;
        klippy = helix::KlippyState::READY;
    }
    set_link(ps, conn, klippy);
    PlrOfferController controller;
    settle();
    CHECK(mock.client.call_count(helix::kPlrStatusRpc) == 0);

    set_link(ps, ConnectionState::CONNECTED, helix::KlippyState::READY);
    settle();
    CHECK(mock.client.call_count(helix::kPlrStatusRpc) == 1);
}

TEST_CASE_METHOD(PluginPlrOfferFixture,
                 "Plugin PLR: a failed status request lets the legacy QIDI macros offer",
                 "[plr][generic][qidi]") {
    auto& ps = get_printer_state();
    MockApi mock;
    lv_subject_set_int(ps.print_state().get_plr_resume_macro_subject(), 1);
    ps.update_from_status(json{{"save_variables", {{"variables", {{"was_interrupted", true}}}}}});
    mock.client.fail_next(helix::kPlrStatusRpc);
    // The profile write re-reads the features, from a mock with no plugin;
    // failing it keeps the plr feature Ready for this case.
    mock.client.fail_next("server.database.post_item");
    set_link(ps, ConnectionState::CONNECTED, helix::KlippyState::READY);
    PlrOfferController controller;
    settle();
    const int asked = mock.client.call_count(helix::kPlrStatusRpc);
    const int feature =
        lv_subject_get_int(ps.plugin_status_state().get_plr_feature_state_subject());
    REQUIRE(asked == 1);
    // Still Ready: only the failure, not a feature change, released the wait.
    REQUIRE(feature == static_cast<int>(helix::PluginFeatureState::Ready));
    CHECK(PlrOfferControllerTestAccess::prompted(controller));
    CHECK(PlrOfferControllerTestAccess::last_backend(controller) == helix::PlrBackendType::QIDI);
}

TEST_CASE_METHOD(PluginPlrOfferFixture,
                 "Plugin PLR rewrites the profile when discovery changes the printer type",
                 "[plr][generic][profile]") {
    helix::ScopedEnv plugin_env{"HELIX_MOCK_HELIX_PLUGIN", "1"};
    helix::ScopedEnv plr_env{"HELIX_MOCK_PLR", "generic"};
    auto& ps = get_printer_state();
    MockApi mock;
    ps.set_printer_type_sync("Qidi Q2");
    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::CONNECTED));
    PlrOfferController controller;
    settle();
    REQUIRE(mock.client.mock_db_get(helix::kPlrDbNamespace, helix::kPlrProfileKey)["tier"] == 2);

    ps.set_printer_type_sync("Voron 2.4");
    settle();
    const json profile = mock.client.mock_db_get(helix::kPlrDbNamespace, helix::kPlrProfileKey);
    CHECK(profile["tier"] == 0);
    CHECK(profile["backend"] == "generic");
}

TEST_CASE_METHOD(PluginPlrOfferFixture, "Plugin PLR does not offer without room to lift",
                 "[plr][generic]") {
    helix::ScopedEnv plugin_env{"HELIX_MOCK_HELIX_PLUGIN", "1"};
    helix::ScopedEnv plr_env{"HELIX_MOCK_PLR", "generic"};
    helix::ScopedEnv fail_env{"HELIX_MOCK_PLR_FAIL", "no_lift_room"};
    auto& ps = get_printer_state();
    MockApi mock;
    set_link(ps, ConnectionState::DISCONNECTED, helix::KlippyState::READY);
    PlrOfferController controller;
    settle();
    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::CONNECTED));
    settle();
    const int asks = mock.client.call_count(helix::kPlrStatusRpc);
    // A Klipper edge after the answer: the answer stands, nothing asks again.
    lv_subject_set_int(ps.network_state().get_klippy_state_subject(),
                       static_cast<int>(helix::KlippyState::STARTUP));
    lv_subject_set_int(ps.network_state().get_klippy_state_subject(),
                       static_cast<int>(helix::KlippyState::READY));
    settle();
    const int asks_after = mock.client.call_count(helix::kPlrStatusRpc);
    CHECK(asks == 1);
    CHECK(asks_after == 1);
    CHECK(PlrOfferControllerTestAccess::has_plugin_status(controller));
    CHECK_FALSE(was_offered(controller));
}

TEST_CASE_METHOD(PluginPlrOfferFixture,
                 "Plugin PLR offers a waiting snapshot with saving switched off",
                 "[plr][generic]") {
    helix::ScopedEnv plugin_env{"HELIX_MOCK_HELIX_PLUGIN", "1"};
    helix::ScopedEnv plr_env{"HELIX_MOCK_PLR", "generic"};
    auto& ps = get_printer_state();
    MockApi mock;
    mock.client.mock_db_set(helix::kPlrDbNamespace, helix::kPlrUserKey,
                            helix::plr_user_json(false));
    REQUIRE(mock.client.impl().mock_plr_interrupted());
    // The features answer the plugin gives in that state.
    helix::plr_rpc::refresh_features(mock.api);
    settle();
    auto& plugin = ps.plugin_status_state();
    CHECK(lv_subject_get_int(plugin.get_plr_saving_enabled_subject()) == 0);
    REQUIRE(lv_subject_get_int(plugin.get_plr_feature_state_subject()) ==
            static_cast<int>(helix::PluginFeatureState::Ready));

    set_link(ps, ConnectionState::CONNECTED, helix::KlippyState::READY);
    PlrOfferController controller;
    settle();
    CHECK(was_offered(controller));
}

TEST_CASE_METHOD(PluginPlrOfferFixture,
                 "Plugin PLR leaves an identical stored profile and re-reads the features",
                 "[plr][generic][profile]") {
    // A second screen on a printer another screen already listed: nothing to
    // write, but this screen's features map was read before the profile landed.
    auto& ps = get_printer_state();
    MockApi mock;
    ps.plugin_status_state().set_features(not_listed_plr());
    ps.set_printer_type_sync("Qidi Q2");
    mock.client.mock_db_set(helix::kPlrDbNamespace, helix::kPlrProfileKey,
                            helix::plr_profile_json(helix::plr_resolve_profile(
                                PrinterDetector::get_plr_block("Qidi Q2"), helix::PlrUserOverride{},
                                helix::PlrHomingCheck{}, true)));
    const int status_reads = mock.client.call_count("server.helix.status");
    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::CONNECTED));
    PlrOfferController controller;
    settle();
    CHECK(mock.client.call_count("server.database.get_item") >= 1);
    CHECK(mock.client.call_count("server.database.post_item") == 0);
    CHECK(mock.client.call_count("server.helix.status") > status_reads);
}

TEST_CASE_METHOD(PluginPlrOfferFixture, "Plugin PLR writes the profile again after a failed write",
                 "[plr][generic][profile]") {
    auto& ps = get_printer_state();
    MockApi mock;
    ps.plugin_status_state().set_features(not_listed_plr());
    ps.set_printer_type_sync("Qidi Q2");
    mock.client.fail_next("server.database.post_item");
    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::CONNECTED));
    PlrOfferController controller;
    settle();
    REQUIRE(mock.client.call_count("server.database.post_item") == 1);
    REQUIRE(mock.client.mock_db_get(helix::kPlrDbNamespace, helix::kPlrProfileKey).is_null());

    // The next plugin probe answer is the next opportunity.
    ps.plugin_status_state().set_features(not_listed_plr());
    settle();
    const json profile = mock.client.mock_db_get(helix::kPlrDbNamespace, helix::kPlrProfileKey);
    REQUIRE(profile.is_object());
    CHECK(profile["tier"] == 2);
}

// A host-stack restart under a running print: the plugin can push its offering
// status before print_stats reports standby, so the lifecycle still reads the
// dead job when the offer is first evaluated.

TEST_CASE_METHOD(PluginPlrOfferFixture,
                 "Plugin PLR offers once the dead job's lifecycle drops to idle",
                 "[plr][generic][print_state]") {
    auto& ps = get_printer_state();
    helix::test::set_wire_state(ps, PrintJobState::PRINTING);
    settle();
    PlrOfferController controller;
    settle();

    PlrOfferControllerTestAccess::plugin_status_arrived(controller,
                                                        offering(helix::PlrPluginBackend::Generic));
    settle();
    CHECK(PlrOfferControllerTestAccess::offers_shown(controller) == 0);

    helix::test::set_wire_state(ps, PrintJobState::STANDBY);
    settle();
    CHECK(PlrOfferControllerTestAccess::offers_shown(controller) == 1);

    // The user answered the prompt. A later job dropping to idle on the same
    // connection does not ask again.
    helix::test::set_wire_state(ps, PrintJobState::PRINTING);
    settle();
    helix::test::set_wire_state(ps, PrintJobState::STANDBY);
    settle();
    CHECK(PlrOfferControllerTestAccess::offers_shown(controller) == 1);
}

TEST_CASE_METHOD(PlrOfferPreparingFixture,
                 "Snapmaker PLR does not offer when a paused print is reset to idle",
                 "[plr][print_state]") {
    // The U1's restart-from-beginning sends SDCARD_RESET_FILE and
    // CANCEL_PRINT_BASE: Paused drops straight to standby while pl_env_valid
    // may still read true.
    auto& ps = get_printer_state();
    helix::test::set_wire_state(ps, PrintJobState::PAUSED);
    settle();
    PlrOfferController controller;
    settle();
    REQUIRE(PlrOfferControllerTestAccess::offers_shown(controller) == 0);

    helix::test::set_wire_state(ps, PrintJobState::STANDBY);
    settle();
    REQUIRE(ps.print_state().get_print_lifecycle() == PrintState::Idle);
    CHECK(PlrOfferControllerTestAccess::offers_shown(controller) == 0);
}

TEST_CASE_METHOD(PluginPlrOfferFixture,
                 "Creality PLR probes once the dead job's lifecycle drops to idle",
                 "[plr][print_state]") {
    // The probe is refused outside standby, so a capability edge that lands
    // while the lifecycle still reads the dead job must be retried.
    auto& ps = get_printer_state();
    MockApi mock;
    helix::test::set_wire_state(ps, PrintJobState::PRINTING);
    settle();
    PlrOfferController controller;
    settle();

    ps.update_from_status(json{{"print_stats", {{"power_loss", 0}}}});
    settle();
    REQUIRE(lv_subject_get_int(ps.print_state().get_plr_power_loss_signal_subject()) == 1);
    const int while_printing = mock.client.call_count(helix::kCrealityDetectRpc);

    helix::test::set_wire_state(ps, PrintJobState::STANDBY);
    settle();
    const int after_idle = mock.client.call_count(helix::kCrealityDetectRpc);
    CHECK(while_printing == 0);
    CHECK(after_idle == 1);
}

TEST_CASE_METHOD(PluginPlrOfferFixture,
                 "Plugin PLR offers where the firmware's own restore is switched off",
                 "[plr][generic][firmware_prompt]") {
    auto& ps = get_printer_state();
    helix::PrinterDiscovery zmod;
    zmod.parse_objects(json::array({"gcode_macro _ZRESTORE", "gcode_macro _ZRESTORE_OK"}));
    ps.set_hardware(std::move(zmod));
    const int restore = GENERATE(0, 1);
    CAPTURE(restore);
    ps.update_from_status(json{{"save_variables", {{"variables", {{"save_restore", restore}}}}}});
    settle();

    PlrOfferController controller;
    settle();
    PlrOfferControllerTestAccess::plugin_status_arrived(controller,
                                                        offering(helix::PlrPluginBackend::Generic));
    settle();
    CHECK(was_offered(controller) == (restore == 0));

    ps.update_from_status(json{{"save_variables", {{"variables", json::object()}}}});
    ps.set_hardware(helix::PrinterDiscovery{});
    settle();
}

TEST_CASE_METHOD(PluginPlrOfferFixture,
                 "A dropped connection resets the firmware's restore switch to its default",
                 "[plr][generic][firmware_prompt]") {
    auto& ps = get_printer_state();
    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::CONNECTED));
    PlrOfferController controller;
    settle();
    ps.update_from_status(json{{"save_variables", {{"variables", {{"save_restore", 0}}}}}});
    settle();
    REQUIRE(lv_subject_get_int(ps.print_state().get_plr_firmware_restore_saving_subject()) == 0);

    // The next session's printer may never send save_variables: it reads as on.
    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::DISCONNECTED));
    settle();
    CHECK(lv_subject_get_int(ps.print_state().get_plr_firmware_restore_saving_subject()) == 1);
}
