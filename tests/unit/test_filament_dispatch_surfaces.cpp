// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_dispatch_surfaces.cpp
 * @brief The other two dispatch surfaces on the shared three-tier ladder.
 *
 * Run with: ./build/bin/helix-tests "[filament][dispatch][wiring]"
 *
 * test_filament_op_dispatch.cpp pins the decision and
 * test_filament_panel_dispatch_wiring.cpp pins what FilamentPanel does with it.
 * This file pins the two surfaces that never had the ladder at all:
 *
 *   - AmsOperationSidebar used to `return` silently when there was no AMS
 *     backend. It now falls through to the user's LOAD_FILAMENT macro and then
 *     to raw gcode, like every other surface.
 *   - FilamentRunoutHandler used to navigate the user to the Filament panel for
 *     a load — out from under the live runout dialog. It now dispatches in
 *     place, and never raises a parameter modal on top of that dialog.
 *
 * The third thing pinned here is the lifetime hazard the sidebar's new tier 2
 * introduces. MacroParamModal stores its on_execute_ callback and does NOT clear
 * it on dismiss — only the next show_for_*() overwrites it — while the sidebar
 * is destroyed whenever the AMS panel closes. "Open the param modal, close the
 * AMS panel, press Run" therefore reaches a freed sidebar unless the callback is
 * guarded. The guard is observable: token.defer() counts every skipped callback
 * by tag through helix::async_lifetime, so the test can assert the skip
 * happened rather than hoping ASAN notices.
 */

#include "ui_ams_sidebar.h"
#include "ui_bed_drying_modal.h"
#include "ui_filament_runout_handler.h"
#include "ui_nav_manager.h"
#include "ui_update_queue.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/filament_runout_handler_test_access.h"
#include "../test_helpers/lane_material_backend.h"
#include "../test_helpers/load_filament_expression_default.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_tool_topology.h"
#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "bed_drying_controller.h"
#include "filament_op_router.h"
#include "macro_executor.h"
#include "macro_param_cache.h"
#include "macro_param_defaults.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "standard_macros.h"
#include "tool_state.h"

#include <algorithm>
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

class DispatchSurfaceFixture : public LVGLTestFixture {
  public:
    DispatchSurfaceFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        state.set_klippy_state_sync(helix::KlippyState::READY);
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(mock_client, state);

        previous_api_ = get_moonraker_api();
        set_moonraker_api(api.get());

        // No AMS backend by default — the shape both surfaces used to refuse.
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

    /// No macro configured anywhere — forces the tier-3 raw gcode fallback.
    ///
    /// reset() alone does not produce that state. It clears detected_macro only;
    /// configured_macro and fallback_macro survive it by design, and
    /// kFallbackMacros seeds UnloadFilament with HELIX_UNLOAD_FILAMENT in the
    /// constructor. A fresh singleton therefore reaches the unload cases with the
    /// slot already non-empty, plan_unload() answers Macro instead of RawGcode,
    /// and the raw-gcode assertion fails. It only passed because an earlier test
    /// in the same process had run init() against hardware without that macro,
    /// which is what clears a fallback — so the case was pinned by execution
    /// order rather than by its own setup.
    ///
    /// init() against bare hardware empties all three sources: it restores the
    /// fallback from the table and then drops it (this printer defines no helix
    /// macros), and validate_configured() demotes anything load_from_config()
    /// picked up into missing_macro.
    void clear_filament_macros() {
        helix::PrinterDiscovery bare;
        nlohmann::json objects = {"extruder"};
        bare.parse_objects(objects);
        StandardMacros::instance().reset();
        StandardMacros::instance().init(bare);
        // Every slot these tests dispatch against, not just LoadFilament: its
        // table entry is "" so it is the one slot that cannot catch this.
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

// =============================================================================
// The params policy — the constraint the runout dialog exists to enforce
// =============================================================================

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "ParamPolicy::Suppress runs a params-taking macro with no parameters",
                 "[filament][dispatch][wiring][params]") {
    bool ran = false;
    MacroParamResult seen;
    const bool prompted = helix::ui::dispatch_filament_macro(
        "LOAD_FILAMENT", ParamPolicy::Suppress, /*tool_index=*/-1, [&](const MacroParamResult& r) {
            ran = true;
            seen = r;
        });

    CHECK_FALSE(prompted);
    CHECK(prompt_count == 0);
    CHECK(ran);
    CHECK(seen.params.empty());
    CHECK(seen.variables.empty());
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "ParamPolicy::Prompt defers the run until the prompt is answered",
                 "[filament][dispatch][wiring][params]") {
    // Guard rail on the test above: the same macro under the other policy MUST
    // prompt, or "Suppress suppresses" would be asserting nothing.
    bool ran = false;
    const bool prompted =
        helix::ui::dispatch_filament_macro("LOAD_FILAMENT", ParamPolicy::Prompt, /*tool_index=*/-1,
                                           [&](const MacroParamResult&) { ran = true; });

    CHECK(prompted);
    CHECK(prompt_count == 1);
    CHECK(prompted_macro == "LOAD_FILAMENT");
    CHECK_FALSE(ran); // waits for the user

    REQUIRE(pending_execute);
    pending_execute({});
    CHECK(ran);
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "A macro known to take no parameters never prompts under either policy",
                 "[filament][dispatch][wiring][params]") {
    nlohmann::json config;
    config["gcode_macro LOAD_FILAMENT"]["gcode"] = "G1 E50 F300";
    helix::MacroParamCache::instance().populate_from_configfile(config, {"LOAD_FILAMENT"});

    int runs = 0;
    CHECK_FALSE(helix::ui::dispatch_filament_macro("LOAD_FILAMENT", ParamPolicy::Prompt,
                                                   /*tool_index=*/-1,
                                                   [&](const MacroParamResult&) { ++runs; }));
    CHECK(prompt_count == 0);
    CHECK(runs == 1);
}

// =============================================================================
// AmsOperationSidebar — the surface that used to return silently
// =============================================================================

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Sidebar load with no backend reaches the configured macro",
                 "[filament][dispatch][wiring][ams]") {
    // Before the router this was a bare `if (!backend) return;` — the button
    // did nothing at all on a printer with no AMS.
    configure_filament_macros();
    REQUIRE(helix::AmsState::instance().get_backend() == nullptr);

    AmsOperationSidebar sidebar(state);
    sidebar.handle_load_with_preheat(0);

    CHECK(prompt_count == 1);
    CHECK(prompted_macro == "LOAD_FILAMENT");
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Sidebar load with no backend and no macro falls back to raw gcode",
                 "[filament][dispatch][wiring][ams]") {
    clear_filament_macros();
    REQUIRE(helix::AmsState::instance().get_backend() == nullptr);

    AmsOperationSidebar sidebar(state);
    sidebar.handle_load_with_preheat(0);

    CHECK(prompt_count == 0);
    CHECK(gcode_sent_containing(kLoadFallbackMarker));
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Sidebar unload with no backend reaches the configured macro",
                 "[filament][dispatch][wiring][ams]") {
    configure_filament_macros();
    REQUIRE(helix::AmsState::instance().get_backend() == nullptr);

    AmsOperationSidebar sidebar(state);
    sidebar.handle_unload(1);

    CHECK(prompt_count == 1);
    CHECK(prompted_macro == "UNLOAD_FILAMENT");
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

// =============================================================================
// The lifetime hazard tier 2 introduces on a mortal surface
// =============================================================================

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "A param-modal Run press after the sidebar is destroyed dispatches nothing",
                 "[filament][dispatch][wiring][ams][threading]") {
    configure_filament_macros();

    auto sidebar = std::make_unique<AmsOperationSidebar>(state);
    sidebar->handle_load_with_preheat(0);
    REQUIRE(prompt_count == 1);
    REQUIRE(pending_execute);

    // AmsPanel::clear_panel_reference() -> sidebar_.reset(). The modal still
    // holds the callback: dismissing it does not clear on_execute_.
    sidebar.reset();

    REQUIRE(drain_skip_total() == 0); // fresh window
    pending_execute({});
    helix::ui::UpdateQueue::instance().drain();

    CHECK(drain_skip_total() == 1);
    CHECK_FALSE(gcode_sent_containing("LOAD_FILAMENT"));
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "A param-modal Run press while the sidebar is alive does dispatch",
                 "[filament][dispatch][wiring][ams][threading]") {
    // The other half of the contract: the guard must not swallow the normal
    // case, or the test above would pass against a callback that never runs.
    configure_filament_macros();

    AmsOperationSidebar sidebar(state);
    sidebar.handle_load_with_preheat(0);
    REQUIRE(pending_execute);

    REQUIRE(drain_skip_total() == 0);
    pending_execute({});
    helix::ui::UpdateQueue::instance().drain();

    CHECK(drain_skip_total() == 0);
    CHECK(gcode_sent_containing("LOAD_FILAMENT"));
}

// =============================================================================
// FilamentRunoutHandler — the surface that used to navigate away
// =============================================================================

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Runout load with no backend dispatches the macro instead of navigating",
                 "[filament][dispatch][wiring][runout]") {
    configure_filament_macros();
    REQUIRE(helix::AmsState::instance().get_backend() == nullptr);

    const helix::PanelId before = NavigationManager::instance().get_active();

    FilamentRunoutHandler handler(api.get());
    FilamentRunoutHandlerTestAccess::dispatch_load(handler);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(gcode_sent_containing("LOAD_FILAMENT"));
    // The old fallback was set_active(PanelId::Filament), which tears the
    // guidance dialog out from under the user mid-runout.
    CHECK(NavigationManager::instance().get_active() == before);
}

TEST_CASE_METHOD(DispatchSurfaceFixture, "Runout load never prompts for macro parameters",
                 "[filament][dispatch][wiring][runout][params]") {
    // The macro's params are UNKNOWN here, which is exactly the state that makes
    // the Filament panel raise MacroParamModal. Stacking that on top of the live
    // runout dialog — whose own observers keep firing underneath — is the thing
    // ParamPolicy::Suppress exists to prevent.
    configure_filament_macros();

    FilamentRunoutHandler handler(api.get());
    FilamentRunoutHandlerTestAccess::dispatch_load(handler);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(prompt_count == 0);
    CHECK(gcode_sent_containing("LOAD_FILAMENT"));
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Runout load with no backend and no macro falls back to raw gcode",
                 "[filament][dispatch][wiring][runout]") {
    clear_filament_macros();

    FilamentRunoutHandler handler(api.get());
    FilamentRunoutHandlerTestAccess::dispatch_load(handler);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(prompt_count == 0);
    CHECK(gcode_sent_containing(kLoadFallbackMarker));
}

// -----------------------------------------------------------------------------
// Runout Unload / Purge — the two buttons the ladder conversion missed
// -----------------------------------------------------------------------------
//
// Only Load was converted. set_on_unload_filament and set_on_purge still called
// StandardMacros::execute() straight: no backend tier, no raw-gcode fallback,
// and a "Unload macro not configured" warning on a printer whose AMS backend
// would have handled it — or whose bowden a plain retract would have cleared.
//
// Mutation check: point dispatch_unload() back at StandardMacros::execute() and
// the raw-gcode case fails (nothing is sent at all); do the same for
// dispatch_purge() and its fallback case fails.

TEST_CASE_METHOD(DispatchSurfaceFixture, "Runout unload with no backend dispatches the macro",
                 "[filament][dispatch][wiring][runout]") {
    configure_filament_macros();
    REQUIRE(helix::AmsState::instance().get_backend() == nullptr);
    REQUIRE_FALSE(StandardMacros::instance().get(StandardMacroSlot::UnloadFilament).is_empty());

    FilamentRunoutHandler handler(api.get());
    FilamentRunoutHandlerTestAccess::dispatch_unload(handler);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(gcode_sent_containing("UNLOAD_FILAMENT"));
}

TEST_CASE_METHOD(DispatchSurfaceFixture, "Runout unload never prompts for macro parameters",
                 "[filament][dispatch][wiring][runout][params]") {
    // Same ParamPolicy::Suppress contract as Load: a MacroParamModal raised from
    // the runout dialog would stack on a live modal whose observers keep firing.
    configure_filament_macros();

    FilamentRunoutHandler handler(api.get());
    FilamentRunoutHandlerTestAccess::dispatch_unload(handler);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(prompt_count == 0);
    CHECK(gcode_sent_containing("UNLOAD_FILAMENT"));
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Runout unload with no backend and no macro falls back to raw gcode",
                 "[filament][dispatch][wiring][runout]") {
    // The old code warned "Unload macro not configured" and did nothing. The
    // tier-3 unload fallback is tip-shape then an 80mm retract.
    clear_filament_macros();

    FilamentRunoutHandler handler(api.get());
    FilamentRunoutHandlerTestAccess::dispatch_unload(handler);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(prompt_count == 0);
    CHECK(gcode_sent_containing("G1 E-80"));
}

TEST_CASE_METHOD(DispatchSurfaceFixture, "Runout purge routes through the shared macro tier",
                 "[filament][dispatch][wiring][runout]") {
    helix::PrinterDiscovery hardware;
    nlohmann::json objects = {"extruder", "gcode_macro PURGE"};
    hardware.parse_objects(objects);
    StandardMacros::instance().reset();
    StandardMacros::instance().init(hardware);
    REQUIRE_FALSE(StandardMacros::instance().get(StandardMacroSlot::Purge).is_empty());

    FilamentRunoutHandler handler(api.get());
    FilamentRunoutHandlerTestAccess::dispatch_purge(handler);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(prompt_count == 0); // ParamPolicy::Suppress, even though params are UNKNOWN
    CHECK(gcode_sent_containing("PURGE"));

    // A purge that picks a tool, on an empty carriage: left alone it would mount the first.
    cache_macros({{"PURGE", "T{params.T|default(0)|int}\nG1 E25"}});
    helix::PrinterDiscovery two_heads;
    two_heads.parse_objects(nlohmann::json{"extruder", "extruder1"});
    helix::ToolState::instance().init_subjects(false);
    helix::ToolState::instance().init_tools(two_heads);
    helix::ToolState::instance().set_backend_active_tool(-1);
    const auto sent = mock_client.gcode_script_history().size();
    FilamentRunoutHandlerTestAccess::dispatch_purge(handler);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(mock_client.gcode_script_history().size() == sent);

    // Lanes and heads both number tools there: the macro runs as written.
    helix::ToolTopology topo;
    topo.tool_count = 2;
    topo.tool_to_slot = {0, 1};
    topo.tool_extruder = {"extruder", "extruder1"};
    topo.tools_are_lanes = true;
    topo.active_tool = 1;
    helix::ToolState::instance().set_ams_topology(topo);
    FilamentRunoutHandlerTestAccess::dispatch_purge(handler);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(mock_client.gcode_script_history().size() == sent + 1);
    CHECK(mock_client.gcode_script_history().back() == "PURGE");

    // Fixed heads (IDEX): the active extruder is the tool, through the real backend.
    {
        helix::test::RegisteredBackend<helix::test::ToolChangerHelper> idex(2);
        idex->set_discovery(two_heads);
        helix::ToolState::instance().init_tools(two_heads);
        for (const char* extruder : {"extruder1", "extruder"}) {
            idex->feed({{"toolhead", {{"extruder", extruder}}}});
            const auto heads = helix::build_ams_topology(&*idex, 0);
            REQUIRE(heads.has_value());
            helix::ToolState::instance().set_ams_topology(*heads);
            helix::ui::UpdateQueue::instance().drain();
            CHECK_FALSE(idex->carriage_can_be_empty());
            FilamentRunoutHandlerTestAccess::dispatch_purge(handler);
            helix::ui::UpdateQueue::instance().drain();
            CHECK(mock_client.gcode_script_history().back() ==
                  (std::string(extruder) == "extruder1" ? "PURGE T=1" : "PURGE T=0"));
        }
    }
    helix::ToolState::instance().clear_backend_active_tool();
    helix::ToolState::instance().init_tools(helix::PrinterDiscovery{});
    helix::ToolState::instance().deinit_subjects();
}

TEST_CASE_METHOD(DispatchSurfaceFixture, "Runout purge with no macro falls back to raw gcode",
                 "[filament][dispatch][wiring][runout]") {
    // There is no plan_purge() — no backend exposes a purge entry point — so the
    // ladder here is macro then raw extrude. The old code warned and did nothing.
    clear_filament_macros();

    FilamentRunoutHandler handler(api.get());
    FilamentRunoutHandlerTestAccess::dispatch_purge(handler);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(prompt_count == 0);
    CHECK(gcode_sent_containing("G1 E50"));
}

// -----------------------------------------------------------------------------
// Purge preamble: the active backend's "go to the bin" runs before the purge
// -----------------------------------------------------------------------------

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

void configure_purge_macro() {
    helix::PrinterDiscovery hardware;
    nlohmann::json objects = {"extruder", "gcode_macro PURGE"};
    hardware.parse_objects(objects);
    StandardMacros::instance().reset();
    StandardMacros::instance().init(hardware);
    REQUIRE_FALSE(StandardMacros::instance().get(StandardMacroSlot::Purge).is_empty());
}

} // namespace

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Purge macro waits for the backend's purge preamble to complete",
                 "[filament][dispatch][wiring][runout][purge_preamble]") {
    configure_purge_macro();
    helix::test::RegisteredBackend<PreambleBackend> reg;

    mock_client.defer_next("printer.gcode.script");
    FilamentRunoutHandler handler(api.get());
    FilamentRunoutHandlerTestAccess::dispatch_purge(handler);
    helix::ui::UpdateQueue::instance().drain();

    // The preamble is out, the purge is not: it waits on the preamble's answer.
    CHECK(mock_client.last_send_script().find("TEST_BIN_PREAMBLE") != std::string::npos);
    CHECK_FALSE(gcode_sent_containing("PURGE"));
    REQUIRE(reg->asked_job_holds.has_value());
    CHECK_FALSE(*reg->asked_job_holds);

    mock_client.fire_deferred("printer.gcode.script");
    helix::ui::UpdateQueue::instance().drain();
    CHECK(mock_client.last_send_script().find("PURGE") == 0);
}

TEST_CASE_METHOD(DispatchSurfaceFixture, "Purge fallback runs after the backend's purge preamble",
                 "[filament][dispatch][wiring][runout][purge_preamble]") {
    clear_filament_macros();
    helix::test::RegisteredBackend<PreambleBackend> reg;

    FilamentRunoutHandler handler(api.get());
    FilamentRunoutHandlerTestAccess::dispatch_purge(handler);
    helix::ui::UpdateQueue::instance().drain();

    const auto& history = mock_client.gcode_script_history();
    const auto at = [&history](const char* needle) {
        return std::find_if(history.begin(), history.end(), [needle](const std::string& s) {
            return s.find(needle) != std::string::npos;
        });
    };
    REQUIRE(at("TEST_BIN_PREAMBLE") != history.end());
    REQUIRE(at("G1 E50") != history.end());
    CHECK(at("TEST_BIN_PREAMBLE") < at("G1 E50"));
}

TEST_CASE_METHOD(DispatchSurfaceFixture, "A failed purge preamble sends no purge",
                 "[filament][dispatch][wiring][runout][purge_preamble]") {
    configure_purge_macro();
    helix::test::RegisteredBackend<PreambleBackend> reg;

    mock_client.fail_next("printer.gcode.script");
    FilamentRunoutHandler handler(api.get());
    FilamentRunoutHandlerTestAccess::dispatch_purge(handler);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(mock_client.last_send_script().find("TEST_BIN_PREAMBLE") != std::string::npos);
    CHECK_FALSE(gcode_sent_containing("PURGE"));
}

TEST_CASE_METHOD(DispatchSurfaceFixture, "An empty purge preamble leaves the purge unchanged",
                 "[filament][dispatch][wiring][runout][purge_preamble]") {
    configure_purge_macro();
    helix::test::RegisteredBackend<PreambleBackend> reg;
    reg->preamble.clear();

    FilamentRunoutHandler handler(api.get());
    FilamentRunoutHandlerTestAccess::dispatch_purge(handler);
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(mock_client.gcode_script_history().size() == 1);
    CHECK(mock_client.gcode_script_history().front().find("PURGE") == 0);
}

// =============================================================================
// Saved parameter defaults on the shared dispatch
// =============================================================================

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "dispatch_filament_macro runs a saved ask-off record with no prompt",
                 "[filament][dispatch][wiring][macro]") {
    cache_macros({{"LOAD_FILAMENT", "{% set TEMP = params.TEMP|default(200)|int %}\n"
                                    "{% set SPEED = params.SPEED|default(50)|int %}\nG1 E10"}});
    helix::MacroParamDefaultRecord record;
    record.values = {{"TEMP", "210"}};
    record.ask_for_params = false;
    helix::MacroParamDefaults::instance().set("LOAD_FILAMENT", record);

    MacroParamResult received;
    const bool prompted = helix::ui::dispatch_filament_macro(
        "LOAD_FILAMENT", ParamPolicy::Prompt, /*tool_index=*/-1,
        [&received](const MacroParamResult& result) { received = result; });

    CHECK_FALSE(prompted);
    CHECK(prompt_count == 0);
    // SPEED has no saved value, so it falls back to the macro's own default.
    CHECK(received.params == ParamValues({{"TEMP", "210"}}));
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "dispatch_filament_macro prefills the prompt with a saved ask-on record",
                 "[filament][dispatch][wiring][macro]") {
    cache_macros({{"LOAD_FILAMENT", "{% set TEMP = params.TEMP|default(200)|int %}\n"
                                    "{% set SPEED = params.SPEED|default(50)|int %}\nG1 E10"}});
    helix::MacroParamDefaultRecord record;
    record.values = {{"TEMP", "210"}};
    helix::MacroParamDefaults::instance().set("LOAD_FILAMENT", record);

    MacroParamResult received;
    const bool prompted = helix::ui::dispatch_filament_macro(
        "LOAD_FILAMENT", ParamPolicy::Prompt, /*tool_index=*/-1,
        [&received](const MacroParamResult& result) { received = result; });

    // A saved set never completes the run on its own - ask is on, so the
    // prompt still appears, carrying the saved value as its prefill.
    CHECK(prompted);
    CHECK(prompt_count == 1);
    CHECK(prompted_prefill == ParamValues({{"TEMP", "210"}}));
    CHECK(received.params.empty());
}

TEST_CASE_METHOD(DispatchSurfaceFixture, "a suppressed surface still sends the saved values",
                 "[filament][dispatch][wiring][macro]") {
    cache_macros({{"LOAD_FILAMENT", "{% set TEMP = params.TEMP|default(200)|int %}\nG1 E10"}});
    helix::MacroParamDefaultRecord record; // ask on: the record's default
    record.values = {{"TEMP", "210"}};
    helix::MacroParamDefaults::instance().set("LOAD_FILAMENT", record);

    MacroParamResult received;
    const bool prompted = helix::ui::dispatch_filament_macro(
        "LOAD_FILAMENT", ParamPolicy::Suppress, /*tool_index=*/-1,
        [&received](const MacroParamResult& result) { received = result; });

    CHECK_FALSE(prompted);
    CHECK(prompt_count == 0);
    CHECK(received.params == ParamValues({{"TEMP", "210"}}));
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "caller-known values outrank the saved record on a prompted dispatch",
                 "[filament][dispatch][wiring][macro]") {
    cache_macros({{"LOAD_FILAMENT", "{% set TEMP = params.TEMP|default(200)|int %}\n"
                                    "{% set SPEED = params.SPEED|default(50)|int %}\nG1 E10"}});
    helix::MacroParamDefaultRecord record;
    record.values = {{"TEMP", "210"}, {"SPEED", "60"}};
    helix::MacroParamDefaults::instance().set("LOAD_FILAMENT", record);

    const bool prompted =
        helix::ui::dispatch_filament_macro("LOAD_FILAMENT", ParamPolicy::Prompt, /*tool_index=*/-1,
                                           [](const MacroParamResult&) {}, {{"TEMP", "220"}});

    // Known covers TEMP but not SPEED, so the prompt still appears - with the
    // surface's live temperature over the record's, and SPEED from the record.
    CHECK(prompted);
    CHECK(prompted_prefill == ParamValues({{"TEMP", "220"}, {"SPEED", "60"}}));
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "an ask-off dispatch sends saved and computed values together, computed winning",
                 "[filament][dispatch][wiring][macro]") {
    // A load with a saved LENGTH, a saved TEMP and a live nozzle temp: Ask off
    // runs unprompted with both sources merged, the computed temp winning.
    cache_macros({{"LOAD_FILAMENT", "{% set TEMP = params.TEMP|default(200)|int %}\n"
                                    "{% set LENGTH = params.LENGTH|default(50)|int %}\nG1 E10"}});
    helix::MacroParamDefaultRecord record;
    record.values = {{"LENGTH", "100"}, {"TEMP", "200"}};
    record.ask_for_params = false;
    helix::MacroParamDefaults::instance().set("LOAD_FILAMENT", record);

    MacroParamResult received;
    const bool prompted = helix::ui::dispatch_filament_macro(
        "LOAD_FILAMENT", ParamPolicy::Prompt, /*tool_index=*/-1,
        [&received](const MacroParamResult& result) { received = result; }, {{"TEMP", "250"}});

    CHECK_FALSE(prompted);
    CHECK(prompt_count == 0);
    CHECK(received.params == ParamValues({{"LENGTH", "100"}, {"TEMP", "250"}}));
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "a suppressed surface with computed values and no record still sends nothing",
                 "[filament][dispatch][wiring][macro]") {
    // Suppress exists to never stack a modal mid-dialog; it must not turn into
    // a sender of computed values either; with no saved record the run is bare.
    cache_macros({{"LOAD_FILAMENT", "{% set TEMP = params.TEMP|default(200)|int %}\nG1 E10"}});
    helix::MacroParamDefaults::instance().clear("LOAD_FILAMENT");

    bool ran = false;
    MacroParamResult received;
    const bool prompted = helix::ui::dispatch_filament_macro(
        "LOAD_FILAMENT", ParamPolicy::Suppress, /*tool_index=*/-1,
        [&ran, &received](const MacroParamResult& result) {
            ran = true;
            received = result;
        },
        {{"TEMP", "250"}});

    CHECK_FALSE(prompted);
    CHECK(prompt_count == 0);
    CHECK(ran);
    CHECK(received.params.empty());
    CHECK(received.variables.empty());
}

// =============================================================================
// Values the surface already knows: prefilled, and sent without a prompt when
// they cover every parameter the macro takes
// =============================================================================

namespace {

/// The EXTRUDER_TEMP a load macro is offered, or empty when it is offered none.
std::string offered_load_temp(int target_c, std::optional<int> material_c, int min_extrude_c,
                              int max_nozzle_c = 300) {
    const ParamValues values = helix::ui::nozzle_temp_prefill(
        FilamentMacroOp::Load, target_c, material_c, min_extrude_c, max_nozzle_c);
    auto it = values.find("EXTRUDER_TEMP");
    return it == values.end() ? std::string{} : it->second;
}

} // namespace

TEST_CASE("nozzle_temp_prefill offers load and unload macros EXTRUDER_TEMP, NOZZLE_TEMP and TEMP",
          "[filament][params][prefill]") {
    const ParamValues expected{{"EXTRUDER_TEMP", "260"}, {"NOZZLE_TEMP", "260"}, {"TEMP", "260"}};

    CHECK(helix::ui::nozzle_temp_prefill(FilamentMacroOp::Load, 260, 220, 170, 300) == expected);
    CHECK(helix::ui::nozzle_temp_prefill(FilamentMacroOp::Unload, 260, 220, 170, 300) == expected);
}

TEST_CASE("nozzle_temp_prefill offers a purge macro its temperature only as PURGE_TEMP",
          "[filament][params][prefill]") {
    CHECK(helix::ui::nozzle_temp_prefill(FilamentMacroOp::Purge, 260, 220, 170, 300) ==
          ParamValues{{"PURGE_TEMP", "260"}});
}

TEST_CASE("nozzle_temp_prefill offers the hotter of the live target and the material",
          "[filament][params][prefill]") {
    CHECK(offered_load_temp(260, 240, 180) == "260");
    CHECK(offered_load_temp(200, 240, 180) == "240");
    CHECK(offered_load_temp(0, 220, 170) == "220");
}

TEST_CASE("nozzle_temp_prefill never offers a temperature below the extrusion minimum",
          "[filament][params][prefill]") {
    SECTION("a standby target with no material offers nothing") {
        CHECK(helix::ui::nozzle_temp_prefill(FilamentMacroOp::Load, 140, std::nullopt, 180, 300)
                  .empty());
    }
    SECTION("a standby target gives way to a material above the minimum") {
        CHECK(offered_load_temp(140, 240, 180) == "240");
    }
    SECTION("a material below the minimum offers nothing") {
        CHECK(helix::ui::nozzle_temp_prefill(FilamentMacroOp::Purge, 0, 170, 180, 300).empty());
    }
    SECTION("the minimum itself is not offered, one degree above it is") {
        // M109 returns within a degree of its target and Klipper compares its
        // smoothed temperature with the minimum, so a nozzle heated to exactly the
        // minimum can still be refused extrusion.
        CHECK(offered_load_temp(180, std::nullopt, 180).empty());
        CHECK(offered_load_temp(181, std::nullopt, 180) == "181");
    }
}

TEST_CASE("nozzle_temp_prefill never offers a temperature above the hotend's maximum",
          "[filament][params][prefill]") {
    SECTION("a material hotter than the hotend allows offers nothing") {
        CHECK(offered_load_temp(0, 290, 180, 280).empty());
        CHECK(helix::ui::nozzle_temp_prefill(FilamentMacroOp::Purge, 0, 290, 180, 280).empty());
    }
    SECTION("the maximum itself is offered") {
        CHECK(offered_load_temp(0, 280, 180, 280) == "280");
    }
}

TEST_CASE("nozzle_temp_prefill knows nothing with the heater off and no material",
          "[filament][params][prefill]") {
    CHECK(helix::ui::nozzle_temp_prefill(FilamentMacroOp::Load, 0, std::nullopt, 170, 300).empty());
    // A printer reporting no minimum still has no temperature to offer.
    CHECK(helix::ui::nozzle_temp_prefill(FilamentMacroOp::Load, 0, 0, 0, 300).empty());
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "A macro whose every parameter is known runs with those values and no prompt",
                 "[filament][dispatch][wiring][params][prefill]") {
    cache_macros({{"LOAD_FILAMENT", helix::test::kLoadFilamentExpressionDefault}});

    bool ran = false;
    MacroParamResult seen;
    const bool prompted = helix::ui::dispatch_filament_macro(
        "LOAD_FILAMENT", ParamPolicy::Prompt, /*tool_index=*/-1,
        [&](const MacroParamResult& r) {
            ran = true;
            seen = r;
        },
        ParamValues{{"EXTRUDER_TEMP", "260"}, {"PURGE_TEMP", "260"}});

    CHECK_FALSE(prompted);
    CHECK(prompt_count == 0);
    REQUIRE(ran);
    // Only what the macro reads is sent: PURGE_TEMP is not one of its parameters.
    CHECK(seen.params == ParamValues{{"EXTRUDER_TEMP", "260"}});
    CHECK(helix::build_macro_gcode("LOAD_FILAMENT", seen) == "LOAD_FILAMENT EXTRUDER_TEMP=260");
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "A parameter nothing fills still prompts, with the known ones prefilled",
                 "[filament][dispatch][wiring][params][prefill]") {
    cache_macros({{"LOAD_FILAMENT", "{% set t = params.EXTRUDER_TEMP|default(220)|int %}\n"
                                    "{% set l = params.LENGTH|default(100)|float %}\n"
                                    "M109 S{t}\nG1 E{l} F300"}});

    bool ran = false;
    const bool prompted = helix::ui::dispatch_filament_macro(
        "LOAD_FILAMENT", ParamPolicy::Prompt, /*tool_index=*/-1,
        [&](const MacroParamResult&) { ran = true; }, ParamValues{{"EXTRUDER_TEMP", "260"}});

    CHECK(prompted);
    CHECK(prompt_count == 1);
    CHECK_FALSE(ran);
    CHECK(prompted_prefill == ParamValues{{"EXTRUDER_TEMP", "260"}});
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "With nothing known a params-taking macro prompts with nothing prefilled",
                 "[filament][dispatch][wiring][params][prefill]") {
    cache_macros({{"LOAD_FILAMENT", helix::test::kLoadFilamentExpressionDefault}});

    bool ran = false;
    const bool prompted =
        helix::ui::dispatch_filament_macro("LOAD_FILAMENT", ParamPolicy::Prompt, /*tool_index=*/-1,
                                           [&](const MacroParamResult&) { ran = true; }, {});

    CHECK(prompted);
    CHECK(prompt_count == 1);
    CHECK_FALSE(ran);
    CHECK(prompted_prefill.empty());
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Known values never skip the prompt for a macro whose parameters are unknown",
                 "[filament][dispatch][wiring][params][prefill]") {
    // Empty cache: nothing says the macro reads EXTRUDER_TEMP, so sending it
    // unasked would be a guess.
    bool ran = false;
    const bool prompted = helix::ui::dispatch_filament_macro(
        "LOAD_FILAMENT", ParamPolicy::Prompt, /*tool_index=*/-1,
        [&](const MacroParamResult&) { ran = true; }, ParamValues{{"EXTRUDER_TEMP", "260"}});

    CHECK(prompted);
    CHECK(prompt_count == 1);
    CHECK_FALSE(ran);
    // Nor is it typed into the free-text prompt, which reads no parameter names.
    CHECK(prompted_prefill.empty());
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Sidebar load sends the live nozzle target to a temperature-only macro",
                 "[filament][dispatch][wiring][ams][prefill]") {
    configure_filament_macros();
    cache_macros({{"LOAD_FILAMENT", helix::test::kLoadFilamentExpressionDefault}});
    set_extruder_target(260.0);

    AmsOperationSidebar sidebar(state);
    sidebar.handle_load_with_preheat(0);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(prompt_count == 0);
    CHECK(gcode_sent_containing("LOAD_FILAMENT EXTRUDER_TEMP=260"));
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Sidebar unload sends the live nozzle target to a temperature-only macro",
                 "[filament][dispatch][wiring][ams][prefill]") {
    configure_filament_macros();
    cache_macros({{"UNLOAD_FILAMENT",
                   "{% set t = params.TEMP|default(200)|int %}\nM109 S{t}\nG1 E-60 F600"}});
    set_extruder_target(250.0);

    AmsOperationSidebar sidebar(state);
    sidebar.handle_unload(1);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(prompt_count == 0);
    CHECK(gcode_sent_containing("UNLOAD_FILAMENT TEMP=250"));
}

namespace {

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

} // namespace

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Sidebar load with the heater off sends the lane's material temperature",
                 "[filament][dispatch][wiring][ams][prefill]") {
    configure_filament_macros();
    cache_macros({{"LOAD_FILAMENT", helix::test::kLoadFilamentExpressionDefault}});
    set_extruder_target(0.0);
    AmsScope ams(std::make_unique<helix::test::LaneMaterialBackend>(/*lane=*/1, 240));

    AmsOperationSidebar sidebar(state);
    sidebar.handle_load_with_preheat(1);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(prompt_count == 0);
    CHECK(gcode_sent_containing("LOAD_FILAMENT EXTRUDER_TEMP=240"));
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Sidebar load never sends a live target below the extrusion minimum",
                 "[filament][dispatch][wiring][ams][prefill]") {
    configure_filament_macros();
    cache_macros({{"LOAD_FILAMENT", helix::test::kLoadFilamentExpressionDefault}});
    auto limits = api->get_safety_limits();
    limits.min_extrude_temp_celsius = 180.0;
    api->set_safety_limits(limits);
    // A paused printer holds its nozzle at a standby temperature below the minimum.
    set_extruder_target(140.0);
    AmsScope ams;

    AmsOperationSidebar sidebar(state);
    sidebar.handle_load_with_preheat(0);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(prompt_count == 1);
    CHECK(prompted_prefill.empty());
    CHECK_FALSE(gcode_sent_containing("LOAD_FILAMENT"));
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Sidebar load never sends a material temperature above the hotend's maximum",
                 "[filament][dispatch][wiring][ams][prefill]") {
    configure_filament_macros();
    cache_macros({{"LOAD_FILAMENT", helix::test::kLoadFilamentExpressionDefault}});
    auto limits = api->get_safety_limits();
    limits.set_max_temp_for("extruder", 280.0);
    api->set_safety_limits(limits);
    set_extruder_target(0.0);
    // The lane's material recommends more than this hotend is configured for.
    AmsScope ams(std::make_unique<helix::test::LaneMaterialBackend>(/*lane=*/1, 290));

    AmsOperationSidebar sidebar(state);
    sidebar.handle_load_with_preheat(1);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(prompt_count == 1);
    CHECK(prompted_prefill.empty());
    CHECK_FALSE(gcode_sent_containing("LOAD_FILAMENT"));
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Sidebar unload with no printer connection raises no macro prompt",
                 "[filament][dispatch][wiring][ams][prefill]") {
    // With no printer to send it to, the shared ladder refuses the macro before
    // asking for its parameters.
    configure_filament_macros();
    cache_macros({{"UNLOAD_FILAMENT",
                   "{% set t = params.TEMP|default(200)|int %}\nM109 S{t}\nG1 E-60 F600"}});
    set_extruder_target(260.0);
    AmsScope ams;
    set_moonraker_api(nullptr);

    AmsOperationSidebar sidebar(state);
    sidebar.handle_unload(1);

    CHECK(prompt_count == 0);
}

// -----------------------------------------------------------------------------
// Bed drying's unload offer
// -----------------------------------------------------------------------------
//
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
                 "Bed drying unload hands a loaded lane to the filament system, then moves on",
                 "[filament][dispatch][wiring][bed_drying]") {
    clear_filament_macros();
    auto owned = std::make_unique<UnloadRecordingBackend>();
    auto* backend = owned.get();
    AmsScope ams(std::move(owned));
    helix::BedDryingController ctrl(state, api.get(), nullptr);
    bool moved_on = false;

    helix::ui::unload_before_drying(ctrl, [&] { moved_on = true; });
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(backend->unloads == std::vector<int>{1});
    CHECK_FALSE(gcode_sent_containing("G1 E-80"));
    CHECK_FALSE(moved_on);

    publish_action(AmsAction::UNLOADING);
    CHECK_FALSE(moved_on);
    publish_action(AmsAction::IDLE);
    CHECK(moved_on);
}

TEST_CASE_METHOD(DispatchSurfaceFixture, "Bed drying stops when the filament system errors",
                 "[filament][dispatch][wiring][bed_drying]") {
    clear_filament_macros();
    AmsScope ams(std::make_unique<UnloadRecordingBackend>());
    helix::BedDryingController ctrl(state, api.get(), nullptr);
    bool moved_on = false;

    helix::ui::unload_before_drying(ctrl, [&] { moved_on = true; });
    publish_action(AmsAction::HEATING);
    publish_action(AmsAction::ERROR);
    publish_action(AmsAction::IDLE);

    CHECK_FALSE(moved_on);
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Bed drying stops when the filament system rejects the unload",
                 "[filament][dispatch][wiring][bed_drying]") {
    clear_filament_macros();
    auto owned = std::make_unique<UnloadRecordingBackend>();
    owned->result = AmsErrorHelper::not_connected("test");
    AmsScope ams(std::move(owned));
    helix::BedDryingController ctrl(state, api.get(), nullptr);
    bool moved_on = false;

    helix::ui::unload_before_drying(ctrl, [&] { moved_on = true; });
    // A later op's busy-then-idle must not be read as this unload finishing.
    publish_action(AmsAction::UNLOADING);
    publish_action(AmsAction::IDLE);

    CHECK_FALSE(moved_on);
}

TEST_CASE_METHOD(DispatchSurfaceFixture,
                 "Bed drying stops when the filament system never starts the unload",
                 "[filament][dispatch][wiring][bed_drying]") {
    clear_filament_macros();
    AmsScope ams(std::make_unique<UnloadRecordingBackend>());
    helix::BedDryingController ctrl(state, api.get(), nullptr);
    bool moved_on = false;

    helix::ui::unload_before_drying(ctrl, [&] { moved_on = true; });
    process_lvgl(helix::BedDryingController::kUnloadStartWindowMs + 1000);
    helix::ui::UpdateQueue::instance().drain();
    publish_action(AmsAction::UNLOADING);
    publish_action(AmsAction::IDLE);

    CHECK_FALSE(moved_on);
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
