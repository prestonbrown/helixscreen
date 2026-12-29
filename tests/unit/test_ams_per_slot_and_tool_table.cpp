// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_afc.h"
#include "ams_backend_mock.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "ams_types.h"
#include "printer_discovery.h"
#include "test_helpers/afc_test_access.h"
#include "toolchanger_addon.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

// AFC per-lane load authority (#1194).
//
// AmsBackend::slot_is_actively_loaded()'s legacy default derives a per-slot
// answer from the aggregate pair (current_slot, filament_loaded). AFC publishes
// the truth per lane — AFC_stepper.<lane>.tool_loaded — and the two disagree
// whenever our derivation of the aggregate lags or names the wrong lane. Load,
// Recover and every other affordance built on the predicate needs the lane's own
// answer (#1183).

namespace helix {

/// Feeds the real Moonraker status path so the parse chain under test is the
/// production one (apply_afc_state -> apply_lane_status -> apply_extruder_object).
class AfcPerSlotLoadedHelper : public AmsBackendAfc {
  public:
    AfcPerSlotLoadedHelper() : AmsBackendAfc(nullptr, nullptr) {
        std::vector<std::string> names{"lane1", "lane2", "lane3", "lane4"};
        AfcTestAccess::initialize_slots(*this, names);
    }

    void feed(const nlohmann::json& params_inner) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params_inner, 0.0});
        handle_status_update(notification);
    }

    void feed_stepper(const std::string& lane, const nlohmann::json& data) {
        nlohmann::json params;
        params["AFC_stepper " + lane] = data;
        feed(params);
    }

    /// The aggregate pair the legacy default reads. Set directly so a test can
    /// stage a disagreement without needing a status frame that produces one.
    void force_aggregate(int slot, bool loaded) {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.current_slot = slot;
        system_info_.filament_loaded = loaded;
    }
};
} // namespace helix

namespace {

/// A lane AFC has seated at the extruder.
nlohmann::json tooled_lane() {
    return nlohmann::json{{"tool_loaded", true},
                          {"status", "Tooled"},
                          {"prep", true},
                          {"load", true},
                          {"hub", "Turtle_1"}};
}

/// A lane holding filament that has NOT reached the extruder. AFC's own
/// "Loaded" means loaded-to-hub, which is why tool_loaded is the only signal
/// that answers "is this lane at the toolhead".
nlohmann::json hub_loaded_lane() {
    return nlohmann::json{{"tool_loaded", false}, {"status", "Loaded"},    {"prep", true},
                          {"load", true},         {"loaded_to_hub", true}, {"hub", "Turtle_1"}};
}

/// An idle lane with filament parked at prep, as the live BoxTurtle reports it.
nlohmann::json idle_lane() {
    return nlohmann::json{{"tool_loaded", false},
                          {"status", "None"},
                          {"prep", true},
                          {"load", true},
                          {"hub", "Turtle_1"}};
}

} // namespace

TEST_CASE("AFC per-lane loaded and at-toolhead answers come from the lane and its head",
          "[ams][afc][1194][1183]") {
    struct Row {
        const char* name;
        nlohmann::json lane1;
        nlohmann::json extruder; // AFC_extruder frame, null when none arrives
        int current_slot;        // the aggregate, which must not decide the answer
        bool filament_loaded;
        int loaded_slot; // the only lane actively loaded, -1 for none
        int head_slot;   // the only lane with filament at the head, -1 for none
    };
    auto head = [](bool start, bool end, const nlohmann::json& lane) {
        return nlohmann::json{
            {"tool_start_status", start}, {"tool_end_status", end}, {"lane_loaded", lane}};
    };
    const nlohmann::json none;
    const Row rows[] = {
        {"aggregate agrees", tooled_lane(), none, 0, true, 0, -1},
        {"aggregate names the wrong lane", tooled_lane(), none, 2, true, 0, -1},
        {"aggregate stale-empty", tooled_lane(), none, -1, false, 0, -1},
        {"hub-loaded is not at the toolhead", hub_loaded_lane(), none, 0, true, -1, -1},
        {"unloaded before the aggregate caught up", idle_lane(), none, 0, true, -1, -1},
        {"both sensors", tooled_lane(), head(true, true, "lane1"), 0, true, 0, 0},
        {"entry sensor alone", tooled_lane(), head(true, false, "lane1"), 0, true, 0, 0},
        {"exit sensor alone", tooled_lane(), head(false, true, "lane1"), 0, true, 0, 0},
        {"both clear", tooled_lane(), head(false, false, "lane1"), 0, true, 0, -1},
        {"no lane named", tooled_lane(), head(true, true, nullptr), 0, true, 0, -1},
        {"unknown lane named", tooled_lane(), head(true, true, "lane9"), 0, true, 0, -1},
        {"head names another lane", tooled_lane(), head(true, true, "lane2"), 0, true, 0, 1},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        AfcPerSlotLoadedHelper afc;
        afc.feed_stepper("lane1", row.lane1);
        for (const char* lane : {"lane2", "lane3", "lane4"}) {
            afc.feed_stepper(lane, idle_lane());
        }
        if (!row.extruder.is_null()) {
            nlohmann::json params;
            params["AFC_extruder extruder"] = row.extruder;
            afc.feed(params);
        }
        afc.force_aggregate(row.current_slot, row.filament_loaded);
        for (int slot : {-1, 0, 1, 2, 3, 99}) {
            CAPTURE(slot);
            // -1 marks "no lane" in a row, and slot -1 itself answers false.
            CHECK(afc.slot_is_actively_loaded(slot) == (slot >= 0 && slot == row.loaded_slot));
            CHECK(afc.slot_has_filament_at_toolhead(slot) == (slot >= 0 && slot == row.head_slot));
        }
    }
}

TEST_CASE("AFC lane stays at the toolhead when a frame only moves its status", "[ams][afc][1194]") {
    AfcPerSlotLoadedHelper afc;
    afc.feed_stepper("lane1", tooled_lane());
    // Moonraker sends what changed: AFC moving a tooled lane to "Loaded"
    // leaves tool_loaded, still true, out of the frame.
    afc.feed_stepper("lane1", {{"status", "Loaded"}});
    CHECK(afc.get_slot_info(0).status == SlotStatus::LOADED);
}

// A tool changer's only load signal is toolchanger.tool_number, the tool on the
// carriage (#1199). `tool <name>.mounted` arrives on another object and is not it.

using json = nlohmann::json;

namespace {

/// Drives the real backend's protected notify_status_update handler.
class ToolChangerLoadHelper : public helix::AmsBackendToolChanger {
  public:
    explicit ToolChangerLoadHelper(int tool_count)
        : helix::AmsBackendToolChanger(nullptr, nullptr) {
        std::vector<std::string> names;
        names.reserve(static_cast<size_t>(tool_count));
        for (int i = 0; i < tool_count; ++i) {
            names.push_back("T" + std::to_string(i));
        }
        set_discovered_tools(std::move(names));
    }

    /// Feed one notify_status_update params object.
    void feed(const json& status) {
        handle_status_update(
            json{{"method", "notify_status_update"}, {"params", json::array({status, 0.0})}});
    }

    /// The all-tools-mounted shape our own mock emits.
    static json every_tool_mounted(int tool_count, bool mounted = true) {
        json status = json::object();
        for (int i = 0; i < tool_count; ++i) {
            status["tool T" + std::to_string(i)] = json{{"mounted", mounted}, {"active", false}};
        }
        return status;
    }
};

} // namespace

TEST_CASE("Toolchanger mounted flags never decide which tool is loaded",
          "[ams][toolchanger][1199]") {
    ToolChangerLoadHelper backend(4);
    auto check_loaded = [&](int tool) {
        for (int i = 0; i < 4; ++i) {
            CAPTURE(tool, i);
            CHECK(backend.slot_is_actively_loaded(i) == (i == tool));
            CHECK(backend.can_unload_from_toolhead(i) == (i == tool));
            CHECK(backend.get_slot_info(i).status ==
                  (i == tool ? helix::SlotStatus::LOADED : helix::SlotStatus::AVAILABLE));
        }
    };

    // Tool objects with no carriage frame behind them.
    backend.feed(ToolChangerLoadHelper::every_tool_mounted(4));
    CHECK_FALSE(backend.is_filament_loaded());
    check_loaded(-1);

    // Both in one frame, the mock's shape.
    json status = ToolChangerLoadHelper::every_tool_mounted(4);
    status["toolchanger"] = json{{"status", "ready"}, {"tool_number", 1}};
    backend.feed(status);
    check_loaded(1);

    // A later tool-only delta demotes nothing.
    backend.feed(ToolChangerLoadHelper::every_tool_mounted(4, /*mounted=*/false));
    check_loaded(1);
}

// klipper-toolchanger's optimistic SELECTING is ended by the macro ack (#1183): a
// SELECT_TOOL of the mounted tool is a firmware no-op, so no status frame ever arrives.

using helix::test::ToolChangerHelper;
using json = nlohmann::json;

TEST_CASE("A no-op mount ends on the macro ack and does not lock out the next",
          "[ams][toolchanger][dispatch][1183][1199]") {
    ToolChangerHelper h(5);
    h.feed_status("ready", 4);
    std::vector<helix::AmsAction> trace;
    h.set_event_callback([&](const std::string& event, const std::string&) {
        if (event == helix::AmsBackend::EVENT_STATE_CHANGED) {
            trace.push_back(h.get_current_action());
        }
    });

    REQUIRE(h.change_tool(4).success());
    CHECK(h.sent() == std::vector<std::string>{"SELECT_TOOL TOOL=\"tool T4\""});
    // The panel's completion observer must see the operation start before it ends.
    CHECK(std::find(trace.begin(), trace.end(), helix::AmsAction::SELECTING) != trace.end());

    REQUIRE(h.ack_count() == 1);
    h.ack(0);
    REQUIRE_FALSE(trace.empty());
    CHECK(trace.back() == helix::AmsAction::IDLE);
    REQUIRE_FALSE(h.get_system_info().is_busy());

    // Parallel heads never unload first: the swap arm would mount the remapped
    // tool number instead of the slot the user tapped.
    CHECK_FALSE(h.needs_unload_before_load(h.get_system_info(), /*target_slot=*/2));
    REQUIRE(h.change_tool(2).success());
    REQUIRE(h.sent().size() == 2);
    CHECK(h.sent()[1] == "SELECT_TOOL TOOL=\"tool T2\"");
}

TEST_CASE("Toolchanger macro ack does not truncate a real tool change",
          "[ams][toolchanger][dispatch][1183]") {
    ToolChangerHelper h(5);
    h.feed_status("ready", 0);

    REQUIRE(h.change_tool(3).success());
    REQUIRE(h.ack_count() == 1);

    // For a real change the ack lands before the carriage finishes, so it must
    // not end the operation.
    h.feed(json{{"toolchanger", {{"status", "changing"}}}});
    REQUIRE(h.get_current_action() == helix::AmsAction::SELECTING);

    h.ack(0);
    CHECK(h.get_current_action() == helix::AmsAction::SELECTING);

    // Only the firmware's own terminal frame ends it, and says so to the UI.
    int changes = 0;
    h.set_event_callback([&](const std::string& event, const std::string&) {
        changes += event == helix::AmsBackend::EVENT_STATE_CHANGED;
    });
    h.feed(json{{"toolchanger", {{"status", "ready"}, {"tool_number", 3}}}});
    CHECK(h.get_current_action() == helix::AmsAction::IDLE);
    CHECK(changes > 0);
}

// Which argument form SELECT_TOOL takes

TEST_CASE("A changer whose SELECT_TOOL takes only tool numbers mounts with T=",
          "[ams][toolchanger][dispatch][commands]") {
    // [ff_toolchange] publishes klipper-toolchanger's status objects but its
    // SELECT_TOOL/UNSELECT_TOOL parse only T=<n> or TOOL=T<n>: a quoted
    // TOOL="tool T0" is rejected before anything moves.
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array({"toolchanger", "tool T0", "tool T1", "tool T2", "tool T3",
                                  "ff_tool 0", "ff_toolchange", "ff_tool_offset", "extruder"}));
    ToolChangerHelper h(4);
    h.set_tool_commands(helix::toolchanger_addon::resolve_tool_commands(hw));
    h.feed_status("ready", -1);

    REQUIRE(h.change_tool(0).success());
    REQUIRE(h.sent().size() == 1);
    CHECK(h.sent()[0] == "SELECT_TOOL T=0");
    h.ack(0);

    h.feed_status("ready", 0);
    REQUIRE(h.park_active_tool().success());
    REQUIRE(h.sent().size() == 2);
    CHECK(h.sent()[1] == "UNSELECT_TOOL");

    // No ASSIGN_TOOL and no INITIALIZE_TOOLCHANGER behind that toolchanger object.
    CHECK_FALSE(h.reset_available());
}

using helix::AmsBackendMock;
using helix::AmsState;

using namespace helix::printer;

// Routing provenance
//
// A table that sends every tool to one lane reads two ways: a half-published
// firmware table degrades to it, and a user builds it on purpose. The backend
// records what stands behind the table to tell them apart.

namespace {

/// A backend that echoes its tool table back from the printer, the way AFC,
/// Happy Hare and the non-K1 CFS forks do.
class EchoingBackend : public AmsBackendMock {
  public:
    explicit EchoingBackend(int slots) : AmsBackendMock(slots) {}

    [[nodiscard]] bool reports_firmware_tool_mapping() const override {
        return true;
    }
    [[nodiscard]] uint64_t firmware_tool_mapping_generation() const override {
        return generation;
    }

    uint64_t generation = 0;
};

/// A backend whose table arrives from somewhere else entirely, the way a
/// subscription parse or a plugin's save_variables row delivers one.
class SeededBackend : public AmsBackendMock {
  public:
    explicit SeededBackend(int slots) : AmsBackendMock(slots) {}

    [[nodiscard]] std::vector<int> get_tool_mapping() const override {
        return seeded;
    }

    std::vector<int> seeded;
};

/// A backend whose mapping verb is refused, the way ACE and an idle U1 refuse.
class RefusingBackend : public AmsBackendMock {
  public:
    explicit RefusingBackend(int slots) : AmsBackendMock(slots) {}

  protected:
    helix::AmsError set_tool_mapping_impl(int, int) override {
        return helix::AmsErrorHelper::not_supported("no mapping on this backend");
    }
};

} // namespace

TEST_CASE("Routing provenance: a table is vouched for by our UI or the printer's echo",
          "[ams][tool_mapping][provenance][1422]") {
    AmsBackendMock mock(4);
    RefusingBackend refusing(4);
    EchoingBackend no_echo_yet(4);
    EchoingBackend echoed(4);
    echoed.generation = 1;
    struct Row {
        const char* name;
        AmsBackendMock* backend;
        bool share_from_ui; // aim T1 at T0's lane
        ToolMappingOrigin origin;
    };
    const Row rows[] = {
        {"untouched", &mock, false, ToolMappingOrigin::Unvouched},
        {"set by our UI", &mock, true, ToolMappingOrigin::Deliberate},
        {"refused write", &refusing, true, ToolMappingOrigin::Unvouched},
        {"echo not arrived", &no_echo_yet, false, ToolMappingOrigin::Unvouched},
        {"echo arrived", &echoed, false, ToolMappingOrigin::Deliberate},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        row.backend->set_operation_delay(0);
        REQUIRE(row.backend->start());
        if (row.share_from_ui) {
            row.backend->set_tool_mapping(1, 0);
        }
        CHECK(row.backend->tool_mapping_origin() == row.origin);
        row.backend->stop();
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "Routing provenance reaches the preview through AmsState",
                 "[ams][tool_mapping][provenance][1422]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);

    // A share the user built: the print comes out one color and the preview says so.
    auto shared = std::make_unique<AmsBackendMock>(4);
    auto* backend = shared.get();
    backend->set_operation_delay(0);
    REQUIRE(backend->start());
    ams.set_backend(std::move(shared));
    for (int tool = 0; tool < 4; ++tool) {
        REQUIRE(backend->set_tool_mapping(tool, 0));
    }
    const uint32_t lane0 = backend->get_slot_info(0).color_rgb;
    CHECK(ams.routed_tool_colors() == decltype(ams.routed_tool_colors())(4, lane0));
    ams.clear_backends();

    // The same routing arriving as a table nobody chose leaves the file's own palette.
    auto seeded = std::make_unique<SeededBackend>(4);
    auto* collapsed = seeded.get();
    collapsed->set_operation_delay(0);
    REQUIRE(collapsed->start());
    collapsed->seeded = {0, 0, 0, 0};
    ams.set_backend(std::move(seeded));
    REQUIRE(collapsed->tool_mapping_origin() == ToolMappingOrigin::Unvouched);
    CHECK(ams.routed_tool_colors().empty());

    ams.clear_backends();
    ams.deinit_subjects();
}
