// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_discovery_klippy_gate.cpp
 * @brief Tests for Klippy-readiness gate in the discovery sequence
 *
 * Verifies that the real MoonrakerDiscoverySequence checks klippy_state
 * via server.info BEFORE calling printer.objects.list, and aborts
 * discovery when Klippy is not ready (STARTUP/ERROR states).
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_env.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_auth.h"
#include "moonraker_client_mock.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "standard_macros.h"
#include "test_helpers/mock_client_subclass.h"
#include "timelapse_state.h"

#include <algorithm>
#include <atomic>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "../catch_amalgamated.hpp"

/**
 * @brief Test subclass that exposes the base class discover_printer()
 *
 * MoonrakerClientMock overrides discover_printer() with mock logic.
 * This subclass provides access to the REAL discovery sequence
 * (MoonrakerClient::discover_printer → discovery_.start()) while
 * still routing send_jsonrpc() through the mock handler dispatch.
 */
class TestDiscoveryClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;

    /**
     * @brief Run the REAL discovery sequence (not the mock override)
     *
     * Calls MoonrakerClient::discover_printer which calls discovery_.start(),
     * exercising the real discovery sequence code. send_jsonrpc() calls
     * within the sequence are dispatched through the mock handler registry.
     */
    void discover_printer_real(helix::SharedCallback<void()> on_complete,
                               helix::SharedCallback<void(const std::string&)> on_error) {
        MoonrakerClient::discover_printer(on_complete, on_error);
    }
};

TEST_CASE("Discovery proceeds only when Klippy is ready or shut down", "[discovery][klippy_gate]") {
    using KS = MoonrakerClientMock::KlippyState;
    const auto [state, proceeds, reason_word] = GENERATE(table<KS, bool, std::string>({
        {KS::READY, true, ""},
        {KS::SHUTDOWN, true, ""},
        {KS::STARTUP, false, "startup"},
        {KS::ERROR, false, "error"},
    }));
    LVGLTestFixture fixture;
    get_printer_state().init_subjects(false);
    get_printer_state().network_state().reset_klippy_state_freshness();

    helix::testing::ShutdownFirst<TestDiscoveryClient> client;
    client.set_klippy_state(state);

    bool completed = false;
    std::string error_reason;
    bool errored = false;
    client.discover_printer_real([&completed]() { completed = true; },
                                 [&errored, &error_reason](const std::string& reason) {
                                     errored = true;
                                     error_reason = reason;
                                 });

    REQUIRE(completed == proceeds);
    REQUIRE(errored == !proceeds);
    REQUIRE(error_reason.find(reason_word) != std::string::npos);

    if (state == KS::SHUTDOWN) {
        // The state and printer.info's reason are seeded without a webhooks frame.
        helix::ui::UpdateQueue::instance().drain();
        CHECK(static_cast<helix::KlippyState>(lv_subject_get_int(
                  get_printer_state().network_state().get_klippy_state_subject())) ==
              helix::KlippyState::SHUTDOWN);
        CHECK(get_printer_state().network_state().get_klippy_fault_message() ==
              "Printer has been shut down");
    }
}

// Status claims settled before the hardware callback (OpenAMS)

namespace {

/// The real discovery sequence against a printer that lists oams_manager
/// as its only filament system. The claim query is answered with @c claim_reply as the
/// manager's status, or failed while it is null. Every method sent is
/// recorded in order, and the subscribe request's params are kept.
class ClaimQueryClient : public TestDiscoveryClient {
  public:
    using MoonrakerClientMock::send_jsonrpc;
    using TestDiscoveryClient::TestDiscoveryClient;

    helix::RequestId
    send_jsonrpc(const std::string& method, const json& params,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms,
                 bool silent,
                 std::optional<helix::rpc_error_policy::CallerIntent> intent) override {
        const bool claim_query = method == "printer.objects.query" && params.contains("objects") &&
                                 params["objects"].contains("oams_manager");
        methods.push_back(claim_query ? "claim_query" : method);
        if (claim_query) {
            if (claim_reply.is_null()) {
                MoonrakerError error;
                error.message = "Request timed out";
                error_cb(error);
            } else {
                success_cb(json{{"result", {{"status", {{"oams_manager", claim_reply}}}}}});
            }
            return 1;
        }
        if (method == "printer.objects.list" && success_cb) {
            success_cb = [inner = std::move(success_cb)](const json& response) {
                // The mock ships Happy Hare's "mmu", which would claim the
                // printer before OpenAMS is asked.
                json listed = response;
                json objects = json::array();
                for (const auto& object : listed["result"]["objects"]) {
                    if (object != "mmu") {
                        objects.push_back(object);
                    }
                }
                objects.push_back("oams_manager");
                listed["result"]["objects"] = objects;
                inner(listed);
            };
        }
        if (method == "printer.objects.subscribe") {
            subscribe_params = params;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

    [[nodiscard]] long index_of(const std::string& method) const {
        auto it = std::find(methods.begin(), methods.end(), method);
        return it == methods.end() ? -1 : static_cast<long>(it - methods.begin());
    }

    json claim_reply;
    std::vector<std::string> methods;
    json subscribe_params;
};

struct ClaimRun {
    int callbacks = 0;
    std::vector<helix::AmsType> ams_types;
    bool completed = false;
};

ClaimRun run_discovery(ClaimQueryClient& client) {
    ClaimRun run;
    client.set_on_hardware_discovered([&run](const helix::PrinterDiscovery& hw) {
        ++run.callbacks;
        run.ams_types.clear();
        for (const auto& system : hw.detected_ams_systems()) {
            run.ams_types.push_back(system.type);
        }
    });
    client.discover_printer_real([&run]() { run.completed = true; },
                                 [](const std::string& reason) { FAIL(reason); });
    return run;
}

} // namespace

TEST_CASE("Discovery settles the OpenAMS claim before the hardware callback",
          "[discovery][klippy_gate][openams]") {
    LVGLTestFixture fixture;
    helix::testing::ShutdownFirst<ClaimQueryClient> client(
        MoonrakerClientMock::PrinterType::VORON_24);
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);

    SECTION("a v1 manager claims the printer and is subscribed") {
        client.claim_reply = json{{"api_version", 1}, {"schema", "openams.manager"}};
        const ClaimRun run = run_discovery(client);

        REQUIRE(run.completed);
        REQUIRE(client.index_of("claim_query") >= 0);
        // Sent straight from the object list, ahead of every later request.
        CHECK(client.index_of("claim_query") == client.index_of("printer.objects.list") + 1);
        CHECK(client.index_of("claim_query") < client.index_of("printer.objects.subscribe"));
        CHECK(run.callbacks == 1);
        CHECK(run.ams_types == std::vector<helix::AmsType>{helix::AmsType::OPENAMS});
        REQUIRE(client.subscribe_params.contains("objects"));
        CHECK(client.subscribe_params["objects"].contains("oams_manager"));
    }

    SECTION("a failed query leaves it unclaimed and still fires the callback") {
        client.claim_reply = nullptr;
        const ClaimRun run = run_discovery(client);

        REQUIRE(run.completed);
        CHECK(run.callbacks == 1);
        CHECK(run.ams_types.empty());
        CHECK_FALSE(client.subscribe_params["objects"].contains("oams_manager"));
    }

    SECTION("a manager that predates the API leaves it unclaimed") {
        client.claim_reply = json{{"current_group", "T0"}};
        const ClaimRun run = run_discovery(client);

        REQUIRE(run.completed);
        CHECK(run.callbacks == 1);
        CHECK(run.ams_types.empty());
        CHECK_FALSE(client.subscribe_params["objects"].contains("oams_manager"));
    }
}

// Every step of the chain drops a reply from a dead pass

namespace {

struct HeldStep {
    const char* name;
    const char* method;
    int skip;         ///< occurrences of @c method let through first
    bool mcu_query;   ///< printer.objects.query of an MCU object
    bool claim_query; ///< printer.objects.query of the claim
    bool fail;        ///< replay through the error callback
    json reply;
};

/// Holds the replies of one step instead of delivering them, for replay later.
class HeldStepClient : public ClaimQueryClient {
  public:
    explicit HeldStepClient(const HeldStep& step)
        : ClaimQueryClient(MoonrakerClientMock::PrinterType::VORON_24), step_(step) {}

    helix::RequestId send_jsonrpc(const std::string& method, const json& params,
                                  helix::SharedCallback<void(const json&)> cb) override {
        ++rpcs;
        if (should_hold(method, params)) {
            held_success.push_back(std::move(cb));
            return 1;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(cb));
    }

    helix::RequestId
    send_jsonrpc(const std::string& method, const json& params,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms,
                 bool silent,
                 std::optional<helix::rpc_error_policy::CallerIntent> intent) override {
        ++rpcs;
        if (should_hold(method, params)) {
            held_success.push_back(std::move(success_cb));
            held_error.push_back(std::move(error_cb));
            return 1;
        }
        if (method == "server.info") {
            // The mock's component list has no timelapse, so its settings query never goes out.
            success_cb = [inner = std::move(success_cb)](const json& response) {
                json with_timelapse = response;
                with_timelapse["result"]["components"].push_back("timelapse");
                inner(with_timelapse);
            };
        }
        return ClaimQueryClient::send_jsonrpc(method, params, std::move(success_cb),
                                              std::move(error_cb), timeout_ms, silent, intent);
    }

    uint64_t connection_generation() const override {
        return ClaimQueryClient::connection_generation() + generation_bump;
    }

    bool holding = true;
    uint64_t generation_bump = 0;
    long rpcs = 0;
    std::vector<helix::SharedCallback<void(const json&)>> held_success;
    std::vector<helix::SharedCallback<void(const MoonrakerError&)>> held_error;

  private:
    bool should_hold(const std::string& method, const json& params) {
        if (!holding || method != step_.method) {
            return false;
        }
        const json* objects =
            params.is_object() && params.contains("objects") ? &params["objects"] : nullptr;
        const bool is_claim = objects && objects->contains("oams_manager");
        const bool is_mcu =
            objects && !objects->empty() && objects->begin().key().rfind("mcu", 0) == 0;
        if (step_.claim_query != is_claim || step_.mcu_query != is_mcu) {
            return false;
        }
        return seen_++ >= step_.skip;
    }

    HeldStep step_;
    int seen_ = 0;
};

enum class PassState { Live, Superseded, Reconnected };

} // namespace

TEST_CASE("A discovery step acts on its reply only while its pass is current",
          "[discovery][klippy_gate]") {
    LVGLTestFixture fixture;
    get_printer_state().init_subjects(false);

    const json objects_reply = {{"result", {{"objects", {"extruder"}}}}};
    const json server_reply = {{"result", {{"moonraker_version", "v0.9.3"}}}};
    const json printer_reply = {{"result", {{"hostname", "held"}}}};
    const HeldStep step = GENERATE_COPY(values<HeldStep>({
        {"identify reply", "server.connection.identify", 0, false, false, false,
         json{{"result", {{"connection_id", 7}}}}},
        {"identify failure", "server.connection.identify", 0, false, false, true, json()},
        {"klippy gate reply", "server.info", 0, false, false, false,
         json{{"result", {{"klippy_state", "ready"}}}}},
        {"klippy gate failure", "server.info", 0, false, false, true, json()},
        {"objects.list reply", "printer.objects.list", 0, false, false, false, objects_reply},
        {"objects.list failure", "printer.objects.list", 0, false, false, true, json()},
        {"claim reply", "printer.objects.query", 0, false, true, false,
         json{{"result", {{"status", json::object()}}}}},
        {"claim failure", "printer.objects.query", 0, false, true, true, json()},
        {"server.info reply", "server.info", 1, false, false, false, server_reply},
        {"server.info failure", "server.info", 1, false, false, true, json()},
        {"spoolman reply", "server.spoolman.status", 0, false, false, false,
         json{{"result", {{"spoolman_connected", false}}}}},
        {"spoolman failure", "server.spoolman.status", 0, false, false, true, json()},
        {"printer.info reply", "printer.info", 0, false, false, false, printer_reply},
        {"printer.info failure", "printer.info", 0, false, false, true, json()},
        {"mcu reply", "printer.objects.query", 0, true, false, false,
         json{{"result", {{"status", json::object()}}}}},
        {"mcu failure", "printer.objects.query", 0, true, false, true, json()},
        {"configfile reply", "printer.objects.query", 0, false, false, false,
         json{{"result",
               {{"status",
                 {{"configfile",
                   {{"settings", {{"virtual_sdcard", {{"auto_creator5_start", true}}}}}}}}}}}}},
        {"system_info reply", "machine.system_info", 0, false, false, false,
         json{{"result", {{"system_info", {{"distribution", {{"name", "HeldOS"}}}}}}}}},
        {"system_info failure", "machine.system_info", 0, false, false, true, json()},
        {"timelapse settings reply", "machine.timelapse.get_settings", 0, false, false, false,
         json{{"result", {{"enabled", true}}}}},
    }));
    const PassState pass = GENERATE(PassState::Live, PassState::Superseded, PassState::Reconnected);
    CAPTURE(step.name, static_cast<int>(pass));

    helix::testing::ShutdownFirst<HeldStepClient> client(step);
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client.set_mock_spoolman_enabled(true);

    int hardware_callbacks = 0;
    int failure_events = 0;
    client.set_on_hardware_discovered(
        [&hardware_callbacks](const helix::PrinterDiscovery&) { ++hardware_callbacks; });
    client.register_event_handler([&failure_events](const MoonrakerEvent& e) {
        failure_events += e.type == MoonrakerEventType::DISCOVERY_FAILED ? 1 : 0;
    });

    client.discover_printer_real([]() {}, [](const std::string&) {});
    REQUIRE_FALSE(client.held_success.empty());
    client.holding = false;

    if (pass == PassState::Superseded) {
        client.discover_printer_real([]() {}, [](const std::string&) {});
    } else if (pass == PassState::Reconnected) {
        client.generation_bump = 1;
    }

    get_printer_state().capabilities_state().set_spoolman_available(true);
    get_printer_state().set_timelapse_plugin_enabled(false);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    const auto observe = [&]() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        const helix::PrinterDiscovery hardware = client.hardware();
        const auto* timelapse =
            get_printer_state().profile_state().pre_print_option_set().find("timelapse");
        return std::make_tuple(client.rpcs, hardware_callbacks, failure_events,
                               get_printer_state().is_spoolman_available(), hardware.os_version(),
                               hardware.firmware_runs_start_macro_before_file(),
                               timelapse && timelapse->default_enabled);
    };
    const auto before = observe();

    if (step.fail) {
        MoonrakerError error;
        error.message = "Request timed out";
        for (auto& cb : client.held_error) {
            cb(error);
        }
    } else {
        for (auto& cb : client.held_success) {
            cb(step.reply);
        }
    }

    if (pass == PassState::Live) {
        CHECK(observe() != before);
    } else {
        CHECK(observe() == before);
    }
}

// A reply whose result is not what the step expects

TEST_CASE("Discovery completes when a step's reply carries a result it cannot read",
          "[discovery][klippy_gate][1293]") {
    LVGLTestFixture fixture;
    get_printer_state().init_subjects(false);
    helix::moonraker_auth::set_credential({"printer.lan", 7125, ""});

    // A string, null and an array are no object to read a member from. The fourth
    // is an object whose one member is not of the type the identify step reads.
    const json odd_result = GENERATE_COPY(
        values<json>({json("ok"), json(), json::array(), json{{"connection_id", "seven"}}}));
    // The steps whose success callback reads its reply: the identify, the
    // server.info that lists the components, and printer.info.
    struct Where {
        const char* method;
        int skip;
    };
    const Where where = GENERATE_COPY(values<Where>({
        {"server.connection.identify", 0},
        {"server.info", 1},
        {"printer.info", 0},
    }));
    CAPTURE(odd_result.dump(), where.method, where.skip);
    helix::testing::ShutdownFirst<HeldStepClient> client(HeldStep{
        where.method, where.method, where.skip, false, false, false, json{{"result", odd_result}}});
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client.set_mock_spoolman_enabled(true);

    int hardware_callbacks = 0;
    client.set_on_hardware_discovered(
        [&hardware_callbacks](const helix::PrinterDiscovery&) { ++hardware_callbacks; });

    {
        // A refused login leaves the screen unauthorized, for the next identify to clear.
        helix::ScopedEnv force_logins("HELIX_MOCK_FORCE_LOGINS", "1");
        client.holding = false;
        client.discover_printer_real([]() {}, [](const std::string&) {});
        REQUIRE(helix::moonraker_auth::unauthorized());
    }

    client.holding = true;
    bool completed = false;
    std::string error_reason;
    client.discover_printer_real(
        [&completed]() { completed = true; },
        [&error_reason](const std::string& reason) { error_reason = reason; });
    REQUIRE_FALSE(client.held_success.empty());
    client.holding = false;
    for (auto& cb : client.held_success) {
        cb(json{{"result", odd_result}});
    }
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK(completed);
    CHECK(error_reason.empty());
    CHECK(hardware_callbacks == 1);
    CHECK_FALSE(helix::moonraker_auth::unauthorized());
    helix::moonraker_auth::set_credential({});
}

TEST_CASE("A Spoolman or timelapse status reply sets the flag only when the screen can read it",
          "[discovery][klippy_gate][1293][timelapse]") {
    LVGLTestFixture fixture;
    get_printer_state().init_subjects(false);

    // The fourth reply is an object, but the flag each query reads is neither a
    // boolean nor a spelling of one.
    const auto [odd_reply, readable] = GENERATE(table<json, bool>({
        {json{{"result", "ok"}}, false},
        {json{{"result", nullptr}}, false},
        {json{{"result", json::array()}}, false},
        {json{{"result", {{"spoolman_connected", json::object()}, {"enabled", json::array()}}}},
         false},
        {json{
             {"result", {{"spoolman_connected", true}, {"enabled", true}, {"mode", "layermacro"}}}},
         true},
    }));
    const bool spoolman = GENERATE(true, false);
    CAPTURE(odd_reply.dump(), spoolman);
    helix::testing::ShutdownFirst<HeldStepClient> client(
        spoolman ? HeldStep{"spoolman reply", "server.spoolman.status", 0, false, false, false,
                            odd_reply}
                 : HeldStep{"timelapse settings reply", "machine.timelapse.get_settings", 0, false,
                            false, false, odd_reply});
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client.set_mock_spoolman_enabled(true);

    bool completed = false;
    client.discover_printer_real([&completed]() { completed = true; }, [](const std::string&) {});
    REQUIRE(completed);
    REQUIRE_FALSE(client.held_success.empty());

    // Each flag starts opposite to what the reply should leave.
    get_printer_state().capabilities_state().set_spoolman_available(!readable);
    get_printer_state().set_timelapse_mode(readable ? "" : "layermacro");
    get_printer_state().set_timelapse_plugin_enabled(true);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(get_printer_state().is_spoolman_available() == !readable);
    REQUIRE(helix::TimelapseState::instance().layer_mode() == !readable);

    client.holding = false;
    for (auto& cb : client.held_success) {
        cb(odd_reply);
    }
    helix::ui::UpdateQueue::instance().drain_until_empty();

    if (spoolman) {
        CHECK(get_printer_state().is_spoolman_available() == readable);
    } else {
        // The No Timelapse Frames warning fires only in Layer mode.
        CHECK(helix::TimelapseState::instance().layer_mode() == readable);
        const auto* timelapse =
            get_printer_state().profile_state().pre_print_option_set().find("timelapse");
        CHECK(timelapse != nullptr);
        if (!readable) {
            CHECK_FALSE((timelapse && timelapse->default_enabled));
        }
    }

    get_printer_state().capabilities_state().set_spoolman_available(false);
    get_printer_state().set_timelapse_plugin_enabled(false);
    helix::TimelapseState::instance().set_mode("");
}

TEST_CASE("The last MCU reply publishes what the fan-out gathered, whichever way it ended",
          "[discovery][klippy_gate][subscription]") {
    LVGLTestFixture fixture;
    get_printer_state().init_subjects(false);

    enum class Ending { LastSucceeds, LastFails, AllFail };
    const Ending ending = GENERATE(Ending::LastSucceeds, Ending::LastFails, Ending::AllFail);
    CAPTURE(static_cast<int>(ending));

    helix::testing::ShutdownFirst<HeldStepClient> client(
        HeldStep{"mcu", "printer.objects.query", 0, true, false, false, json::object()});
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);

    int completions = 0;
    client.discover_printer_real([&completions]() { ++completions; }, [](const std::string&) {});
    const std::vector<std::string> mcus = client.hardware().mcus();
    REQUIRE(mcus.size() >= 2);
    REQUIRE(client.held_success.size() == mcus.size());
    REQUIRE(completions == 0);

    MoonrakerError error;
    error.message = "Request timed out";
    std::vector<std::string> gathered;
    for (size_t i = 0; i < mcus.size(); ++i) {
        const bool last = i + 1 == mcus.size();
        if (ending == Ending::AllFail || (ending == Ending::LastFails && last)) {
            client.held_error[i](error);
            continue;
        }
        const std::string chip = "held_chip_" + std::to_string(i);
        gathered.push_back(chip);
        client.held_success[i](json{
            {"result",
             {{"status",
               {{mcus[i], {{"mcu_constants", {{"MCU", chip}}}, {"mcu_version", "v-held"}}}}}}}});
        CHECK(completions == (last ? 1 : 0));
    }

    CHECK(completions == 1);
    const helix::PrinterDiscovery hardware = client.hardware();
    std::vector<std::string> published = hardware.mcu_list();
    std::sort(published.begin(), published.end());
    CHECK(published == gathered);
    CHECK(hardware.mcu_versions().size() == gathered.size());
}

// Settings discovery reads from the printer

namespace {

/// The real discovery sequence with @c extra_settings merged into every
/// configfile.settings reply the mock serves.
class ConfigfileSettingsClient : public TestDiscoveryClient {
  public:
    using MoonrakerClientMock::send_jsonrpc;
    using TestDiscoveryClient::TestDiscoveryClient;

    helix::RequestId
    send_jsonrpc(const std::string& method, const json& params,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms,
                 bool silent,
                 std::optional<helix::rpc_error_policy::CallerIntent> intent) override {
        if (method == "printer.objects.query" && success_cb && params.contains("objects") &&
            params["objects"].contains("configfile")) {
            success_cb = [inner = std::move(success_cb), extra = extra_settings](const json& r) {
                json patched = r;
                auto& status = patched["result"]["status"];
                if (status.contains("configfile") && status["configfile"].contains("settings")) {
                    status["configfile"]["settings"].merge_patch(extra);
                }
                inner(patched);
            };
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

    json extra_settings = json::object();
};

} // namespace

TEST_CASE("Discovery reads the printer's settings from its config and server.info",
          "[discovery][klippy_gate][filament][start_macro][configured_tool_numbers]"
          "[plugin_fitcheck][2033]") {
    LVGLTestFixture fixture;
    struct Row {
        const char* name;
        json settings;    // merged into configfile.settings
        json server_info; // merged into server.info
        void (*check)(const helix::PrinterDiscovery&);
    };
    const Row rows[] = {
        {"a stock printer", json::object(), json::object(),
         [](const helix::PrinterDiscovery& hw) {
             CHECK(hw.sensor_toggle_command() == "SET_FILAMENT_SENSOR");
             // A stock virtual_sdcard streams the file from its first line.
             CHECK_FALSE(hw.firmware_runs_start_macro_before_file());
             CHECK_FALSE(hw.server_takes_print_start_tools());
             // Unset limits read as "config unread", which judges no file at all.
             REQUIRE(hw.fit_machine().has_value());
             CHECK_FALSE(hw.fit_machine()->kinematics.empty());
             CHECK(hw.fit_machine()->axis_max[0].value_or(0.0) > 0.0);
             CHECK(hw.build_volume().x_max > 0.0f);
         }},
        {"a SET_FILAMENT_SENSOR wrapper names the renamed builtin",
         {{"gcode_macro set_filament_sensor", {{"rename_existing", "_SET_FILAMENT_SENSOR"}}}},
         json::object(),
         [](const helix::PrinterDiscovery& hw) {
             CHECK(hw.sensor_toggle_command() == "_SET_FILAMENT_SENSOR");
         }},
        {"OpenCreator runs C5_PRINT_START before the file",
         {{"virtual_sdcard", {{"auto_creator5_start", true}}}},
         json::object(),
         [](const helix::PrinterDiscovery& hw) {
             CHECK(hw.firmware_runs_start_macro_before_file());
         }},
        {"configured tool numbers",
         {{"tool t0", {{"tool_number", 0}}}, {"tool t2", {{"tool_number", 5}}}},
         json::object(),
         [](const helix::PrinterDiscovery& hw) {
             const std::unordered_map<std::string, int> expected{{"t0", 0}, {"t2", 5}};
             CHECK(hw.configured_tool_numbers() == expected);
         }},
        {"server.info advertises print_start_tools",
         json::object(),
         {{"zmod", {{"features", nlohmann::json::array({"print_start_tools"})}}}},
         [](const helix::PrinterDiscovery& hw) { CHECK(hw.server_takes_print_start_tools()); }},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        helix::testing::ShutdownFirst<ConfigfileSettingsClient> client(
            MoonrakerClientMock::PrinterType::VORON_24);
        client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
        client.extra_settings = row.settings;
        client.set_mock_server_info_extra(row.server_info);
        REQUIRE_FALSE(client.hardware().fit_machine().has_value());

        // The backends are created at this callback, so server.info must be read by then.
        std::optional<bool> takes_tools_at_callback;
        client.set_on_hardware_discovered([&](const helix::PrinterDiscovery& hw) {
            takes_tools_at_callback = hw.server_takes_print_start_tools();
        });
        bool completed = false;
        client.discover_printer_real([&completed]() { completed = true; },
                                     [](const std::string& reason) { FAIL(reason); });
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(completed);

        const helix::PrinterDiscovery hw = client.hardware();
        CHECK(takes_tools_at_callback == hw.server_takes_print_start_tools());
        row.check(hw);
    }
}

TEST_CASE("A Centauri Carbon's Bed Screws runs the wrapped builtin, or stock without a wrapper",
          "[discovery][klippy_gate][screws_tilt]") {
    LVGLTestFixture fixture;
    const json wrapper = {
        {"gcode_macro screws_tilt_calculate", {{"rename_existing", "SCREWS_TILT_CALCULATE_BASE"}}}};
    // COSMOS's wrapper is bypassed: tare, its builtin, park.
    const std::vector<std::string> bypass = {"LOAD_CELL_CALIBRATE TARE=TRUE SAVE=TRUE",
                                             "SCREWS_TILT_CALCULATE_BASE", "G90",
                                             "G1 X128 Y220 Z20 F6000"};
    struct Row {
        const char* name;
        json settings;
        bool quick_action;             // the slot's button instead of the panel's call
        std::vector<std::string> sent; // the mock records a script line by line
    };
    const Row rows[] = {
        {"wrapper", wrapper, false, bypass},
        {"no wrapper", json::object(), false, {"SCREWS_TILT_CALCULATE"}},
        {"wrapper, quick action", wrapper, true, bypass},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        helix::testing::ShutdownFirst<ConfigfileSettingsClient> client(
            MoonrakerClientMock::PrinterType::VORON_24);
        client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
        client.extra_settings = row.settings;
        helix::PrinterState state;
        state.init_subjects(false);
        state.set_klippy_state_sync(helix::KlippyState::READY);
        MoonrakerAPI api(client, state);

        bool completed = false;
        client.discover_printer_real([&completed]() { completed = true; },
                                     [](const std::string& reason) { FAIL(reason); });
        REQUIRE(completed);
        if (row.quick_action) {
            helix::writable_hardware(api) = client.hardware();
        }
        StandardMacros::instance().init(row.quick_action ? api.hardware() : client.hardware(),
                                        "Elegoo Centauri Carbon");
        client.clear_gcode_script_history();
        if (row.quick_action) {
            CHECK(StandardMacros::instance().execute(StandardMacroSlot::ScrewsTilt, &api, nullptr,
                                                     nullptr));
        } else {
            api.advanced().calculate_screws_tilt([](const std::vector<ScrewTiltResult>&) {},
                                                 [](const MoonrakerError&) {});
        }
        StandardMacros::instance().reset();
        CHECK(client.gcode_script_history() == row.sent);
    }
}

TEST_CASE("Discovery stops at a refused login and reports it once", "[discovery][api-key]") {
    LVGLTestFixture fixture;
    helix::ScopedEnv force_logins("HELIX_MOCK_FORCE_LOGINS", "1");
    helix::moonraker_auth::set_credential({"printer.lan", 7125, ""});

    helix::testing::ShutdownFirst<TestDiscoveryClient> client;
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    std::vector<MoonrakerEventType> events;
    client.register_event_handler([&events](const MoonrakerEvent& e) { events.push_back(e.type); });

    for (int attempt = 0; attempt < 2; ++attempt) {
        bool completed = false;
        std::string error_reason;
        client.discover_printer_real(
            [&completed]() { completed = true; },
            [&error_reason](const std::string& reason) { error_reason = reason; });
        INFO("attempt " << attempt);
        CHECK_FALSE(completed);
        CHECK(error_reason == "Unauthorized");
    }

    // One report for the refusal, and no other error behind it: discovery asked nothing more.
    CHECK(events == std::vector<MoonrakerEventType>{MoonrakerEventType::LOGIN_REFUSED});
    CHECK(helix::moonraker_auth::unauthorized());
    helix::moonraker_auth::set_credential({});
}

TEST_CASE("A login fixed on the Moonraker side clears the refusal on the next identify",
          "[discovery][api-key]") {
    LVGLTestFixture fixture;
    helix::moonraker_auth::set_credential({"printer.lan", 7125, ""});
    helix::testing::ShutdownFirst<TestDiscoveryClient> client;
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    {
        helix::ScopedEnv force_logins("HELIX_MOCK_FORCE_LOGINS", "1");
        client.discover_printer_real([]() {}, [](const std::string&) {});
        REQUIRE(helix::moonraker_auth::unauthorized());
    }

    // trusted_clients now admits the screen; the reconnect keeps the same credential.
    bool completed = false;
    client.discover_printer_real([&completed]() { completed = true; }, [](const std::string&) {});
    CHECK(completed);
    CHECK_FALSE(helix::moonraker_auth::unauthorized());
    helix::moonraker_auth::set_credential({});
}
