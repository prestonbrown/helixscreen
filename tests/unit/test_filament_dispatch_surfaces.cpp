// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_dispatch_surfaces.cpp
 * @brief The AMS sidebar, runout dialog and bed drying on the shared filament dispatch ladder:
 *        backend, then macro, then raw G-code.
 */

#include "ui_ams_sidebar.h"
#include "ui_bed_drying_modal.h"
#include "ui_filament_runout_handler.h"
#include "ui_nav_manager.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/filament_runout_handler_test_access.h"
#include "../test_helpers/lane_material_backend.h"
#include "../test_helpers/load_filament_expression_default.h"
#include "../test_helpers/registered_backend.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "bed_drying_controller.h"
#include "core/update_queue.h"
#include "filament_op_execute.h"
#include "filament_op_router.h"
#include "macro_executor.h"
#include "macro_param_cache.h"
#include "macro_param_defaults.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "standard_macros.h"
#include "tool_state.h"

#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>

#include "../catch_amalgamated.hpp"

using helix::CachedMacroInfo;
using helix::MacroExecuteCallback;
using helix::MacroParamResult;
using helix::ui::AmsOperationSidebar;
using helix::ui::FilamentMacroOp;
using helix::ui::FilamentRunoutHandler;
using helix::ui::FilamentRunoutHandlerTestAccess;
using helix::ui::ParamPolicy;
using ParamValues = std::map<std::string, std::string>;

namespace {

/// Gcode the tier-3 load fallback must contain. execute_gcode() annotates the
/// script, so tests match on a substring rather than the whole string.
constexpr const char* kLoadFallbackMarker = "G1 E56";

/// AmsState as a sidebar test needs it: subjects up, no external spool, and
/// optionally a backend, all undone at scope exit.
struct AmsScope {
    explicit AmsScope(std::unique_ptr<helix::AmsBackend> backend = nullptr) {
        helix::AmsState::instance().init_subjects(true);
        helix::AmsState::instance().clear_external_spool_info();
        if (backend) {
            helix::AmsState::instance().set_backend(std::move(backend));
        }
    }
    ~AmsScope() {
        helix::AmsState::instance().set_backend(nullptr);
        helix::AmsState::instance().deinit_subjects();
    }
    AmsScope(const AmsScope&) = delete;
    AmsScope& operator=(const AmsScope&) = delete;
};

class DispatchSurfaceFixture : public LVGLTestFixture {
  public:
    DispatchSurfaceFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        state.set_klippy_state_sync(helix::KlippyState::READY);
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(mock_client, state);

        previous_api_ = get_moonraker_api();
        set_moonraker_api(api.get());

        // No AMS backend by default.
        helix::AmsState::instance().clear_backends();
        // Empty cache => MacroParamKnowledge::UNKNOWN for every macro, i.e. the
        // branch that WOULD prompt. That is deliberate: it is the only way to
        // prove ParamPolicy::Suppress actually suppresses something.
        helix::MacroParamCache::instance().clear();

        // Record prompts instead of raising a real modal — the prompt branch has
        // to be reachable in a binary with no screen.
        helix::ui::set_filament_param_prompter(
            [this](const std::string& macro, const CachedMacroInfo&, const ParamValues& prefill,
                   MacroExecuteCallback on_execute) {
                ++prompt_count;
                prompted_macro = macro;
                prompted_prefill = prefill;
                pending_execute = std::move(on_execute);
            });

        // Start each test with an empty skip-counter window.
        helix::async_lifetime::take_snapshot();
    }

    ~DispatchSurfaceFixture() override {
        helix::ui::set_filament_param_prompter({});
        set_moonraker_api(previous_api_);
        StandardMacros::instance().reset();
        helix::MacroParamCache::instance().clear();
        helix::AmsState::instance().clear_backends();
        helix::ui::UpdateQueue::instance().drain();
        helix::async_lifetime::take_snapshot();
        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        api.reset();
    }

    /// Give StandardMacros a real LOAD_FILAMENT / UNLOAD_FILAMENT to resolve.
    void configure_filament_macros() {
        helix::PrinterDiscovery hardware;
        nlohmann::json objects = {"extruder", "gcode_macro LOAD_FILAMENT",
                                  "gcode_macro UNLOAD_FILAMENT"};
        hardware.parse_objects(objects);
        StandardMacros::instance().reset();
        StandardMacros::instance().init(hardware);
        REQUIRE_FALSE(StandardMacros::instance().get(StandardMacroSlot::LoadFilament).is_empty());
    }

    /// Give StandardMacros a PURGE macro for the Purge slot.
    void configure_purge_macro() {
        helix::PrinterDiscovery hardware;
        hardware.parse_objects(nlohmann::json{"extruder", "gcode_macro PURGE"});
        StandardMacros::instance().reset();
        StandardMacros::instance().init(hardware);
        REQUIRE_FALSE(StandardMacros::instance().get(StandardMacroSlot::Purge).is_empty());
    }

    /// No macro configured anywhere. reset() keeps configured and fallback macros, so init()
    /// runs against bare hardware to drop them.
    void clear_filament_macros() {
        helix::PrinterDiscovery bare;
        nlohmann::json objects = {"extruder"};
        bare.parse_objects(objects);
        StandardMacros::instance().reset();
        StandardMacros::instance().init(bare);
        REQUIRE(StandardMacros::instance().get(StandardMacroSlot::LoadFilament).is_empty());
        REQUIRE(StandardMacros::instance().get(StandardMacroSlot::UnloadFilament).is_empty());
        REQUIRE(StandardMacros::instance().get(StandardMacroSlot::Purge).is_empty());
    }

    /// Seed MacroParamCache with gcode_macro bodies. populate_from_configfile()
    /// replaces the cache, so every macro a test needs goes in one call.
    static void cache_macros(std::initializer_list<std::pair<const char*, const char*>> macros) {
        nlohmann::json config;
        std::unordered_set<std::string> names;
        for (const auto& [name, gcode] : macros) {
            config[std::string("gcode_macro ") + name]["gcode"] = gcode;
            names.insert(name);
        }
        helix::MacroParamCache::instance().populate_from_configfile(config, names);
    }

    /// The extruder target Klipper reports, in degrees.
    void set_extruder_target(double degrees) {
        state.temperature_state().init_extruders({"extruder"});
        state.update_from_status({{"extruder", {{"target", degrees}}}});
    }

    [[nodiscard]] bool gcode_sent_containing(const std::string& needle) const {
        for (const auto& script : mock_client.gcode_script_history()) {
            if (script.find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    /// Callbacks dropped by an expired LifetimeToken since the last drain,
    /// counting ONLY the sidebar's own macro dispatch tags.
    ///
    /// take_snapshot().total is process-global: every AsyncLifetimeGuard in the
    /// binary feeds it, including background workers still in flight from an
    /// earlier test (AmsBackendAd5xIfs's 500ms zcolor debounce is the known
    /// one). Under load those land inside this test's measurement window and
    /// the total reads 5 where the sidebar contributed 1. Filtering to the tag
    /// under test is what makes the assertion deterministic — and it is a
    /// stronger claim than the total was, because it also pins WHICH producer
    /// skipped rather than accepting any skip as proof.
    [[nodiscard]] static uint64_t drain_skip_total() {
        uint64_t n = 0;
        for (const auto& e : helix::async_lifetime::take_snapshot().entries) {
            if (e.tag == "AmsOperationSidebar::load_macro" ||
                e.tag == "AmsOperationSidebar::unload_macro") {
                n += e.count;
            }
        }
        return n;
    }

    MoonrakerClientMock mock_client;
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;

    int prompt_count = 0;
    std::string prompted_macro;
    ParamValues prompted_prefill;
    MacroExecuteCallback pending_execute;

  private:
    helix::IMoonrakerAPI* previous_api_ = nullptr;
};

} // namespace

// A saved record with ask off runs unprompted; with ask on it prefills the prompt, and a
// suppressed surface still sends it. Values the caller knows outrank it, are sent without a
// prompt when they cover every parameter, and are never a guess for a macro with unknown
// parameters. A suppressed surface never sends computed values on its own.
TEST_CASE_METHOD(DispatchSurfaceFixture, "dispatch_filament_macro prompts, prefills or runs",
                 "[filament][dispatch][wiring][params][prefill][macro]") {
    constexpr const char* kUnknown = nullptr; ///< nothing cached for the macro
    constexpr const char* kTempOnly = "{% set TEMP = params.TEMP|default(200)|int %}\nG1 E10";
    constexpr const char* kTempSpeed = "{% set TEMP = params.TEMP|default(200)|int %}\n"
                                       "{% set SPEED = params.SPEED|default(50)|int %}\nG1 E10";
    constexpr const char* kTempLength = "{% set TEMP = params.TEMP|default(200)|int %}\n"
                                        "{% set LENGTH = params.LENGTH|default(50)|int %}\nG1 E10";
    constexpr const char* kExtruderLength =
        "{% set t = params.EXTRUDER_TEMP|default(220)|int %}\n"
        "{% set l = params.LENGTH|default(100)|float %}\nM109 S{t}\nG1 E{l} F300";
    constexpr const char* kExpression = helix::test::kLoadFilamentExpressionDefault;
    constexpr auto kPrompt = ParamPolicy::Prompt;
    constexpr auto kSuppress = ParamPolicy::Suppress;

    struct Row {
        const char* name;
        const char* macro;
        ParamValues saved;
        bool ask; ///< the saved record's ask-for-params
        ParamValues known;
        ParamPolicy policy;
        bool prompted;
        ParamValues values; ///< the prefill when prompted, else what runs
    };
    const Row row = GENERATE_COPY(values<Row>({
        {"suppress, unknown", kUnknown, {}, true, {}, kSuppress, false, {}},
        {"prompt, unknown", kUnknown, {}, true, {}, kPrompt, true, {}},
        {"takes no parameters", "G1 E50 F300", {}, true, {}, kPrompt, false, {}},
        {"saved, ask off",
         kTempSpeed,
         {{"TEMP", "210"}},
         false,
         {},
         kPrompt,
         false,
         {{"TEMP", "210"}}},
        {"saved, ask on",
         kTempSpeed,
         {{"TEMP", "210"}},
         true,
         {},
         kPrompt,
         true,
         {{"TEMP", "210"}}},
        {"suppressed sends saved",
         kTempOnly,
         {{"TEMP", "210"}},
         true,
         {},
         kSuppress,
         false,
         {{"TEMP", "210"}}},
        {"known over saved",
         kTempSpeed,
         {{"TEMP", "210"}, {"SPEED", "60"}},
         true,
         {{"TEMP", "220"}},
         kPrompt,
         true,
         {{"TEMP", "220"}, {"SPEED", "60"}}},
        {"saved and known, ask off",
         kTempLength,
         {{"LENGTH", "100"}, {"TEMP", "200"}},
         false,
         {{"TEMP", "250"}},
         kPrompt,
         false,
         {{"LENGTH", "100"}, {"TEMP", "250"}}},
        {"suppressed, known only", kTempOnly, {}, true, {{"TEMP", "250"}}, kSuppress, false, {}},
        // Only what the macro reads is sent.
        {"every parameter known",
         kExpression,
         {},
         true,
         {{"EXTRUDER_TEMP", "260"}, {"PURGE_TEMP", "260"}},
         kPrompt,
         false,
         {{"EXTRUDER_TEMP", "260"}}},
        {"one parameter nothing fills",
         kExtruderLength,
         {},
         true,
         {{"EXTRUDER_TEMP", "260"}},
         kPrompt,
         true,
         {{"EXTRUDER_TEMP", "260"}}},
        {"nothing known", kExpression, {}, true, {}, kPrompt, true, {}},
        {"known, unknown parameters",
         kUnknown,
         {},
         true,
         {{"EXTRUDER_TEMP", "260"}},
         kPrompt,
         true,
         {}},
    }));
    CAPTURE(row.name);
    if (row.macro)
        cache_macros({{"LOAD_FILAMENT", row.macro}});
    helix::MacroParamDefaults::instance().clear("LOAD_FILAMENT");
    if (!row.saved.empty()) {
        helix::MacroParamDefaultRecord record;
        record.values = row.saved;
        record.ask_for_params = row.ask;
        helix::MacroParamDefaults::instance().set("LOAD_FILAMENT", record);
    }

    int runs = 0;
    MacroParamResult received;
    const bool prompted = helix::ui::dispatch_filament_macro(
        "LOAD_FILAMENT", row.policy, /*tool_index=*/-1,
        [&](const MacroParamResult& result) {
            ++runs;
            received = result;
        },
        row.known);

    CHECK(prompted == row.prompted);
    CHECK(prompt_count == (row.prompted ? 1 : 0));
    CHECK(runs == (row.prompted ? 0 : 1));
    if (row.prompted) {
        CHECK(prompted_macro == "LOAD_FILAMENT");
        CHECK(prompted_prefill == row.values);
        REQUIRE(pending_execute);
        pending_execute({});
        CHECK(runs == 1);
    } else {
        CHECK(received.params == row.values);
        CHECK(received.variables.empty());
    }
}

// With no AMS backend the sidebar falls through to the configured macro, then raw G-code. A
// known temperature goes to the macro; one outside the hotend's range leaves the prompt empty.
TEST_CASE_METHOD(DispatchSurfaceFixture, "Sidebar load and unload reach the macro or raw G-code",
                 "[filament][dispatch][wiring][ams][prefill]") {
    constexpr const char* kLoad = helix::test::kLoadFilamentExpressionDefault;
    constexpr const char* kUnload =
        "{% set t = params.TEMP|default(200)|int %}\nM109 S{t}\nG1 E-60 F600";
    struct Row {
        const char* name;
        bool unload;
        bool configured;
        const char* macro; ///< cached body, or nullptr for unknown parameters
        double target;
        int lane_c;          ///< lane 1's material temperature, 0 for no backend
        double min_c, max_c; ///< 0: the printer's limits are left alone
        const char* prompted;
        const char* sent; ///< a script contains it; nullptr when the macro is prompted
    };
    const Row row = GENERATE_COPY(values<Row>({
        {"load macro", false, true, nullptr, 0, 0, 0, 0, "LOAD_FILAMENT", nullptr},
        {"load, no macro", false, false, nullptr, 0, 0, 0, 0, nullptr, kLoadFallbackMarker},
        {"unload macro", true, true, nullptr, 0, 0, 0, 0, "UNLOAD_FILAMENT", nullptr},
        {"load, live target", false, true, kLoad, 260, 0, 0, 0, nullptr,
         "LOAD_FILAMENT EXTRUDER_TEMP=260"},
        {"unload, live target", true, true, kUnload, 250, 0, 0, 0, nullptr,
         "UNLOAD_FILAMENT TEMP=250"},
        {"heater off, lane material", false, true, kLoad, 0, 240, 0, 0, nullptr,
         "LOAD_FILAMENT EXTRUDER_TEMP=240"},
        // A paused printer holds its nozzle at a standby below the minimum.
        {"standby below the minimum", false, true, kLoad, 140, 0, 180, 0, "LOAD_FILAMENT", nullptr},
        {"material over the hotend's max", false, true, kLoad, 0, 290, 0, 280, "LOAD_FILAMENT",
         nullptr},
    }));
    CAPTURE(row.name);
    if (row.configured)
        configure_filament_macros();
    else
        clear_filament_macros();
    if (row.macro)
        cache_macros({{row.unload ? "UNLOAD_FILAMENT" : "LOAD_FILAMENT", row.macro}});
    auto limits = api->get_safety_limits();
    if (row.min_c > 0)
        limits.min_extrude_temp_celsius = row.min_c;
    if (row.max_c > 0)
        limits.set_max_temp_for("extruder", row.max_c);
    api->set_safety_limits(limits);
    set_extruder_target(row.target);
    std::unique_ptr<helix::AmsBackend> backend;
    if (row.lane_c)
        backend = std::make_unique<helix::test::LaneMaterialBackend>(/*lane=*/1, row.lane_c);
    AmsScope ams(std::move(backend));

    AmsOperationSidebar sidebar(state);
    if (row.unload)
        sidebar.handle_unload(1);
    else
        sidebar.handle_load_with_preheat(row.lane_c ? 1 : 0);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(prompt_count == (row.prompted ? 1 : 0));
    if (row.prompted) {
        CHECK(prompted_macro == row.prompted);
        CHECK(prompted_prefill.empty());
        CHECK_FALSE(gcode_sent_containing(row.prompted));
    } else {
        CHECK(gcode_sent_containing(row.sent));
    }
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Sidebar unload dispatches the active head when the toolhead is unaccounted",
                 "[filament][dispatch][wiring][ams][1324]") {
    // Filament at the toolhead, current_slot -1, no lane claiming it. The
    // sidebar button asks for "whatever is active", and the backend's
    // unload_filament(-1) is the one command that resolves the real channel
    // from firmware - so the dispatch must carry the -1 through.
    configure_filament_macros(); // detected only: no user macro outranks the backend
    helix::test::RegisteredBackend<helix::AmsBackendMock> reg(2);
    reg->set_initial_state_scenario("unaccounted");
    REQUIRE(reg->start().success());
    REQUIRE(reg->toolhead_filament_unaccounted().value_or(false));
    REQUIRE(reg->get_current_slot() == -1);

    AmsOperationSidebar sidebar(state);
    // The button's own entry point forwards exactly this: handle_unload(-1).
    sidebar.handle_unload(-1);

    REQUIRE(reg->last_unload_slot().has_value());
    CHECK(*reg->last_unload_slot() == -1);
}

// The param modal keeps its Run callback after the AMS panel, and the sidebar with it, is gone.
TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "A param-modal Run press dispatches only while the sidebar lives",
                 "[filament][dispatch][wiring][ams][threading]") {
    configure_filament_macros();
    auto sidebar = std::make_unique<AmsOperationSidebar>(state);
    sidebar->handle_load_with_preheat(0);
    REQUIRE(prompt_count == 1);
    REQUIRE(pending_execute);

    REQUIRE(drain_skip_total() == 0);
    pending_execute({});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(drain_skip_total() == 0);
    CHECK(gcode_sent_containing("LOAD_FILAMENT"));

    const auto sent = mock_client.gcode_script_history().size();
    sidebar.reset();
    pending_execute({});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(drain_skip_total() == 1);
    CHECK(mock_client.gcode_script_history().size() == sent);
}

// The runout dialog dispatches in place: it never navigates away from itself, and never stacks a
// parameter modal on it (the params are unknown here, the state that would prompt).
TEST_CASE_METHOD(DispatchSurfaceFixture, "Runout load, unload and purge dispatch in place",
                 "[filament][dispatch][wiring][runout][params]") {
    enum class Op { Load, Unload, Purge };
    struct Row {
        const char* name;
        Op op;
        bool macro;
        const char* sent;
    };
    const Row row = GENERATE_COPY(values<Row>({
        {"load macro", Op::Load, true, "LOAD_FILAMENT"},
        {"load fallback", Op::Load, false, kLoadFallbackMarker},
        {"unload macro", Op::Unload, true, "UNLOAD_FILAMENT"},
        {"unload fallback", Op::Unload, false, "G1 E-80"},
        {"purge macro", Op::Purge, true, "PURGE"},
        {"purge macro, no tool known", Op::Purge, true, "PURGE"},
        {"purge macro, tools are lanes", Op::Purge, true, "PURGE"},
        {"purge fallback", Op::Purge, false, "G1 E50"},
    }));
    CAPTURE(row.name);
    if (!row.macro)
        clear_filament_macros();
    else if (row.op == Op::Purge)
        configure_purge_macro();
    else
        configure_filament_macros();
    REQUIRE(helix::AmsState::instance().get_backend() == nullptr);
    const helix::PanelId before = NavigationManager::instance().get_active();

    // A purge that picks a tool, on an empty carriage: left alone it would mount the first.
    const bool no_tool = std::string(row.name) == "purge macro, no tool known";
    // Lanes and heads both number tools there: the macro runs as written.
    const bool lanes = std::string(row.name) == "purge macro, tools are lanes";
    if (no_tool || lanes) {
        cache_macros({{"PURGE", "T{params.T|default(0)|int}\nG1 E25"}});
        helix::PrinterDiscovery two_heads;
        two_heads.parse_objects(nlohmann::json{"extruder", "extruder1"});
        helix::ToolState::instance().init_subjects(false);
        helix::ToolState::instance().init_tools(two_heads);
        helix::ToolState::instance().set_backend_active_tool(-1);
    }
    if (lanes) {
        helix::ToolTopology topo;
        topo.tool_count = 2;
        topo.tool_to_slot = {0, 1};
        topo.tool_extruder = {"extruder", "extruder1"};
        topo.tools_are_lanes = true;
        topo.active_tool = 1;
        helix::ToolState::instance().set_ams_topology(topo);
    }

    FilamentRunoutHandler handler(api.get());
    if (row.op == Op::Load)
        FilamentRunoutHandlerTestAccess::dispatch_load(handler);
    else if (row.op == Op::Unload)
        FilamentRunoutHandlerTestAccess::dispatch_unload(handler);
    else
        FilamentRunoutHandlerTestAccess::dispatch_purge(handler);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(prompt_count == 0);
    CHECK(gcode_sent_containing(row.sent) == !no_tool);
    CHECK_FALSE(gcode_sent_containing("T="));
    if (no_tool || lanes) {
        helix::ToolState::instance().clear_backend_active_tool();
        helix::ToolState::instance().init_tools(helix::PrinterDiscovery{});
        helix::ToolState::instance().deinit_subjects();
    }
    CHECK(NavigationManager::instance().get_active() == before);
}

namespace {
/// A backend whose purge preamble is fixed, recording what it was asked.
class PreambleBackend : public helix::AmsBackendMock {
  public:
    PreambleBackend() : helix::AmsBackendMock(2) {}
    std::string preamble = "TEST_BIN_PREAMBLE";
    mutable std::optional<bool> asked_job_holds;
    [[nodiscard]] std::string purge_preamble_gcode(bool job_holds_machine) const override {
        asked_job_holds = job_holds_machine;
        return preamble;
    }
};
} // namespace

TEST_CASE_METHOD(DispatchSurfaceFixture, "A purge runs only after the backend's purge preamble",
                 "[filament][dispatch][wiring][purge_preamble]") {
    helix::test::RegisteredBackend<PreambleBackend> reg;
    const auto sent = [this](const char* needle) {
        return mock_client.last_send_script().find(needle) != std::string::npos;
    };

    SECTION("the macro waits for the preamble's answer") {
        configure_purge_macro();
        mock_client.defer_next("printer.gcode.script");
        helix::ui::execute_filament_purge("[test]");
        helix::ui::UpdateQueue::instance().drain();
        CHECK(sent("TEST_BIN_PREAMBLE"));
        CHECK_FALSE(gcode_sent_containing("PURGE"));
        REQUIRE(reg->asked_job_holds.has_value());
        CHECK_FALSE(*reg->asked_job_holds);

        mock_client.fire_deferred("printer.gcode.script");
        helix::ui::UpdateQueue::instance().drain();
        CHECK(mock_client.last_send_script().find("PURGE") == 0);
    }
    SECTION("the raw fallback waits for it too") {
        clear_filament_macros();
        mock_client.defer_next("printer.gcode.script");
        helix::ui::execute_filament_purge("[test]");
        helix::ui::UpdateQueue::instance().drain();
        CHECK(sent("TEST_BIN_PREAMBLE"));
        CHECK_FALSE(gcode_sent_containing("G1 E50"));
        mock_client.fire_deferred("printer.gcode.script");
        helix::ui::UpdateQueue::instance().drain();
        CHECK(sent("G1 E50"));
    }
    SECTION("a failed preamble sends no purge") {
        configure_purge_macro();
        mock_client.fail_next("printer.gcode.script");
        helix::ui::execute_filament_purge("[test]");
        helix::ui::UpdateQueue::instance().drain();
        CHECK(sent("TEST_BIN_PREAMBLE"));
        CHECK_FALSE(gcode_sent_containing("PURGE"));
    }
    SECTION("an empty preamble sends the purge alone") {
        configure_purge_macro();
        reg->preamble.clear();
        helix::ui::execute_filament_purge("[test]");
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(mock_client.gcode_script_history().size() == 1);
        CHECK(mock_client.gcode_script_history().front().find("PURGE") == 0);
    }
}

// The hotter of the live target and the material, above the extrusion minimum (M109 returns
// within a degree, so the minimum itself can still be refused) and not above the hotend maximum.
TEST_CASE("nozzle_temp_prefill offers only a temperature the hotend can extrude at",
          "[filament][params][prefill]") {
    constexpr auto kLoad = FilamentMacroOp::Load;
    constexpr auto kPurge = FilamentMacroOp::Purge;
    const auto load = [](const char* t) {
        return ParamValues{{"EXTRUDER_TEMP", t}, {"NOZZLE_TEMP", t}, {"TEMP", t}};
    };
    struct Row {
        const char* name;
        FilamentMacroOp op;
        int target;
        std::optional<int> material;
        int min_c, max_c;
        ParamValues offered;
    };
    const Row row = GENERATE_COPY(values<Row>({
        {"load", kLoad, 260, 220, 170, 300, load("260")},
        {"unload", FilamentMacroOp::Unload, 260, 220, 170, 300, load("260")},
        {"purge", kPurge, 260, 220, 170, 300, {{"PURGE_TEMP", "260"}}},
        {"material hotter", kLoad, 200, 240, 180, 300, load("240")},
        {"heater off", kLoad, 0, 220, 170, 300, load("220")},
        {"standby, no material", kLoad, 140, std::nullopt, 180, 300, {}},
        {"standby, material", kLoad, 140, 240, 180, 300, load("240")},
        {"material below minimum", kPurge, 0, 170, 180, 300, {}},
        {"at the minimum", kLoad, 180, std::nullopt, 180, 300, {}},
        {"one above the minimum", kLoad, 181, std::nullopt, 180, 300, load("181")},
        {"over the maximum, load", kLoad, 0, 290, 180, 280, {}},
        {"over the maximum, purge", kPurge, 0, 290, 180, 280, {}},
        {"at the maximum", kLoad, 0, 280, 180, 280, load("280")},
        {"nothing known", kLoad, 0, std::nullopt, 170, 300, {}},
        {"no minimum reported", kLoad, 0, 0, 0, 300, {}},
    }));
    CAPTURE(row.name);
    CHECK(helix::ui::nozzle_temp_prefill(row.op, row.target, row.material, row.min_c, row.max_c) ==
          row.offered);
}

// The plate must not move until the toolhead is clear, so the flow waits on
// whichever tier ran. A filament system has no reply to wait on; its published
// action has to go busy and come back idle.

using helix::AmsAction;
using helix::AmsBackendMock;
using helix::AmsError;
using helix::AmsErrorHelper;
using helix::AmsSystemInfo;

namespace {

/// Lane 1 loaded at the toolhead; records each unload the ladder hands it.
class UnloadRecordingBackend : public AmsBackendMock {
  public:
    UnloadRecordingBackend() : AmsBackendMock(4) {}

    [[nodiscard]] AmsSystemInfo get_system_info() const override {
        AmsSystemInfo sys = AmsBackendMock::get_system_info();
        sys.current_slot = 1;
        sys.filament_loaded = true;
        return sys;
    }
    [[nodiscard]] bool slot_is_actively_loaded(int slot) const override {
        return slot == 1;
    }
    AmsError unload_filament(int slot_index) override {
        unloads.push_back(slot_index);
        return result;
    }

    std::vector<int> unloads;
    AmsError result = AmsErrorHelper::success();
};

void publish_action(AmsAction action) {
    lv_subject_set_int(helix::AmsState::instance().get_ams_action_subject(),
                       static_cast<int>(action));
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Bed drying moves on only once the filament system has unloaded",
                 "[filament][dispatch][wiring][bed_drying]") {
    struct Row {
        const char* name;
        bool accepted; ///< the backend takes the unload
        uint32_t wait_ms;
        std::vector<AmsAction> actions;
        bool moves_on; ///< after the last action
    };
    const Row row = GENERATE(values<Row>({
        {"unloads", true, 0, {AmsAction::UNLOADING, AmsAction::IDLE}, true},
        {"errors", true, 0, {AmsAction::HEATING, AmsAction::ERROR, AmsAction::IDLE}, false},
        // A later op's busy-then-idle is not this unload finishing.
        {"rejected", false, 0, {AmsAction::UNLOADING, AmsAction::IDLE}, false},
        {"never starts",
         true,
         helix::BedDryingController::kUnloadStartWindowMs + 1000,
         {AmsAction::UNLOADING, AmsAction::IDLE},
         false},
    }));
    CAPTURE(row.name);
    clear_filament_macros();
    auto owned = std::make_unique<UnloadRecordingBackend>();
    auto* backend = owned.get();
    if (!row.accepted)
        owned->result = AmsErrorHelper::not_connected("test");
    AmsScope ams(std::move(owned));
    helix::BedDryingController ctrl(state, api.get(), nullptr);
    bool moved_on = false;

    helix::ui::unload_before_drying(ctrl, [&] { moved_on = true; });
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(backend->unloads == std::vector<int>{1});
    CHECK_FALSE(gcode_sent_containing("G1 E-80"));
    if (row.wait_ms) {
        process_lvgl(row.wait_ms);
        helix::ui::UpdateQueue::instance().drain();
    }
    for (const AmsAction action : row.actions) {
        CHECK_FALSE(moved_on);
        publish_action(action);
    }
    CHECK(moved_on == row.moves_on);
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Bed drying with no filament system runs the unload macro, then moves on",
                 "[filament][dispatch][wiring][bed_drying]") {
    configure_filament_macros();
    REQUIRE(helix::AmsState::instance().get_backend() == nullptr);
    helix::BedDryingController ctrl(state, api.get(), nullptr);
    bool moved_on = false;

    helix::ui::unload_before_drying(ctrl, [&] { moved_on = true; });
    helix::ui::UpdateQueue::instance().drain();

    CHECK(gcode_sent_containing("UNLOAD_FILAMENT"));
    CHECK(moved_on);
}
