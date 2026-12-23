// SPDX-License-Identifier: GPL-3.0-or-later

// HELIX_MOCK_AMS modes that are mock HARDWARE: MoonrakerClientMock publishes what
// the firmware does and answers its G-code, so --test runs the production backend.

#include "../lvgl_test_fixture.h"
#include "ams_backend.h"
#include "ams_dryer.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_discovery_sequence.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/scoped_env.h"
#include "test_helpers/scoped_runtime_config.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;

namespace {

/// The default persona: Happy Hare 4 on a four-gate ERCF.
struct HappyHareMock : LVGLTestFixture {
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", nullptr};
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    std::optional<MoonrakerClientMock> mock;

    HappyHareMock() {
        mock.emplace(MoonrakerClientMock::PrinterType::VORON_24, 100.0);
    }

    json mmu() {
        return mock->impl().happy_hare_mmu_status();
    }
};

/// --test as the app runs a mock-hardware mode: real discovery over the mock's objects
/// builds the production backend, which then talks to the mock through its frames.
struct ProductionOverMock : LVGLTestFixture {
    helix::PrinterState state;
    std::optional<MoonrakerClientMock> mock;
    std::unique_ptr<MoonrakerAPIMock> api;
    std::unique_ptr<helix::AmsBackend> backend;

    void build(helix::AmsType expected) {
        ScopedRuntimeConfig scoped;
        auto* config = get_runtime_config();
        config->test_mode = true;
        config->use_real_ams = false;
        REQUIRE(config->should_mock_ams());
        // The mock backend declines: this mode is mock hardware.
        REQUIRE(helix::AmsBackend::create(helix::AmsType::NONE, nullptr, nullptr) == nullptr);

        mock.emplace(MoonrakerClientMock::PrinterType::VORON_24, 100.0);
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(*mock, state);
        const helix::PrinterDiscovery hw = mock->hardware();
        REQUIRE(hw.mmu_type() == expected);
        backend = helix::AmsBackend::create(hw.mmu_type(), api.get(), &*mock, &hw);
        REQUIRE(backend != nullptr);
        CHECK(backend->get_type() == expected);
        backend->set_discovery(hw);
        REQUIRE(backend->start().success());
    }

    void settle(int ms) {
        process_lvgl(ms);
    }
};
} // namespace

TEST_CASE_METHOD(ProductionOverMock,
                 "Happy Hare unit modes: the production backend loads and unloads over mock frames",
                 "[ams][mock][happy_hare][real_backend]") {
    auto [mode, vendor] = GENERATE(table<const char*, const char*>(
        {{"hh_qidi", "QIDI"}, {"tradrack", "Tradrack"}, {"kms", "KMS"}}));
    CAPTURE(mode);
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", mode};
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    build(helix::AmsType::HAPPY_HARE);
    mock->dispatch_status_update(mock->impl().happy_hare_status_json());
    settle(500);

    helix::AmsSystemInfo info = backend->get_system_info();
    REQUIRE_FALSE(info.units.empty());
    CHECK(info.units[0].model == vendor);
    CHECK(info.current_slot == 0);
    CHECK(info.filament_loaded);

    REQUIRE(backend->unload_filament(-1).success());
    settle(3500);
    info = backend->get_system_info();
    CHECK_FALSE(info.filament_loaded);
    CHECK(mock->impl().happy_hare_mmu_status()["filament_pos"] == 0);

    REQUIRE(backend->load_filament(2).success());
    settle(3500);
    info = backend->get_system_info();
    CHECK(info.current_slot == 2);
    CHECK(info.filament_loaded);
    CHECK(mock->impl().happy_hare_mmu_status()["gate"] == 2);
}

namespace {
/// Subscribes the way the discovery sequence does, so the mock answers with the fields
/// named, and returns the reply's snapshot.
json subscribe_like_discovery(MoonrakerClientMock& mock) {
    const json objects =
        helix::MoonrakerDiscoverySequence::build_subscription_objects(mock.hardware());
    json snapshot;
    mock.send_jsonrpc(
        "printer.objects.subscribe", json{{"objects", objects}},
        [&snapshot](const json& reply) { snapshot = reply["result"]["status"]; },
        [](const MoonrakerError&) {});
    return snapshot;
}
} // namespace

TEST_CASE("Happy Hare mock: every field it publishes reaches a subscribed client",
          "[ams][mock][happy_hare][subscription]") {
    // The mock publishes what the production backend reads. Moonraker sends a client only
    // the fields it subscribed, so a field published here but missing from the
    // subscription never reaches a real printer's backend.
    helix::ScopedEnv development{"HELIX_MOCK_HH_DEVELOPMENT", "1"};
    HappyHareMock hh;
    (void)subscribe_like_discovery(*hh.mock);
    const json full = hh.mmu();
    const json delivered = hh.mock->impl().happy_hare_mmu_frame();
    const std::vector<std::string> not_read = {};
    std::vector<std::string> dropped;
    for (const auto& [key, value] : full.items()) {
        if (!delivered.contains(key)) {
            dropped.push_back(key);
        }
    }
    CHECK(dropped == not_read);
}

TEST_CASE_METHOD(ProductionOverMock,
                 "Happy Hare: gate weights reach the production backend through its subscription",
                 "[ams][mock][happy_hare][real_backend][subscription]") {
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", "happy_hare"};
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    build(helix::AmsType::HAPPY_HARE);
    // Lane records file only for a backend AmsState has stamped an index onto.
    helix::AmsBackend* const hh = backend.get();
    helix::AmsState::instance().set_backend(std::move(backend));
    struct Unregister {
        helix::AmsBackend* hh;
        ~Unregister() {
            hh->stop();
            helix::ui::UpdateQueue::instance().drain_until_empty();
            helix::AmsState::instance().clear_backends();
            helix::ui::UpdateQueue::instance().drain_until_empty();
        }
    } unregister{hh};
    const json snapshot = subscribe_like_discovery(*mock);
    REQUIRE(snapshot.contains("mmu"));
    mock->dispatch_status_update(snapshot);
    settle(500);
    REQUIRE(mock->gcode_script("MMU_GATE_MAP GATE=1 WEIGHT=420 INITIAL_WEIGHT=750 QUIET=1") == 0);
    settle(500);

    const helix::SlotInfo slot = hh->get_slot_info(1);
    CHECK(slot.remaining_weight_g == Catch::Approx(420.0f));
    CHECK(slot.total_weight_g == Catch::Approx(750.0f));
}

TEST_CASE_METHOD(ProductionOverMock,
                 "AFC unit modes: the production backend loads and unloads over mock frames",
                 "[ams][mock][afc][real_backend]") {
    auto [mode, instance] = GENERATE(
        table<const char*, const char*>({{"quattro_box", "QuattroBox_1"}, {"afc_bmcu", "BMCU_1"}}));
    CAPTURE(mode);
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", mode};
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    build(helix::AmsType::AFC);
    mock->dispatch_status_update(mock->impl().afc_rig_status_json());
    settle(500);

    helix::AmsSystemInfo info = backend->get_system_info();
    REQUIRE(info.units.size() == 1);
    CAPTURE(info.units[0].name);
    CHECK(info.units[0].name.find(instance) != std::string::npos);
    CHECK(info.units[0].slot_count == 4);
    CHECK(info.current_slot == 0);

    REQUIRE(backend->unload_filament(-1).success());
    settle(2500);
    CHECK(mock->impl().afc_rig_status_json()["AFC"]["current_load"].is_null());
    CHECK(backend->get_system_info().current_slot == -1);

    REQUIRE(backend->load_filament(2).success());
    settle(2500);
    CHECK(mock->impl().afc_rig_status_json()["AFC"]["current_load"] == "lane3");
    CHECK(backend->get_system_info().current_slot == 2);
}

TEST_CASE_METHOD(ProductionOverMock,
                 "AFC rigs: the production backend builds each rig's units from mock frames",
                 "[ams][mock][afc][real_backend]") {
    using helix::PathTopology;
    struct Unit {
        int lanes;
        PathTopology topology;
        bool hub_sensor;
    };
    constexpr PathTopology kHub = PathTopology::HUB;
    constexpr PathTopology kParallel = PathTopology::PARALLEL;
    // Every rig loads lane1, the first lane of its first unit. mounted_tool is the tool
    // whose extruder holds it, -1 where there is one extruder and so no carriage.
    const auto [mode, units, mounted_tool] =
        GENERATE_COPY(table<const char*, std::vector<Unit>, int>({
            {"multi", {{4, kHub, true}, {2, kHub, true}}, -1},
            {"mixed", {{4, kParallel, false}, {4, kHub, true}, {4, kHub, true}}, 0},
            {"vivid", {{4, kHub, true}, {4, kHub, true}, {4, kHub, true}}, -1},
            {"htlf", {{4, PathTopology::MIXED, true}, {3, kParallel, false}}, 0},
            {"torture",
             {{4, kHub, true},
              {2, kParallel, false},
              {4, kHub, true},
              {2, kHub, true},
              {4, kHub, true}},
             0},
            {"stealth",
             {{4, kParallel, false},
              {4, kHub, true},
              {4, kHub, true},
              {4, kHub, true},
              {4, kHub, true}},
             0},
            {"afc_direct",
             {{4, kHub, true},
              {1, kParallel, false},
              {4, kHub, true},
              {2, kHub, true},
              {4, kHub, true},
              {4, kHub, true}},
             0},
        }));
    CAPTURE(mode);
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", mode};
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    build(helix::AmsType::AFC);
    mock->dispatch_status_update(mock->impl().afc_rig_status_json());
    settle(100);

    const helix::AmsSystemInfo info = backend->get_system_info();
    REQUIRE(info.units.size() == units.size());
    for (size_t u = 0; u < units.size(); ++u) {
        CAPTURE(u, info.units[u].name);
        CHECK(info.units[u].slot_count == units[u].lanes);
        CHECK(info.units[u].topology == units[u].topology);
        CHECK(info.units[u].has_hub_sensor == units[u].hub_sensor);
    }
    CHECK(info.current_slot == 0);
    CHECK(info.mounted_tool == mounted_tool);
    // AFC's virtual bypass switch, which it makes when no bypass sensor is fitted.
    CHECK_FALSE(info.has_hardware_bypass_sensor);
    // Every head knows whether it holds filament: the rig's config names each toolhead
    // sensor, as a real printer's configfile answer does.
    for (int head = 0; head < backend->filament_head_count(); ++head) {
        CAPTURE(head);
        CHECK(backend->head_has_filament(head).has_value());
    }
}

TEST_CASE_METHOD(ProductionOverMock,
                 "A prepfault lane reaches the production backend as a fault at its prep sensor",
                 "[ams][mock][real_backend][prep]") {
    auto [mode, type] = GENERATE(table<const char*, helix::AmsType>(
        {{"afc", helix::AmsType::AFC}, {"hh_3ms", helix::AmsType::HAPPY_HARE}}));
    CAPTURE(mode);
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", mode};
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    helix::ScopedEnv fill{"HELIX_MOCK_AMS_FILL", "100,prepfault"};
    build(type);
    mock->dispatch_status_update(type == helix::AmsType::AFC
                                     ? mock->impl().afc_rig_status_json()
                                     : mock->impl().happy_hare_status_json());
    settle(500);

    const helix::SlotInfo faulted = backend->get_slot_info(1);
    REQUIRE(faulted.error.has_value());
    CHECK(faulted.error->sensor == helix::LaneSensor::PREP);
    const helix::SlotInfo other = backend->get_slot_info(0);
    CHECK_FALSE(other.error.has_value());
}

TEST_CASE_METHOD(ProductionOverMock,
                 "ACE mode: the production backend reads one ACE Pro and swaps over mock frames",
                 "[ams][mock][ace][real_backend]") {
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", "ace"};
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    build(helix::AmsType::ACE);
    settle(500);

    helix::AmsSystemInfo info = backend->get_system_info();
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].slot_count == 4);
    CHECK(info.current_slot == 0);
    CHECK(info.filament_loaded);
    CHECK(backend->get_slot_info(0).status == helix::SlotStatus::LOADED);
    CHECK(backend->get_slot_info(0).material == "PLA");
    CHECK(backend->get_slot_info(3).status == helix::SlotStatus::EMPTY);

    REQUIRE(backend->load_filament(2).success());
    settle(6000);
    info = backend->get_system_info();
    CHECK(info.current_slot == 2);
    CHECK(info.action == helix::AmsAction::IDLE);
    CHECK(mock->impl().ace_status_json()["ace"]["current_index"] == 2);

    REQUIRE(backend->unload_filament(-1).success());
    settle(6000);
    CHECK(backend->get_system_info().current_slot == -1);
    CHECK(mock->impl().ace_status_json()["ace"]["current_index"] == -1);

    auto* dryer = backend->as<helix::IDryer>();
    REQUIRE(dryer != nullptr);
    CHECK_FALSE(dryer->get_dryer_info(0).active);
    REQUIRE(dryer->start_drying(55.0f, 240, -1, 0).success());
    settle(500);
    CHECK(dryer->get_dryer_info(0).active);
    CHECK(dryer->get_dryer_info(0).target_temp_c == Catch::Approx(55.0f));
}
