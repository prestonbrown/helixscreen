// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_backend_conformance.cpp
 * @brief What the AmsBackend contract promises, asserted over every backend at once.
 *
 * Each filament backend implements cancel(), reset(), slot validation, edits and
 * bypass on its own, so "they all agree" is a property no per-backend file can
 * see. This file names no backend in an assertion: it builds each one and checks
 * the same statement against all of them.
 *
 * Two sources of backends:
 *
 *   1. Every AmsType the production factory builds, started and idle with no
 *      status yet (the shape test_ams_backend_factory_print_gate.cpp uses, which
 *      owns the print-active gate; nothing here repeats it).
 *   2. The mock-hardware personas whose production backend is driven end to end
 *      over MoonrakerClientMock: real discovery over the mock's objects builds
 *      the backend, and the mock's own status frame populates it.
 *
 * Where backends legitimately differ, each property is written as the weakest
 * statement every backend satisfies, so a backend that drifts further fails and
 * the differences themselves stay a decision for a person rather than a test.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "ams_backend.h"
#include "ams_backend_toolchanger.h"
#include "ams_dryer.h"
#include "ams_error.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/scoped_env.h"
#include "test_helpers/scoped_runtime_config.h"

#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

/// AmsType is a plain 0..N enum with no sentinel; create() returns nullptr past
/// the last value, so probing a fixed range picks up an added type unasked.
constexpr int kAmsTypeProbeLimit = 64;

/// The backends create() must produce in this build, read from the build gates.
constexpr int kExpectedBackendCount = 3
#if HELIX_HAS_IFS
                                      + 1
#endif
#if HELIX_HAS_CFS
                                      + 1
#endif
#if HELIX_HAS_ACE
                                      + 1
#endif
#if HELIX_HAS_QIDI
                                      + 1
#endif
#if HELIX_HAS_SNAPMAKER
                                      + 1
#endif
    ;

/// Indices no backend has a slot or tool at: below the bypass sentinel (-2) and
/// far past any unit count. -3 is not -1 ("whatever is active") or -2 (bypass).
constexpr int kNegativeIndex = -3;
constexpr int kFarIndex = 999;

/// A token that would run as a command of its own if a field reached the wire
/// with its line break intact.
constexpr const char* kInjectedCommand = "HELIX_INJECTED_COMMAND";

std::string describe(const helix::AmsError& e) {
    return "result=" + std::to_string(static_cast<int>(e.result)) + " (" + e.technical_msg + ")";
}

/// Every problem with @p info's shape, empty when it is self-consistent. Absent
/// units reserve an index range without reporting bays, so they are skipped.
std::vector<std::string> structure_problems(const helix::AmsBackend& backend,
                                            const helix::AmsSystemInfo& info, int& slots_seen) {
    std::vector<std::string> problems;
    std::set<int> seen;
    for (size_t u = 0; u < info.units.size(); ++u) {
        const helix::AmsUnit& unit = info.units[u];
        if (unit.absent) {
            continue;
        }
        const std::string where = "unit " + std::to_string(u);
        if (static_cast<int>(unit.slots.size()) != unit.slot_count) {
            problems.push_back(where + ": slot_count " + std::to_string(unit.slot_count) + " but " +
                               std::to_string(unit.slots.size()) + " slots");
        }
        for (size_t local = 0; local < unit.slots.size(); ++local) {
            const helix::SlotInfo& slot = unit.slots[local];
            const int expected = unit.first_slot_global_index + static_cast<int>(local);
            if (slot.global_index != expected) {
                problems.push_back(where + " slot " + std::to_string(local) + ": global_index " +
                                   std::to_string(slot.global_index) + ", expected " +
                                   std::to_string(expected));
            }
            if (!seen.insert(slot.global_index).second) {
                problems.push_back("global_index " + std::to_string(slot.global_index) +
                                   " listed twice");
            }
            const helix::SlotInfo served = backend.get_slot_info(slot.global_index);
            if (served.global_index != slot.global_index || served.material != slot.material) {
                problems.push_back("get_slot_info(" + std::to_string(slot.global_index) +
                                   ") serves global_index " + std::to_string(served.global_index) +
                                   " material '" + served.material + "', system info lists '" +
                                   slot.material + "'");
            }
            ++slots_seen;
        }
    }
    return problems;
}

/// Every problem with what reached the wire: an empty script, or a line that
/// begins with kInjectedCommand, which only a field's own line break puts there.
std::vector<std::string> wire_problems(const std::vector<std::string>& scripts) {
    std::vector<std::string> problems;
    for (const std::string& script : scripts) {
        if (script.find_first_not_of(" \t\r\n") == std::string::npos) {
            problems.push_back("an empty script");
            continue;
        }
        size_t start = 0;
        while (start <= script.size()) {
            const size_t end = script.find('\n', start);
            const std::string line =
                script.substr(start, end == std::string::npos ? std::string::npos : end - start);
            const size_t first = line.find_first_not_of(" \t\r");
            if (first != std::string::npos &&
                line.compare(first, std::string(kInjectedCommand).size(), kInjectedCommand) == 0) {
                problems.push_back("an injected line in: " + script);
            }
            if (end == std::string::npos) {
                break;
            }
            start = end + 1;
        }
    }
    return problems;
}

// ============================================================================
// Source 1: everything the factory builds, idle, before any status
// ============================================================================

struct FactoryConformance : public LVGLTestFixture {
    FactoryConformance() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(mock_client, state);
        // Idle printer: nothing below is about the print gate.
        helix::test::set_wire_state(state, helix::PrintJobState::STANDBY);
    }

    /// One backend from the production factory, started and idle, with the wire
    /// history cleared. A backend that cannot reach that state fails here rather
    /// than refusing every op as not_connected, which would pass every
    /// "refused" property below for the wrong reason.
    std::unique_ptr<helix::AmsBackend> build(helix::AmsType type) {
        auto backend = helix::AmsBackend::create(type, api.get(), &mock_client);
        if (!backend) {
            return nullptr;
        }
        REQUIRE(backend->get_type() == type);
        // Tool Changer (and INDX on it) starts only once its tools are named.
        if (auto* tc = dynamic_cast<helix::AmsBackendToolChanger*>(backend.get())) {
            tc->set_discovered_tools({"tool0", "tool1"});
        }
        REQUIRE(backend->start().success());
        REQUIRE(backend->is_running());
        REQUIRE(backend->get_current_action() == helix::AmsAction::IDLE);
        helix::ui::UpdateQueue::instance().drain();
        mock_client.clear_gcode_script_history();
        return backend;
    }

    /// What reached the wire since the last clear, once the UI queue has run
    /// whatever the call queued (several backends send from a queued hop).
    std::vector<std::string> sent() {
        helix::ui::UpdateQueue::instance().drain();
        return mock_client.gcode_script_history();
    }

    std::vector<helix::AmsType> buildable_types() {
        std::vector<helix::AmsType> types;
        for (int raw = 1; raw < kAmsTypeProbeLimit; ++raw) {
            const auto type = static_cast<helix::AmsType>(raw);
            if (helix::AmsBackend::create(type, api.get(), &mock_client)) {
                types.push_back(type);
            }
        }
        return types;
    }

    MoonrakerClientMock mock_client;
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
};

struct IndexedOp {
    const char* name;
    std::function<helix::AmsError(helix::AmsBackend&, int)> invoke;
    std::vector<int> indices;
};

/// The ops whose index must name a real slot or tool, and the bad indices each
/// is asked with. unload_filament is absent: several backends unload whatever is
/// active and ignore the index. change_tool is asked only the negative index: a
/// backend with no tool list yet accepts any non-negative T number.
const std::vector<IndexedOp>& indexed_ops() {
    static const std::vector<IndexedOp> ops = {
        {"load_filament",
         [](helix::AmsBackend& b, int i) { return b.load_filament(i); },
         {kNegativeIndex, kFarIndex}},
        {"select_slot",
         [](helix::AmsBackend& b, int i) { return b.select_slot(i); },
         {kNegativeIndex, kFarIndex}},
        {"change_tool",
         [](helix::AmsBackend& b, int i) { return b.change_tool(i); },
         {kNegativeIndex}},
        {"apply_user_edit",
         [](helix::AmsBackend& b, int i) {
             helix::SlotInfo edit;
             edit.material = "PLA";
             edit.color_rgb = 0x112233;
             return b.apply_user_edit(i, edit);
         },
         {kNegativeIndex, kFarIndex}},
    };
    return ops;
}

} // namespace

TEST_CASE_METHOD(FactoryConformance,
                 "conformance: an idle cancel leaves every backend idle, and a refused one "
                 "sends nothing",
                 "[ams][conformance][cancel]") {
    // The interface leaves what an idle cancel does open, and backends answer it
    // four ways (success with nothing sent, success with a command, not_supported,
    // wrong_state). What all of them owe: the backend is not left busy, and an
    // answer that says "not done" did not do it anyway.
    int checked = 0;
    for (helix::AmsType type : buildable_types()) {
        CAPTURE(helix::ams_type_to_string(type));
        auto backend = build(type);
        REQUIRE(backend != nullptr);

        const helix::AmsError err = backend->cancel();
        const std::vector<std::string> wire = sent();
        CAPTURE(describe(err), wire);

        CHECK_FALSE(helix::ams_action_is_busy(backend->get_current_action()));
        CHECK((err.success() || wire.empty()));
        ++checked;
    }
    CHECK(checked >= kExpectedBackendCount);
}

TEST_CASE_METHOD(FactoryConformance,
                 "conformance: an idle clear_fault sends none of what cancel sends",
                 "[ams][conformance][clear_fault]") {
    // clear_fault() is reached mid-print from the sidebar's Reset and is never an
    // operation cancel, which on some firmware is CANCEL_PRINT or an unload. The
    // cancel each backend would send is derived here, not listed.
    int checked = 0;
    for (helix::AmsType type : buildable_types()) {
        CAPTURE(helix::ams_type_to_string(type));

        auto canceller = build(type);
        REQUIRE(canceller != nullptr);
        (void)canceller->cancel();
        const std::vector<std::string> cancel_wire = sent();
        canceller.reset();

        auto backend = build(type);
        REQUIRE(backend != nullptr);
        const helix::AmsError err = backend->clear_fault(-1);
        const std::vector<std::string> clear_wire = sent();
        CAPTURE(describe(err), cancel_wire, clear_wire);

        std::vector<std::string> shared;
        for (const std::string& line : clear_wire) {
            for (const std::string& cancel_line : cancel_wire) {
                if (line == cancel_line) {
                    shared.push_back(line);
                }
            }
        }
        CHECK(shared.empty());
        CHECK_FALSE(helix::ams_action_is_busy(backend->get_current_action()));
        ++checked;
    }
    CHECK(checked >= kExpectedBackendCount);
}

TEST_CASE_METHOD(FactoryConformance,
                 "conformance: an index no slot or tool has is refused and sends nothing",
                 "[ams][conformance][slot_index]") {
    int checked = 0;
    for (helix::AmsType type : buildable_types()) {
        CAPTURE(helix::ams_type_to_string(type));
        auto backend = build(type);
        REQUIRE(backend != nullptr);

        // One verdict per backend: every op and index that was accepted or that
        // reached the wire, named.
        std::vector<std::string> leaks;
        for (const IndexedOp& op : indexed_ops()) {
            for (int index : op.indices) {
                mock_client.clear_gcode_script_history();
                const helix::AmsError err = op.invoke(*backend, index);
                const std::vector<std::string> wire = sent();
                if (err.success() || !wire.empty()) {
                    leaks.push_back(std::string(op.name) + "(" + std::to_string(index) + "): " +
                                    describe(err) + ", sent " + std::to_string(wire.size()));
                }
            }
        }
        CAPTURE(leaks);
        CHECK(leaks.empty());
        ++checked;
    }
    CHECK(checked >= kExpectedBackendCount);
}

TEST_CASE_METHOD(FactoryConformance,
                 "conformance: reset and recover send nothing when they refuse, and refuse "
                 "when their availability says no",
                 "[ams][conformance][recovery]") {
    struct Recovery {
        const char* name;
        std::function<helix::AmsError(helix::AmsBackend&)> invoke;
        std::function<bool(const helix::AmsBackend&)> available;
    };
    const std::vector<Recovery> recoveries = {
        {"reset", [](helix::AmsBackend& b) { return b.reset(); },
         [](const helix::AmsBackend& b) { return b.reset_available(); }},
        {"recover", [](helix::AmsBackend& b) { return b.recover(); },
         [](const helix::AmsBackend& b) { return b.recover_available(); }},
    };

    int checked = 0;
    for (helix::AmsType type : buildable_types()) {
        CAPTURE(helix::ams_type_to_string(type));
        std::vector<std::string> problems;
        for (const Recovery& r : recoveries) {
            // Fresh each time: a reset that ran leaves state a recover would see.
            auto backend = build(type);
            REQUIRE(backend != nullptr);
            const bool available = r.available(*backend);
            const helix::AmsError err = r.invoke(*backend);
            const std::vector<std::string> wire = sent();
            if (!err.success() && !wire.empty()) {
                problems.push_back(std::string(r.name) + " refused (" + describe(err) +
                                   ") yet sent " + std::to_string(wire.size()));
            }
            if (!available && err.success()) {
                problems.push_back(std::string(r.name) + " reports unavailable yet succeeded");
            }
        }
        CAPTURE(problems);
        CHECK(problems.empty());
        ++checked;
    }
    CHECK(checked >= kExpectedBackendCount);
}

TEST_CASE_METHOD(FactoryConformance,
                 "conformance: every backend's system info is self-consistent at rest",
                 "[ams][conformance][system_info]") {
    int checked = 0;
    int slots_seen = 0;
    for (helix::AmsType type : buildable_types()) {
        CAPTURE(helix::ams_type_to_string(type));
        auto backend = build(type);
        REQUIRE(backend != nullptr);

        const std::vector<std::string> problems =
            structure_problems(*backend, backend->get_system_info(), slots_seen);
        CAPTURE(problems);
        CHECK(problems.empty());
        ++checked;
    }
    CHECK(checked >= kExpectedBackendCount);
    // Tool Changer lists the two tools build() names, so the walk above saw a
    // slot whatever else this build leaves empty at rest.
    CHECK(slots_seen > 0);
}

// ============================================================================
// Source 2: mock-hardware personas, populated by the mock's own frame
// ============================================================================

namespace {

/// A HELIX_MOCK_AMS mode the production backend runs on, as --test runs it:
/// discovery over MoonrakerClientMock's objects builds the backend, and the
/// mock's status frame populates it.
struct PersonaConformance : public LVGLTestFixture {
    helix::PrinterState state;
    std::optional<helix::ScopedEnv> ams;
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    std::optional<MoonrakerClientMock> mock;
    std::unique_ptr<MoonrakerAPIMock> api;
    std::unique_ptr<helix::AmsBackend> backend;

    void build(const char* mode, helix::AmsType expected) {
        ams.emplace("HELIX_MOCK_AMS", mode);
        {
            ScopedRuntimeConfig scoped;
            auto* config = get_runtime_config();
            config->test_mode = true;
            config->use_real_ams = false;
            REQUIRE(config->should_mock_ams());
            // The mock backend declines: this mode is mock hardware.
            REQUIRE(helix::AmsBackend::create(helix::AmsType::NONE, nullptr, nullptr) == nullptr);

            mock.emplace(MoonrakerClientMock::PrinterType::VORON_24, 100.0);
            state.init_subjects(false);
            helix::test::set_wire_state(state, helix::PrintJobState::STANDBY);
            api = std::make_unique<MoonrakerAPIMock>(*mock, state);
            const helix::PrinterDiscovery hw = mock->hardware();
            REQUIRE(hw.mmu_type() == expected);
            backend = helix::AmsBackend::create(hw.mmu_type(), api.get(), &*mock, &hw);
            REQUIRE(backend != nullptr);
            REQUIRE(backend->get_type() == expected);
            backend->set_discovery(hw);
            REQUIRE(backend->start().success());
        }
        // Every object this mode's mock hardware publishes, as the subscription's
        // first frame would carry it.
        const nlohmann::json frame = mock->mock_ams_hardware_status();
        if (!frame.empty()) {
            mock->dispatch_status_update(frame);
        }
        process_lvgl(500);
        REQUIRE(backend->get_system_info().total_slots > 0);
        mock->clear_gcode_script_history();
    }

    std::vector<std::string> sent() {
        helix::ui::UpdateQueue::instance().drain();
        return mock->gcode_script_history();
    }
};

/// The personas whose production backend is proven to populate over mock frames
/// (test_mock_real_ams_backends.cpp drives each one through a load and unload).
auto persona_rows() {
    return Catch::Generators::table<const char*, helix::AmsType>({
        {"tradrack", helix::AmsType::HAPPY_HARE},
        {"afc", helix::AmsType::AFC},
#if HELIX_HAS_ACE
        {"ace", helix::AmsType::ACE},
#endif
    });
}

} // namespace

TEST_CASE_METHOD(PersonaConformance,
                 "conformance: a populated backend's system info is self-consistent",
                 "[ams][conformance][system_info][real_backend]") {
    auto [mode, type] = GENERATE(persona_rows());
    CAPTURE(mode);
    build(mode, type);

    const helix::AmsSystemInfo info = backend->get_system_info();
    int slots_seen = 0;
    std::vector<std::string> problems = structure_problems(*backend, info, slots_seen);
    // The active slot is none, bypass, or one the listing holds.
    if (info.current_slot != -1 && info.current_slot != -2 &&
        info.get_slot_global(info.current_slot) == nullptr) {
        problems.push_back("current_slot " + std::to_string(info.current_slot) + " is not listed");
    }
    CAPTURE(problems);
    CHECK(problems.empty());
    CHECK(slots_seen > 0);
}

TEST_CASE_METHOD(PersonaConformance,
                 "conformance: a populated backend refuses an index no slot or tool has",
                 "[ams][conformance][slot_index][real_backend]") {
    auto [mode, type] = GENERATE(persona_rows());
    CAPTURE(mode);
    build(mode, type);

    std::vector<std::string> leaks;
    for (const IndexedOp& op : indexed_ops()) {
        for (int index : op.indices) {
            mock->clear_gcode_script_history();
            const helix::AmsError err = op.invoke(*backend, index);
            const std::vector<std::string> wire = sent();
            if (err.success() || !wire.empty()) {
                leaks.push_back(std::string(op.name) + "(" + std::to_string(index) +
                                "): " + describe(err) + ", sent " + std::to_string(wire.size()));
            }
        }
    }
    CAPTURE(leaks);
    CHECK(leaks.empty());
}

TEST_CASE_METHOD(PersonaConformance,
                 "conformance: bypass is refused while filament is at the toolhead",
                 "[ams][conformance][bypass][real_backend]") {
    auto [mode, type] = GENERATE(persona_rows());
    CAPTURE(mode);
    build(mode, type);
    // Every listed persona boots with a lane loaded to the toolhead.
    REQUIRE(backend->is_filament_loaded());

    const helix::AmsError err = backend->enable_bypass();
    const std::vector<std::string> wire = sent();
    CAPTURE(describe(err), wire);
    CHECK_FALSE(err.success());
    CHECK(wire.empty());
    CHECK_FALSE(backend->is_bypass_active());
}

TEST_CASE_METHOD(PersonaConformance,
                 "conformance: a line break in an edited field never reaches the wire as a "
                 "command",
                 "[ams][conformance][gcode][real_backend]") {
    auto [mode, type] = GENERATE(persona_rows());
    CAPTURE(mode);
    build(mode, type);

    helix::SlotInfo edit = backend->get_slot_info(0);
    const std::string tail = std::string("\n") + kInjectedCommand + " X=1";
    edit.material = "PLA" + tail;
    edit.brand = "Brand" + tail;
    edit.spool_name = "Spool" + tail;

    const helix::AmsError err = backend->apply_user_edit(0, edit);
    process_lvgl(100);
    const std::vector<std::string> wire = sent();
    CAPTURE(describe(err), wire);
    const std::vector<std::string> problems = wire_problems(wire);
    CAPTURE(problems);
    CHECK(problems.empty());
}

TEST_CASE_METHOD(PersonaConformance,
                 "conformance: a dryer start outside the unit's limits that is refused sends "
                 "nothing",
                 "[ams][conformance][dryer][real_backend]") {
    auto [mode, type] = GENERATE(persona_rows());
    CAPTURE(mode);
    build(mode, type);

    auto* dryer = backend->as<helix::IDryer>();
    if (dryer == nullptr || !dryer->get_dryer_info(0).supported) {
        SUCCEED("no dryer on this persona");
        return;
    }
    const helix::DryerInfo limits = dryer->get_dryer_info(0);
    CAPTURE(limits.min_temp_c, limits.max_temp_c, limits.max_duration_min);

    struct Request {
        float temp_c;
        int duration_min;
    };
    const float in_range_temp = (limits.min_temp_c + limits.max_temp_c) / 2.0f;
    const std::vector<Request> requests = {
        {limits.max_temp_c + 40.0f, 60},
        {limits.min_temp_c - 20.0f, 60},
        {in_range_temp, limits.max_duration_min + 600},
    };
    std::vector<std::string> leaks;
    for (const Request& r : requests) {
        mock->clear_gcode_script_history();
        const helix::AmsError err = dryer->start_drying(r.temp_c, r.duration_min, -1, 0);
        const std::vector<std::string> wire = sent();
        if (!err.success() && !wire.empty()) {
            leaks.push_back(std::to_string(r.temp_c) + "C/" + std::to_string(r.duration_min) +
                            "min refused (" + describe(err) + ") yet sent " + wire.front());
        }
        if (err.success()) {
            (void)dryer->stop_drying(0);
            helix::ui::UpdateQueue::instance().drain();
        }
    }
    CAPTURE(leaks);
    CHECK(leaks.empty());
}

TEST_CASE_METHOD(PersonaConformance,
                 "conformance: an accepted material and color edit reads back from the slot",
                 "[ams][conformance][edit][real_backend]") {
    auto [mode, type] = GENERATE(persona_rows());
    CAPTURE(mode);
    build(mode, type);

    helix::SlotInfo edit = backend->get_slot_info(0);
    edit.material = "PETG";
    edit.color_rgb = 0x123456;
    const helix::AmsError err = backend->apply_user_edit(0, edit);
    CAPTURE(describe(err));
    // A refusal (a Spoolman pull mode that owns the gate map, say) is the
    // backend's answer to give; only an accepted edit owes the read-back.
    if (!err.success()) {
        SUCCEED("edit refused");
        return;
    }
    process_lvgl(500);
    const helix::SlotInfo after = backend->get_slot_info(0);
    CAPTURE(after.material, after.color_rgb);
    CHECK(after.material == "PETG");
    CHECK(after.color_rgb == 0x123456u);
}
